// SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES. All rights reserved.
// SPDX-License-Identifier: Apache-2.0
// Runner layer: the state machine over the C API, against the fake API.
// Nothing here opens a socket or touches the real library. apply() hands the
// work to the runner's worker thread; settle() waits for the wake-ups the
// worker sends and returns the reported state once it is no longer Starting.
#include <algorithm>
#include <catch2/catch_test_macros.hpp>
#include <chrono>
#include <memory>
#include <poll.h>
#include <string>
#include <thread>
#include <vector>
#include "fake_gateway_api.hpp"
#include "runner/gateway_runner.hpp"

using namespace nst::openbmc;

static std::vector<std::string> &logs()
{
    static std::vector<std::string> value;
    return value;
}


static void sink(int level, const std::string &m)
{
    logs().push_back(std::to_string(level) + " " + m);
}


static Desired running_udp()
{
    // a running value: QUIC stream egress (the only one, D5-23) with the UDP telemetry ingress on loopback
    Desired d;
    d.run = true;
    d.egress_uri = "quic://collector20.example:9095";
    d.udp_bind = "127.0.0.1";
    d.udp_port = 47771;
    return d;
}


static bool wake_readable(int fd, int timeout_ms)
{
    pollfd p{ fd, POLLIN, 0 };
    return ::poll(&p, 1, timeout_ms) == 1;
}


/**
 * Wait for the worker to finish every command submitted so far (completed_sequence() reaches submitted_sequence()),
 * draining the wake-ups it sends meanwhile, then return the reported state. Deterministic: no fixed quiet period, only
 * the overall deadline.
 */
static State settle(GatewayRunner &r, int timeout_ms = 3000)
{
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
    const uint64_t target = r.submitted_sequence();
    for(;;)
    {
        if(r.completed_sequence() >= target)
        {
            while(wake_readable(r.wake_fd(), 0))
                r.on_wake(); // drain the wake-ups the completed commands sent
            return r.state();
        }
        const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - std::chrono::steady_clock::now()).count();
        if(left <= 0)
            return r.state();
        if(wake_readable(r.wake_fd(), static_cast<int>(std::min<long>(left, 50))))
            r.on_wake();
    }
}


/** Wait for an event the worker reports without a command (the instance ending on its own): poll the wake-up until the
 *  reported state is the expected one or the deadline passes. */
static State wait_for_state(GatewayRunner &r, State expected, int timeout_ms = 3000)
{
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
    for(;;)
    {
        if(r.state() == expected)
        {
            while(wake_readable(r.wake_fd(), 0))
                r.on_wake();
            return expected;
        }
        const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - std::chrono::steady_clock::now()).count();
        if(left <= 0)
            return r.state();
        if(wake_readable(r.wake_fd(), static_cast<int>(std::min<long>(left, 50))))
            r.on_wake();
    }
}


