// SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES. All rights reserved.
// SPDX-License-Identifier: Apache-2.0
#include "runner/gateway_runner.hpp"
#include <algorithm>
#include <exception>
#include <sys/eventfd.h>
#include <unistd.h>

namespace nst::openbmc
{
constexpr int kError = 3;
constexpr int kInfo = 6;
constexpr int kDebug = 7;

GatewayRunner::GatewayRunner(RunnerLog log)
    : _log(std::move(log))
    , _wake_fd(::eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK))
    , _worker([this] { worker_main(); })
{
}


GatewayRunner::~GatewayRunner()
try
{
    // The worker captures `this` (worker_main, handle_command, signal_host), so it is always joined: a detached
    // worker that woke up after the destructor would touch freed members. A worker stuck inside the library makes
    // this destructor wait as long as the library does; a host that cannot afford that (the daemon, main.cpp)
    // leaves the process after a failed stop() without destroying the runner.
    stop();
    {
        std::scoped_lock lock(_queue_mutex);
        _quit = true;
    }
    _queue_cv.notify_all();
    if(_worker.joinable())
        _worker.join();
    if(_wake_fd >= 0)
        ::close(_wake_fd);
}
catch(...)
{
    // Cleanup cannot recover while the worker still owns this object.
    std::terminate();
}


void GatewayRunner::log(int level, const std::string &message) const
{
    if(_log)
        _log(level, message);
}


int library_log_level(std::string_view message)
{
    // The library has one log callback for everything from per-packet "dropped ... because QUIC output is unavailable"
    // chatter to "MsQuic ConnectionOpen failed; retrying". At the daemon's default log_level=info the chatter must stay
    // at debug, but the reason a worker died has to reach the journal, not only LastError.
    for(const char *marker : { "fail", "error", "retry", "refused", "timed out", "unreachable", "rejected", "does not chain" })
        if(message.find(marker) != std::string_view::npos)
            return kInfo;
    return kDebug;
}


void GatewayRunner::log_callback(void *user_data, const char *message) // NOSONAR cpp:S5008 nst_gateway_log_callback_t
{
    const std::string text = message ? message : "";
    static_cast<GatewayRunner *>(user_data)->log(library_log_level(text), "library: " + text);
}


// ---- host side ------------------------------------------------------------

void GatewayRunner::apply(const Desired &desired, std::string_view bundle)
{
    {
        std::scoped_lock lock(_queue_mutex);
        Command c;
        c.desired = desired;
        c.bundle = std::string(bundle);
        c.seq = ++_submitted;
        _pending = std::move(c); // an older queued apply is superseded
    }
    _queue_cv.notify_all();
}


bool GatewayRunner::stop()
{
    uint64_t seq = 0;
    {
        std::scoped_lock lock(_queue_mutex);
        if(_worker.get_id() == std::thread::id())
            return true; // worker never started
        Command c;
        c.stop = true;
        c.seq = ++_submitted;
        seq = c.seq;      // read before the move
        _pending_stop = std::move(c);
        _pending.reset(); // a stop is final (teardown): an apply still queued must not start the gateway again after it
    }
    _queue_cv.notify_all();
    std::unique_lock lock(_queue_mutex);
    // Bounded: a worker stuck inside a library call (start, stop, wait) must not keep the process alive until
    // systemd's SIGKILL; the caller exits and systemd restarts the unit.
    if(_done_cv.wait_for(lock, kStopDeadline, [this, seq] { return _completed >= seq || _quit; }))
        return true;
    lock.unlock();
    log(kError, "worker did not complete the stop within " + std::to_string(kStopDeadline.count()) + " s; giving up on it");
    return false;
}


State GatewayRunner::state() const
{
    std::scoped_lock lock(_state_mutex);
    return _state;
}


std::string GatewayRunner::last_error() const
{
    std::scoped_lock lock(_state_mutex);
    return _last_error;
}


Desired GatewayRunner::current() const
{
    std::scoped_lock lock(_state_mutex);
    return _reported;
}


void GatewayRunner::on_wake() const
{
    uint64_t drain = 0;
    [[maybe_unused]] const ssize_t n = ::read(_wake_fd, &drain, sizeof drain);
}


uint64_t GatewayRunner::submitted_sequence() const
{
    std::scoped_lock lock(_queue_mutex);
    return _submitted;
}