static bool called(const char *fn)
{
    const auto &calls = fake::calls();
    return std::any_of(calls.begin(), calls.end(), [fn](const std::string &call) { return call == fn; });
}
/** The wait thread records its "wait" call shortly after Ready; tests that count library calls wait for it first. */
static void wait_called(const char *fn, int timeout_ms = 2000)
{
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
    while(std::chrono::steady_clock::now() < deadline)
    {
        for(const auto &c : fake::calls())
            if(c == fn)
                return;
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
}
static int count(const char *fn)
{
    int n = 0;
    for(const auto &c : fake::calls())
        if(c == fn)
            ++n;
    return n;
}


TEST_CASE("desired.run=false leaves the runner Stopped with the reason and no instance", "[runner]")
{
    fake::reset();
    logs().clear();
    GatewayRunner r(sink);
    Desired d;
    d.reason = "TelemetryEnabled is false";
    r.apply(d, "");
    CHECK(settle(r) == State::Stopped);
    CHECK(r.last_error() == "TelemetryEnabled is false");
    CHECK_FALSE(called("create"));
    CHECK(fake::live_instances() == 0);
}


TEST_CASE("desired.run=false with fault is Degraded with the reason, stops a running instance, and retries", "[runner]")
{
    fake::reset();
    GatewayRunner r(sink);
    r.apply(running_udp(), "");
    REQUIRE(settle(r) == State::Ready);
    Desired d = running_udp();
    d.run = false;
    d.fault = true;
    d.reason = "trust bundle: bundle_dir /run/nst: Read-only file system";
    r.apply(d, "");
    CHECK(settle(r) == State::Degraded);
    CHECK(r.last_error() == d.reason);
    CHECK(fake::live_instances() == 0);
    r.apply(running_udp(), ""); // the next apply after the failure starts again
    CHECK(settle(r) == State::Ready);
    CHECK(r.last_error().empty());
}


TEST_CASE("a fault applied again with the same reason is logged at error once, then at debug", "[runner]")
{
    fake::reset();
    GatewayRunner r(sink);
    Desired d = running_udp();
    d.run = false;
    d.fault = true;
    d.reason = "no certificate authority for the quic:// collector: no certificate in the Truststore /t";
    logs().clear();
    r.apply(d, "");
    REQUIRE(settle(r) == State::Degraded);
    r.apply(d, "");
    REQUIRE(settle(r) == State::Degraded);
    const auto count = [](const std::string &line) { return std::count(logs().begin(), logs().end(), line); };
    CHECK(count("3 not started: " + d.reason) == 1);
    CHECK(count("7 not started: " + d.reason) == 1);
    Desired other = d;
    other.reason = "trust bundle: bundle_dir /run/nst: Read-only file system";
    r.apply(other, "");
    REQUIRE(settle(r) == State::Degraded);
    CHECK(count("3 not started: " + other.reason) == 1); // a new reason is an error again
}


TEST_CASE("Stopped to Ready configures in order and starts one instance", "[runner]")
{
    fake::reset();
    GatewayRunner r(sink);
    r.apply(running_udp(), "");
    CHECK(settle(r) == State::Ready);
    CHECK(r.last_error().empty());
    CHECK(fake::live_instances() == 1);
    const auto &c = fake::calls();
    REQUIRE(c.size() >= 6);
    CHECK(c[0] == "create");
    CHECK(c[1] == "set_log_callback");
    CHECK(c[2] == "set_output_uri");
    CHECK(c[3] == "set_quic_mode"); // always the stream: the only egress (D5-23)
    CHECK(c[4] == "add_input");
    CHECK(c[5] == "start");
    CHECK(fake::last_output_uri() == "quic://collector20.example:9095");
    CHECK(fake::last_quic_mode() == NST_GATEWAY_QUIC_MODE_STREAM);
    CHECK(fake::last_udp_host() == "127.0.0.1");
    CHECK(fake::last_udp_port() == 47771);
    CHECK_FALSE(called("set_quic_tls"));  // no bundle, no client certificate, no SNI override: system roots
    CHECK_FALSE(called("add_tcp_input")); // actuation off
    CHECK_FALSE(r.egress_connected());    // no statistics in this build
    r.stop();
    CHECK(r.state() == State::Stopped);
    CHECK(called("stop"));
    CHECK(called("destroy"));
    CHECK(fake::live_instances() == 0);
}


TEST_CASE("identical desired state on a Ready instance is a no-op", "[runner]")
{
    fake::reset();
    GatewayRunner r(sink);
    r.apply(running_udp(), "");
    REQUIRE(settle(r) == State::Ready);
    wait_called("wait"); // the wait thread's own call lands after Ready
    const auto before = fake::calls().size();
    r.apply(running_udp(), "");
    CHECK(settle(r) == State::Ready); // the worker still wakes the host once
    CHECK(fake::calls().size() == before);
    // a different reason text alone is still identical (equality ignores it)
    Desired same = running_udp();
    same.reason = "irrelevant";
    r.apply(same, "");
    CHECK(settle(r) == State::Ready);
}


TEST_CASE("a changed desired state destroys and recreates the instance", "[runner]")
{
    fake::reset();
    GatewayRunner r(sink);
    r.apply(running_udp(), "");
    REQUIRE(settle(r) == State::Ready);
    Desired d = running_udp();
    d.egress_uri = "quic://collector21.example:9095";
    r.apply(d, "");
    CHECK(settle(r) == State::Ready);
    CHECK(count("create") == 2);
    CHECK(count("destroy") == 1);
    CHECK(count("stop") == 1);
    CHECK(fake::live_instances() == 1);
    CHECK(fake::last_output_uri() == "quic://collector21.example:9095");
    // a changed trust bundle path alone also recreates
    r.apply(d, "/run/nst/ca-bundle-x.pem");
    CHECK(settle(r) == State::Ready);
}


TEST_CASE("new client certificate content recreates the instance; the same content keeps it", "[runner]")
{
    fake::reset();
    GatewayRunner r(sink);
    Desired d = running_udp();
    d.client_cert_file = "/etc/ssl/certs/nst-client/client.pem";
    d.client_key_file = d.client_cert_file;
    d.client_identity = "0123456789abcdef";
    r.apply(d, "/run/nst/ca-bundle-x.pem");
    REQUIRE(settle(r) == State::Ready);
    CHECK(fake::last_client_certificate_path() == d.client_cert_file);
    r.apply(d, "/run/nst/ca-bundle-x.pem"); // the file written again with the same bytes
    CHECK(settle(r) == State::Ready);
    CHECK(count("create") == 1);
    d.client_identity = "fedcba9876543210"; // replaced: same path, new content
    r.apply(d, "/run/nst/ca-bundle-x.pem");
    CHECK(settle(r) == State::Ready);
    CHECK(count("create") == 2);
    CHECK(count("destroy") == 1);
    d.client_cert_file.clear(); // deleted: no client certificate
    d.client_key_file.clear();
    d.client_identity.clear();
    r.apply(d, "/run/nst/ca-bundle-x.pem");
    CHECK(settle(r) == State::Ready);
    CHECK(count("create") == 3);
    CHECK(fake::last_client_certificate_path().empty());
}


TEST_CASE("QUIC egress with actuation sets mode, TLS and the TCP ingress", "[runner]")
{
    fake::reset();
    GatewayRunner r(sink);
    Desired d;
    d.run = true;
    d.egress_uri = "quic://collector20.example:9095";
    d.actuation = true; // the TCP ingress follows udp_bind:udp_port (D5-21)
    d.udp_bind = "0.0.0.0";
    d.udp_port = 10001;
    d.udp_rcvbuf = 4194304;
    r.apply(d, "/run/nst/ca-bundle-abc.pem");
    REQUIRE(settle(r) == State::Ready);
    CHECK(called("set_quic_mode"));
    CHECK(fake::last_quic_mode() == NST_GATEWAY_QUIC_MODE_STREAM);
    CHECK(called("set_quic_tls"));
    CHECK(fake::last_ca_path() == "/run/nst/ca-bundle-abc.pem");
    CHECK(called("set_udp_receive_buffer_size"));
    CHECK(fake::last_udp_host().empty());                               // 0.0.0.0 -> wildcard for the library
    CHECK(fake::last_tcp_input() == "tcp://:10001?listen&keepalive=1"); // same port number as the UDP ingress
    d.udp_bind = "127.0.0.1";
    d.udp_port = 47771;
    r.apply(d, "/run/nst/ca-bundle-abc.pem");
    REQUIRE(settle(r) == State::Ready);
    CHECK(fake::last_udp_host() == "127.0.0.1");
    CHECK(fake::last_tcp_input() == "tcp://127.0.0.1:47771?listen&keepalive=1");
    d.actuation = false; // actuation off: the stream stays, the TCP ingress goes
    r.apply(d, "");
    REQUIRE(settle(r) == State::Ready);
    CHECK(fake::last_quic_mode() == NST_GATEWAY_QUIC_MODE_STREAM);
}


TEST_CASE("INVALID_STATE from start is a start failure: Degraded with the detail, retried", "[runner]")
{
    fake::reset();
    GatewayRunner r(sink);
    fake::script("start", NST_GATEWAY_STATUS_INVALID_STATE);
    r.apply(running_udp(), "");
    CHECK(settle(r) == State::Degraded);
    CHECK(r.last_error().rfind("start: ", 0) == 0);
    CHECK(called("destroy"));
    CHECK(fake::live_instances() == 0);
    // the same value applied again is not a no-op: Degraded retries and now starts
    r.apply(running_udp(), "");
    CHECK(settle(r) == State::Ready);
    CHECK(r.last_error().empty());
    CHECK(fake::live_instances() == 1);
}


TEST_CASE("the same running value after a stop starts a new instance", "[runner]")
{
    fake::reset();
    GatewayRunner r(sink);
    r.apply(running_udp(), "");
    REQUIRE(settle(r) == State::Ready);
    REQUIRE(count("create") == 1);
    r.stop();
    CHECK(settle(r) == State::Stopped);
    CHECK(fake::live_instances() == 0);
    r.apply(running_udp(), ""); // identical Desired, no instance: must not be treated as already applied
    CHECK(settle(r) == State::Ready);
    CHECK(count("create") == 2);
    CHECK(fake::live_instances() == 1);
}


TEST_CASE("a start failure is Degraded with the library detail in LastError", "[runner]")
{
    fake::reset();
    GatewayRunner r(sink);
    fake::script("start", NST_GATEWAY_STATUS_RUNTIME_ERROR);
    fake::set_last_error("bind 127.0.0.1:47771: Address already in use");
    r.apply(running_udp(), "");
    CHECK(settle(r) == State::Degraded);
    CHECK(r.last_error() == "start: bind 127.0.0.1:47771: Address already in use");
    CHECK(fake::live_instances() == 0);
    // without a detail the status string is used
    fake::reset();
    GatewayRunner r2(sink);
    fake::script("start", NST_GATEWAY_STATUS_RUNTIME_ERROR);
    r2.apply(running_udp(), "");
    CHECK(settle(r2) == State::Degraded);
    CHECK(r2.last_error() == "start: runtime error");
}


TEST_CASE("a configure failure names the setter and destroys the instance", "[runner]")
{
    fake::reset();
    GatewayRunner r(sink);
    fake::script("set_output_uri", NST_GATEWAY_STATUS_INVALID_ARGUMENT);
    r.apply(running_udp(), "");
    CHECK(settle(r) == State::Degraded);
    CHECK(r.last_error().rfind("set_output_uri: ", 0) == 0);
    CHECK_FALSE(called("start"));
    CHECK(called("destroy"));
    CHECK(fake::live_instances() == 0);
    // create failure
    fake::reset();
    GatewayRunner r2(sink);
    fake::script("create", NST_GATEWAY_STATUS_OUT_OF_MEMORY);
    r2.apply(running_udp(), "");
    CHECK(settle(r2) == State::Degraded);
    CHECK(r2.last_error() == "create: out of memory");
}


TEST_CASE("Degraded retries on the next apply", "[runner]")
{
    fake::reset();
    GatewayRunner r(sink);
    fake::script("start", NST_GATEWAY_STATUS_RUNTIME_ERROR);
    r.apply(running_udp(), "");
    REQUIRE(settle(r) == State::Degraded);
    r.apply(running_udp(), "");
    CHECK(settle(r) == State::Ready); // same desired, but not Ready before: retried
}


TEST_CASE("a start that cannot bind the ingress is Degraded with the library's bind text and recovers on the retry", "[runner]")
{
    // The library's socket.cpp text for a bind failure ("failed to bind " + kind + " " + description + errno text) is
    // what the outputs layer classifies as IngressUnavailable; the runner carries it unchanged behind its "start: ".
    fake::reset();
    GatewayRunner r(sink);
    fake::script("start", NST_GATEWAY_STATUS_RUNTIME_ERROR);
    fake::set_last_error("failed to bind UDP 127.0.0.1:47771: Address already in use");
    r.apply(running_udp(), "");
    REQUIRE(settle(r) == State::Degraded);
    CHECK(r.last_error() == "start: failed to bind UDP 127.0.0.1:47771: Address already in use");
    CHECK(fake::live_instances() == 0);
    // the port is free on the retry (the host's retry timer re-applies the same value): Ready, failure text gone
    fake::set_last_error("");
    r.apply(running_udp(), "");
    CHECK(settle(r) == State::Ready);
    CHECK(r.last_error().empty());
    CHECK(fake::live_instances() == 1);
}


TEST_CASE("a completed command wakes the host after it counts as completed", "[runner]")
{
    // The daemon prunes trust bundles on a wake once completed_sequence() reaches submitted_sequence(); a command's
    // last wake must therefore come after its completion is visible, or the host can see it busy and get no other wake.
    fake::reset();
    GatewayRunner r(sink);
    Desired stopped = running_udp();
    stopped.run = false;
    for(int i = 0; i < 20; ++i)
    {
        r.apply(i % 2 == 0 ? running_udp() : stopped, "");
        bool idle_on_wake = false;
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
        while(!idle_on_wake && std::chrono::steady_clock::now() < deadline)
        {
            if(wake_readable(r.wake_fd(), 50))
            {
                r.on_wake();
                idle_on_wake = r.completed_sequence() == r.submitted_sequence();
            }
        }
        REQUIRE(idle_on_wake);
    }
    CHECK(settle(r) == State::Stopped);
}


TEST_CASE("workers ending on their own wake the host and end in Degraded", "[runner]")
{
    fake::reset();
    GatewayRunner r(sink);
    r.apply(running_udp(), "");
    REQUIRE(settle(r) == State::Ready);
    CHECK_FALSE(wake_readable(r.wake_fd(), 50));
    fake::set_last_error("output thread exited");
    fake::end_workers(NST_GATEWAY_STATUS_RUNTIME_ERROR);
    CHECK(wait_for_state(r, State::Degraded) == State::Degraded); // an event, not a command: wait for the state
    CHECK(r.last_error() == "gateway workers ended: output thread exited");
    CHECK(fake::live_instances() == 0);
    // stop() on a Degraded runner keeps Degraded (nothing to stop)
    r.stop();
    CHECK(r.state() == State::Degraded);
    // and a new apply recovers
    r.apply(running_udp(), "");
    CHECK(settle(r) == State::Ready);
}


TEST_CASE("the runner logs through the injected sink only", "[runner]")
{
    fake::reset();
    logs().clear();
    GatewayRunner r(sink);
    r.apply(running_udp(), "");
    REQUIRE(settle(r) == State::Ready);
    bool ready_logged = false;
    bool library_forwarded = false;
    for(const auto &l : logs())
    {
        ready_logged = ready_logged || l.find("6 ready: egress quic://collector20.example:9095") != std::string::npos;
        library_forwarded = library_forwarded || l.find("7 library: fake library says hello") != std::string::npos;
    }
    CHECK(ready_logged);
    CHECK(library_forwarded);
}


TEST_CASE("apply returns at once and the caller sees the result through the wake-up only", "[runner]")
{
    fake::reset();
    GatewayRunner r(sink);
    const auto t0 = std::chrono::steady_clock::now();
    r.apply(running_udp(), "");
    const auto spent = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count();
    CHECK(spent < 200); // no library call happens on the caller's thread
    CHECK(settle(r) == State::Ready);
}


TEST_CASE("two applies in a row end in the last desired state", "[runner]")
{
    fake::reset();
    GatewayRunner r(sink);
    Desired first = running_udp();
    Desired second = running_udp();
    second.egress_uri = "quic://collector22.example:9095";
    r.apply(first, "");
    r.apply(second, "");
    CHECK(settle(r) == State::Ready);
    // whether the first was superseded in the queue or applied and replaced,
    // the instance ends up on the second endpoint with one live instance
    CHECK(fake::last_output_uri() == "quic://collector22.example:9095");
    CHECK(fake::live_instances() == 1);
    CHECK(r.current().egress_uri == "quic://collector22.example:9095");
}


TEST_CASE("a repeated identical desired value while stopped is a no-op", "[runner]")
{
    // bmcweb writes one PATCH as several property writes; the daemon re-derives the same stopped value several
    // times. Only the first apply does work and logs; the host is still woken each time.
    fake::reset();
    logs().clear();
    GatewayRunner r(sink);
    Desired d;
    d.reason = "TelemetryEnabled is false";
    r.apply(d, "");
    CHECK(settle(r) == State::Stopped);
    r.apply(d, "");
    CHECK(settle(r) == State::Stopped);
    r.apply(d, "");
    CHECK(settle(r) == State::Stopped);
    int stopped_lines = 0;
    for(const auto &l : logs())
        if(l.find("stopped: TelemetryEnabled is false") != std::string::npos)
            ++stopped_lines;
    CHECK(stopped_lines == 1);
    CHECK(r.last_error() == "TelemetryEnabled is false");
    // a different reason is a change the host must see in LastError
    d.reason = "no collector endpoint configured";
    r.apply(d, "");
    CHECK(settle(r) == State::Stopped);
    CHECK(r.last_error() == "no collector endpoint configured");
    CHECK_FALSE(called("create"));
}


// Construction race (F-4 on the VR-NVL BMC, 16 Nov 2026): the worker thread is started by the constructor and may run
// before the constructor has finished. With the thread declared before the queue mutex and condition variables it waits
// on, a worker that won the race parked on a not-yet-constructed condition variable and never woke: the first apply was
// never executed and stop() waited forever. The thread is now the last member; this test applies immediately after
// construction, many times, and requires every apply to reach the worker. Under ThreadSanitizer the old layout reports.
TEST_CASE("an apply right after construction always reaches the worker", "[runner][lifecycle]")
{
    fake::reset();
    logs().clear();
    Desired d;
    d.reason = "TelemetryEnabled is false";
    for(int i = 0; i < 200; ++i)
    {
        GatewayRunner r(sink);
        r.apply(d, "");
        REQUIRE(settle(r, 2000) == State::Stopped);
        REQUIRE(r.last_error() == "TelemetryEnabled is false");
    } // destructor: stop(), _quit, join; must return
    CHECK(fake::live_instances() == 0);
}


TEST_CASE("library messages: failures and retries at info, chatter at debug", "[runner]")
{
    CHECK(library_log_level("MsQuic ConnectionOpen failed; retrying") == 6);                                           // syslog info
    CHECK(library_log_level("failed to start QUIC connection with QUIC_STATUS_CONNECTION_TIMEOUT; retrying") == 6);    // syslog info
    CHECK(library_log_level("QUIC output is unavailable; peer refused") == 6);                                         // syslog info
    CHECK(library_log_level("QUIC peer certificate does not chain to the configured CA on 10.0.0.20:9095") == 6);      // syslog info
    CHECK(library_log_level("dropped 414-byte payload from input udp:10001 because QUIC output is unavailable") == 7); // syslog debug
    CHECK(library_log_level("UDP input udp:10001 bound to 172.31.13.241:10001") == 7);                                 // syslog debug
}


TEST_CASE("snapshot() returns the same values as the single accessors", "[runner]")
{
    fake::reset();
    GatewayRunner r(sink);
    fake::script("start", NST_GATEWAY_STATUS_RUNTIME_ERROR);
    r.apply(running_udp(), "");
    REQUIRE(settle(r) == State::Degraded);
    const GatewayRunner::Snapshot s = r.snapshot();
    CHECK(s.state == r.state());
    CHECK(s.last_error == r.last_error());
    CHECK(s.egress_connected == r.egress_connected());
    CHECK(s.applied == r.current());
    CHECK_FALSE(s.last_error.empty());
}


TEST_CASE("stop() gives up after the deadline when the worker is stuck in the library", "[runner][lifecycle]")
{
    fake::reset();
    logs().clear();
    auto r = std::make_unique<GatewayRunner>(sink);
    r->apply(running_udp(), "");
    REQUIRE(settle(*r) == State::Ready);
    fake::block("stop", 3500); // the worker will sit inside nst_gateway_stop for 3.5 s
    const auto t0 = std::chrono::steady_clock::now();
    const bool stopped = r->stop();
    const auto waited = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0);
    CHECK_FALSE(stopped);
    CHECK(waited >= GatewayRunner::kStopDeadline);
    CHECK(waited < GatewayRunner::kStopDeadline + std::chrono::milliseconds(700));
    bool logged = false;
    for(const auto &l : logs())
        logged = logged || l.find("did not complete the stop") != std::string::npos;
    CHECK(logged);
    // The destructor joins the worker (it captures `this`): it returns only once the stuck library call has ended,
    // 3.5 s after the stop was queued, never earlier with the thread detached. The detached worker used to finish
    // the stop on the freed object; the old test hid that with a 2 s sleep after delete.
    const auto t1 = std::chrono::steady_clock::now();
    r.reset();
    const auto destroyed = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0);
    CHECK(destroyed >= std::chrono::milliseconds(3500));
    CHECK(std::chrono::steady_clock::now() - t1 < std::chrono::milliseconds(2500)); // 1.5 s left of the block, plus slack
    CHECK(fake::live_instances() == 0);                                             // the worker finished the stop before the object went away
    CHECK(count("destroy") == 1);
}