uint64_t GatewayRunner::completed_sequence() const
{
    std::scoped_lock lock(_queue_mutex);
    return _completed;
}


GatewayRunner::Snapshot GatewayRunner::snapshot() const
{
    // One acquisition: publish_state() used to read state, last_error, egress_connected and current under
    // separate locks, so the worker could change state between them and a PropertiesChanged carried State=Ready
    // with the previous failure's LastError.
    std::scoped_lock lock(_state_mutex);
    Snapshot s;
    s.state = _state;
    s.last_error = _last_error;
    s.applied = _reported;
    s.egress_connected = egress_connected_locked();
    return s;
}


bool GatewayRunner::egress_connected() const
{
    std::scoped_lock lock(_state_mutex);
    return egress_connected_locked();
}


std::chrono::milliseconds GatewayRunner::busy_for() const
{
    const int64_t since = _busy_since_ns.load();
    if(since == 0)
        return std::chrono::milliseconds(0);
    const auto now = std::chrono::steady_clock::now().time_since_epoch().count();
    return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::duration(now - since));
}


bool GatewayRunner::egress_connected_locked() const
{
#ifdef NST_ENABLE_STATISTICS
    // Counter reads are plain loads in the library; the mutex (held by the caller) only keeps the instance alive for
    // the duration (the worker publishes null before it destroys an instance).
    if(_reported_gateway == nullptr || _state != State::Ready)
        return false;
    uint64_t established = 0;
    uint64_t closed = 0;
    if(nst_gateway_get_statistics_counter(_reported_gateway, NST_STATISTICS_CONNECTIONS_ESTABLISHED, &established) != NST_GATEWAY_STATUS_OK
        || nst_gateway_get_statistics_counter(_reported_gateway, NST_STATISTICS_CONNECTIONS_CLOSED, &closed) != NST_GATEWAY_STATUS_OK)
        return false;
    return established > closed;
#else
    return false; // library ask: a connection-state query that does not need statistics
#endif
}


// ---- worker side ----------------------------------------------------------

void GatewayRunner::worker_main()
{
    for(;;)
    {
        std::optional<Command> command;
        bool ended = false;
        {
            std::unique_lock lock(_queue_mutex);
            _queue_cv.wait(lock, [this] { return _pending_stop.has_value() || _pending.has_value() || _instance_ended || _quit; });
            if(_instance_ended)
            {
                _instance_ended = false;
                ended = true;
            }
            else if(_pending_stop)
            {
                command = std::move(_pending_stop); // a stop goes first and is never superseded by an apply
                _pending_stop.reset();
            }
            else if(_pending && !_quit)
            {
                command = std::move(_pending);
                _pending.reset();
            }
            else
                return; // _quit: nothing left to do, and an apply queued after the final stop is not started
        }
        if(ended)
            handle_instance_ended();
        if(command)
        {
            handle_command(*command);
            {
                std::scoped_lock lock(_queue_mutex);
                _completed = command->seq;
                // Under the lock: a host that reads the new count also finds this wake, and the wake the command
                // sent from inside handle_command may have been read before the count moved.
                signal_host();
            }
            _done_cv.notify_all();
        }
    }
}


void GatewayRunner::set_state(State state, std::optional<std::string> error)
{
    {
        std::scoped_lock lock(_state_mutex);
        _state = state;
        if(error)
            _last_error = std::move(*error);
        _reported = _current;
    }
    signal_host();
}


void GatewayRunner::publish_gateway(nst_gateway_t *gateway)
{
    std::scoped_lock lock(_state_mutex);
    _reported_gateway = gateway;
}


void GatewayRunner::signal_host() const
{
    const uint64_t one = 1;
    [[maybe_unused]] const ssize_t n = ::write(_wake_fd, &one, sizeof one);
}


std::string GatewayRunner::error_detail(nst_gateway_status_t status) const
{
    size_t required = 0;
    if(_gateway == nullptr || nst_gateway_get_last_error(_gateway, nullptr, 0, &required) != NST_GATEWAY_STATUS_BUFFER_TOO_SMALL || required == 0)
        return nst_gateway_status_string(status);
    std::string detail(required, '\0');
    if(nst_gateway_get_last_error(_gateway, detail.data(), detail.size(), &required) != NST_GATEWAY_STATUS_OK || detail.empty() || detail.front() == '\0')
        return nst_gateway_status_string(status);
    detail.erase(std::find(detail.begin(), detail.end(), '\0'), detail.end()); // drop the terminating NUL and any slack
    return detail;
}