TEST_CASE("stop() returns at once when the worker is responsive", "[runner][lifecycle]")
{
    fake::reset();
    GatewayRunner r(sink);
    r.apply(running_udp(), "");
    REQUIRE(settle(r) == State::Ready);
    const auto t0 = std::chrono::steady_clock::now();
    CHECK(r.stop());
    CHECK(std::chrono::steady_clock::now() - t0 < std::chrono::milliseconds(500));
    CHECK(fake::live_instances() == 0);
}


TEST_CASE("the runner starts in Starting until the first apply", "[runner][lifecycle]")
{
    fake::reset();
    GatewayRunner r(sink);
    CHECK(r.state() == State::Starting);
    CHECK(r.last_error().empty());
    Desired d;
    d.reason = "TelemetryEnabled is false";
    r.apply(d, "");
    CHECK(settle(r) == State::Stopped);
}


TEST_CASE("busy_for() measures the time inside a library call and is zero otherwise", "[runner][lifecycle]")
{
    fake::reset();
    GatewayRunner r(sink);
    CHECK(r.busy_for().count() == 0);
    fake::block("start", 1200);
    r.apply(running_udp(), "");
    std::this_thread::sleep_for(std::chrono::milliseconds(600));
    const auto busy = r.busy_for();
    CHECK(busy >= std::chrono::milliseconds(300));
    CHECK(busy < std::chrono::milliseconds(1200));
    REQUIRE(settle(r, 3000) == State::Ready);
    CHECK(r.busy_for().count() == 0);
}