bool GatewayRunner::configure(const Desired &d, const std::string &bundle)
{
    auto fail = [this](const char *what, nst_gateway_status_t status)
    {
        const std::string detail = error_detail(status); // library call outside the lock (egress_connected() takes the same mutex)
        std::scoped_lock lock(_state_mutex);
        _last_error = std::string(what) + ": " + detail;
        return false;
    };
    nst_gateway_status_t status = nst_gateway_set_log_callback(_gateway, &GatewayRunner::log_callback, this);
    if(status != NST_GATEWAY_STATUS_OK)
        return fail("set_log_callback", status);
    status = nst_gateway_set_output_uri(_gateway, d.egress_uri.c_str());
    if(status != NST_GATEWAY_STATUS_OK)
        return fail("set_output_uri", status);
    // The QUIC stream is the only egress of this gateway (D5-23): the mode is set explicitly, there is no other path.
    status = nst_gateway_set_quic_mode(_gateway, NST_GATEWAY_QUIC_MODE_STREAM);
    if(status != NST_GATEWAY_STATUS_OK)
        return fail("set_quic_mode", status);
    if(!bundle.empty() || !d.client_cert_file.empty() || !d.quic_server_name.empty())
    {
        status = nst_gateway_set_quic_tls(_gateway, bundle.c_str(), d.client_cert_file.c_str(), d.client_key_file.c_str(), d.quic_server_name.c_str());
        if(status != NST_GATEWAY_STATUS_OK)
            return fail("set_quic_tls", status);
    }
    if(d.udp_rcvbuf != 0)
    {
        status = nst_gateway_set_udp_receive_buffer_size(_gateway, d.udp_rcvbuf);
        if(status != NST_GATEWAY_STATUS_OK)
            return fail("set_udp_receive_buffer_size", status);
    }
    if(d.telemetry)
    {
        const std::string udp_host = d.udp_bind == "0.0.0.0" || d.udp_bind == "::" ? "" : d.udp_bind;
        status = nst_gateway_add_input(_gateway, udp_host.c_str(), d.udp_port);
        if(status != NST_GATEWAY_STATUS_OK)
            return fail("add_input", status);
    }
    if(d.actuation)
    {
        // One endpoint (NST specification 5.1, 19; decision D5-21): the actuation
        // ingress is the telemetry ingress address and port number over TCP.
        const std::string tcp_host = d.tcp_bind() == "0.0.0.0" || d.tcp_bind() == "::" ? "" : d.tcp_bind();
        // An IPv6 host must be bracketed in the URI, or the last colon is read as the port separator.
        const bool v6 = tcp_host.find(':') != std::string::npos && tcp_host.front() != '[';
        const std::string uri = "tcp://" + (v6 ? "[" + tcp_host + "]" : tcp_host) + ":" + std::to_string(d.tcp_port()) + "?listen&keepalive=1";
        status = nst_gateway_add_tcp_input(_gateway, uri.c_str());
        if(status != NST_GATEWAY_STATUS_OK)
            return fail("add_tcp_input", status);
    }
    return true;
}