TEST_CASE("an actuation-only desired value opens the TCP ingress and no UDP input", "[runner]")
{
    fake::reset();
    GatewayRunner r(sink);
    Desired d = running_udp();
    d.egress_uri = "quic://10.0.0.20:4433";
    d.telemetry = false;
    d.actuation = true;
    r.apply(d, "");
    REQUIRE(settle(r) == State::Ready);
    CHECK_FALSE(called("add_input"));
    CHECK(called("add_tcp_input"));
    CHECK(fake::last_tcp_input().find("47771") != std::string::npos);
}


TEST_CASE("a stop clears the previous failure text", "[runner]")
{
    fake::reset();
    GatewayRunner r(sink);
    fake::script("start", NST_GATEWAY_STATUS_RUNTIME_ERROR);
    r.apply(running_udp(), "");
    REQUIRE(settle(r) == State::Degraded);
    REQUIRE_FALSE(r.last_error().empty());
    r.apply(running_udp(), ""); // retry succeeds
    REQUIRE(settle(r) == State::Ready);
    CHECK(r.last_error().empty());
    r.stop();
    REQUIRE(settle(r) == State::Stopped);
    CHECK(r.last_error() == "stopped by the daemon"); // a host stop names itself; Stopped never has an empty LastError
}


TEST_CASE("a queued stop is not superseded by a later apply", "[runner][lifecycle]")
{
    fake::reset();
    GatewayRunner r(sink);
    fake::block("start", 600); // the worker is busy inside start while the host queues stop then apply
    r.apply(running_udp(), "");
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    std::thread stopper([&r] { r.stop(); });
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    Desired d = running_udp();
    d.egress_uri = "quic://10.0.0.30:9095";
    r.apply(d, "");                           // arrives while the stop is queued: must not replace it
    stopper.join();
    REQUIRE(settle(r, 3000) == State::Ready); // the stop ran, then the apply
    CHECK(count("stop") >= 1);
    CHECK(fake::last_output_uri() == "quic://10.0.0.30:9095");
    CHECK(fake::live_instances() == 1);
}


TEST_CASE("an apply queued before a stop is dropped: nothing starts after stop() returns", "[runner][lifecycle]")
{
    fake::reset();
    GatewayRunner r(sink);
    fake::block("start", 400); // the worker is inside start while the host queues an apply and then the final stop
    r.apply(running_udp(), "");
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    Desired d = running_udp();
    d.egress_uri = "quic://10.0.0.31:9095";
    r.apply(d, "");    // queued behind the busy worker
    REQUIRE(r.stop()); // final: the queued apply must go, the worker must not start 10.0.0.31 after this returns
    CHECK(settle(r, 3000) == State::Stopped);
    CHECK(fake::live_instances() == 0);
    CHECK(count("create") == 1); // the first apply only; the queued one never ran
    CHECK(fake::last_output_uri() == "quic://collector20.example:9095");
    CHECK(r.current().egress_uri == "quic://collector20.example:9095");
}


TEST_CASE("an IPv6 ingress address is bracketed in the TCP actuation URI", "[runner]")
{
    fake::reset();
    GatewayRunner r(sink);
    Desired d = running_udp();
    d.egress_uri = "quic://10.0.0.20:4433";
    d.udp_bind = "::1";
    d.actuation = true;
    r.apply(d, "");
    REQUIRE(settle(r) == State::Ready);
    CHECK(fake::last_tcp_input().rfind("tcp://[::1]:47771", 0) == 0);
}


TEST_CASE("a reconfiguration publishes no transient Stopped with an empty LastError", "[runner]")
{
    fake::reset();
    GatewayRunner r(sink);
    r.apply(running_udp(), "");
    REQUIRE(settle(r) == State::Ready);
    Desired d = running_udp();
    d.egress_uri = "quic://10.0.0.40:9095";
    r.apply(d, "");
    // drain every wake-up the change produced and check each published snapshot
    bool bad = false;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
    while(std::chrono::steady_clock::now() < deadline)
    {
        if(wake_readable(r.wake_fd(), 20))
        {
            r.on_wake();
            const auto s = r.snapshot();
            if(s.state == State::Stopped && s.last_error.empty())
                bad = true;
        }
        if(r.completed_sequence() >= r.submitted_sequence())
            break;
    }
    CHECK_FALSE(bad);
    CHECK(settle(r) == State::Ready);
}