void GatewayRunner::handle_command(const Command &command)
{
    if(command.stop)
    {
        stop_instance();
        signal_host();
        return;
    }
    const Desired &desired = command.desired;
    // Nothing to do when the desired value and the bundle are the ones already applied and the state is not
    // Degraded: a Ready instance keeps running, a stopped one stays stopped without another "stopped" log
    // line. For a stopped value the reason text counts too, it is what LastError shows; for a running one
    // it is irrelevant. bmcweb writes one PATCH as several property writes, so the daemon re-derives the
    // same value several times in a row; Degraded always retries. The host is still woken so it can observe
    // that the command completed.
    const State before = state();
    const bool same_reason = desired.run || desired.reason == _current.reason;
    // A running value is only "already applied" while an instance exists: after a stop (teardown, a failed start that
    // left Stopped) the same value must start a new one.
    if(const bool same_instance = !desired.run || _gateway != nullptr; _applied_once && before != State::Degraded && desired == _current && same_reason && command.bundle == _bundle && same_instance)
    {
        signal_host();
        return;
    }
    _applied_once = true;
    stop_instance(false); // the next state follows at once: Starting, or Stopped with the settings' reason
    // A fault the host applies again with the same reason (a retry, a settings re-read) is logged once at error.
    const bool repeated_fault = desired.fault && before == State::Degraded && _current.fault && _current.reason == desired.reason;
    _current = desired;
    _bundle = command.bundle;
    if(!desired.run)
    {
        log(desired.fault ? (repeated_fault ? kDebug : kError) : kInfo, (desired.fault ? "not started: " : "stopped: ") + desired.reason);
        set_state(desired.fault ? State::Degraded : State::Stopped, desired.reason);
        return;
    }
    set_state(State::Starting);
    Busy busy(_busy_since_ns); // create, configure and start: the calls a stuck library would hang in
    nst_gateway_status_t status = nst_gateway_create(&_gateway);
    if(status != NST_GATEWAY_STATUS_OK || _gateway == nullptr)
    {
        _gateway = nullptr;
        const std::string error = std::string("create: ") + nst_gateway_status_string(status);
        log(kError, error);
        set_state(State::Degraded, error);
        return;
    }
    if(!configure(desired, _bundle))
    {
        nst_gateway_destroy(_gateway);
        _gateway = nullptr;
        log(kError, "configure failed: " + last_error());
        set_state(State::Degraded);
        return;
    }
    status = nst_gateway_start(_gateway);
    // The library returns INVALID_STATE for a concurrent destroy during start, which this runner never does (create,
    // configure, start, stop and destroy all run on the worker), and for real errors: output not configured, no input,
    // a handle started twice. It was reported as "start cancelled by shutdown" with State Stopped and an empty
    // LastError, after which the same settings were a no-op and the gateway never ran until they changed. It is a
    // start failure like any other: Degraded with the library's detail, retried on the next apply.
    if(status != NST_GATEWAY_STATUS_OK)
    {
        const std::string error = "start: " + error_detail(status);
        nst_gateway_destroy(_gateway);
        _gateway = nullptr;
        log(kError, error);
        set_state(State::Degraded, error);
        return;
    }
    _stopping = false;
    _wait_thread = std::thread(
        [this, gateway = _gateway] // the handle by value: the worker may null _gateway while this thread is still in wait()
        {
            const nst_gateway_status_t rc = nst_gateway_wait(gateway);
            _wait_status = rc;
            {
                std::scoped_lock lock(_queue_mutex);
                _instance_ended = true;
            }
            _queue_cv.notify_all();
        });
    {
        std::scoped_lock lock(_state_mutex);
        _reported_gateway = _gateway;
    }
    log(kInfo, "ready: egress " + desired.egress_uri + " (QUIC stream), "
                   + (desired.telemetry ? "udp ingress " + desired.udp_bind + ":" + std::to_string(desired.udp_port) : std::string("telemetry muted (Enabled is false)"))
                   + (desired.actuation ? ", tcp ingress " + desired.tcp_bind() + ":" + std::to_string(desired.tcp_port()) : std::string()));
    set_state(State::Ready, std::string());
}


void GatewayRunner::join_wait_thread()
{
    if(_wait_thread.joinable())
        _wait_thread.join();
    std::scoped_lock lock(_queue_mutex);
    _instance_ended = false; // a stop consumed the wait thread's notice
}


void GatewayRunner::stop_instance(bool publish)
{
    if(_gateway == nullptr)
    {
        join_wait_thread();
        return;
    }
    _stopping = true;
    publish_gateway(nullptr);
    {
        Busy busy(_busy_since_ns);
        nst_gateway_stop(_gateway);
        join_wait_thread();
        nst_gateway_destroy(_gateway);
    }
    _gateway = nullptr;
    if(publish && state() != State::Degraded)
        set_state(State::Stopped, "stopped by the daemon"); // a host stop (teardown); Stopped never carries an empty LastError
}


void GatewayRunner::handle_instance_ended()
{
    if(_stopping || _gateway == nullptr)
        return;
    const auto rc = static_cast<nst_gateway_status_t>(_wait_status.load());
    const std::string error = "gateway workers ended: " + error_detail(rc);
    log(kError, error);
    publish_gateway(nullptr);
    {
        Busy busy(_busy_since_ns);
        join_wait_thread();
        nst_gateway_destroy(_gateway);
    }
    _gateway = nullptr;
    set_state(State::Degraded, error);
}
}
