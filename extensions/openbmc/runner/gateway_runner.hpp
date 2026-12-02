// SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES. All rights reserved.
// SPDX-License-Identifier: Apache-2.0
#pragma once

// Runner layer: the only code in the extension that includes nst_gateway.h.
// It owns at most one gateway instance and drives it through the C API. It
// knows nothing about D-Bus, systemd, files or settings: it receives a
// Desired value and a trust-bundle path, and reports State and LastError.

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <mutex>
#include <nst_gateway.h>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include "runner/desired_state.hpp"

namespace nst::openbmc
{
/**
 * Log sink injected by the host: level follows syslog (3 error, 4 warning,
 * 6 info, 7 debug). The runner never writes to stderr or the journal itself.
 * The sink is called from the runner's worker thread.
 */
using RunnerLog = std::function<void(int level, const std::string &message)>;

/**
 * Owns at most one nst_gateway_t and drives it from its own worker thread.
 *
 * The C API configures before start and offers no reconfigure, so every
 * change destroys the instance and creates a new one. Stop, destroy, name
 * resolution and start can all take time (sockets, DNS, library threads), so
 * none of them runs on the caller's thread: apply() hands the Desired value
 * to the worker and returns at once; a newer apply() supersedes one still
 * queued. Whenever the worker has changed the reported state (Starting, Ready,
 * Degraded, Stopped), wake_fd() becomes readable and the host calls on_wake()
 * and then reads state(), last_error() and current().
 *
 * A second thread calls nst_gateway_wait(); when it returns while the runner
 * did not ask for a stop, the instance died and the worker records Degraded.
 *
 * Only stop() and the destructor wait for the worker: they are for the
 * host's teardown after its event loop has ended.
 */
/** Level for a message from the library's log callback: failures and retries at info, per-packet chatter at debug. */
int library_log_level(std::string_view message);

class GatewayRunner
{
public:
    explicit GatewayRunner(RunnerLog log);
    ~GatewayRunner();
    GatewayRunner(const GatewayRunner &) = delete;
    GatewayRunner &operator=(const GatewayRunner &) = delete;

    /**
     * Ask the worker to make the instance match desired. Returns at once.
     * Idempotent: identical Desired + bundle on a Ready instance changes
     * nothing (the host is still woken once, so it can observe completion).
     */
    void apply(const Desired &desired, std::string_view trust_bundle_path);

    /** Everything the host publishes, read under one lock so State, LastError and the applied value agree. */
    struct Snapshot
    {
        State state = State::Stopped;
        std::string last_error;
        Desired applied;
        bool egress_connected = false;
    };
    Snapshot snapshot() const;

    /** Sequence numbers for tests and hosts that want to wait for a specific command: every apply()/stop() takes the next
     *  submitted number; completed_sequence() is the last command the worker finished. */
    uint64_t submitted_sequence() const;
    uint64_t completed_sequence() const;

    /**
     * How long the worker has been inside one library call (create, configure, start, stop, destroy); zero when it is
     * idle or between calls. The host's watchdog ping is conditional on this: a worker stuck in the library for longer
     * than the host's limit is not alive, whatever the main loop says.
     */
    std::chrono::milliseconds busy_for() const;

    /** How long stop() waits for the worker to finish the stop command before giving up. */
    static constexpr std::chrono::seconds kStopDeadline = std::chrono::seconds{ 2 };
    /**
     * Stop the instance and wait for the worker to confirm, at most kStopDeadline. False means the worker did not
     * answer in time (stuck inside the library): the caller must not wait for it any further, it should log and
     * exit so systemd restarts the unit, without destroying the runner. The destructor always joins the worker
     * (it captures this), so after a false it waits for as long as the library does; the daemon never gets there,
     * it leaves through std::_Exit. A false here is also what TimeoutStopSec in the unit guards against.
     */
    bool stop();

    State state() const;
    std::string last_error() const;
    Desired current() const;
    /** True when the library reports an established collector connection; false without statistics (library ask). */
    bool egress_connected() const;

    /** Readable after every state change made by the worker and after every command it completes, the latter
     *  written once completed_sequence() includes that command. Call on_wake() then. */
    int wake_fd() const
    {
        return _wake_fd;
    }
    /** Drain the wake-up. The state accessors reflect the change afterwards. */
    void on_wake() const;

private:
    struct Command
    {
        Desired desired;
        std::string bundle;
        bool stop = false;
        uint64_t seq = 0;
    };
    // A queued stop is kept apart from the replaceable apply slot so a later apply() cannot supersede it
    // ("stop and quit are never dropped"); the worker takes the stop first. stop() drops the apply queued before it:
    // the stop is the host's teardown and nothing may start the gateway again once it has returned.
    std::optional<Command> _pending_stop;
    void worker_main();
    void handle_command(const Command &command);
    void handle_instance_ended();
    /** Stop and destroy the instance. publish=false during a reconfiguration: the next state (Starting, or Stopped with the
     *  settings' reason) follows at once and a transient Stopped with an empty LastError must not reach the bus. */
    void stop_instance(bool publish = true);
    bool egress_connected_locked() const; // caller holds _state_mutex
    bool configure(const Desired &desired, const std::string &trust_bundle_path);
    std::string error_detail(nst_gateway_status_t status) const;
    static void log_callback(void *user_data, const char *message);
    void join_wait_thread();
    void set_state(State state, std::optional<std::string> error = std::nullopt);
    void publish_gateway(nst_gateway_t *gateway);
    void signal_host() const;
    void log(int level, const std::string &message) const;

    RunnerLog _log;
    int _wake_fd = -1;

    // Worker-owned: touched by the worker thread only.
    std::atomic<int64_t> _busy_since_ns = 0; // steady_clock ns at the start of the current library call; 0 = idle (read by the host)
    struct Busy
    {
        std::atomic<int64_t> &slot;
        explicit Busy(std::atomic<int64_t> &s)
            : slot(s)
        {
            slot.store(std::chrono::steady_clock::now().time_since_epoch().count());
        }
        Busy(const Busy &) = delete;
        Busy &operator=(const Busy &) = delete;
        ~Busy()
        {
            slot.store(0);
        }
    };
    nst_gateway_t *_gateway = nullptr;
    std::thread _wait_thread;
    std::atomic<bool> _stopping = false;
    std::atomic<int> _wait_status = NST_GATEWAY_STATUS_OK;
    Desired _current;
    std::string _bundle;
    bool _applied_once = false; // the first apply always runs, whatever the default-constructed _current says

    // Command queue: latest apply wins; stop and quit are never dropped.
    mutable std::mutex _queue_mutex;
    std::condition_variable _queue_cv;
    std::optional<Command> _pending;
    bool _instance_ended = false;
    bool _quit = false;
    uint64_t _submitted = 0;
    uint64_t _completed = 0;
    std::condition_variable _done_cv;

    // Reported state: written by the worker, read by the host under _state_mutex.
    mutable std::mutex _state_mutex;
    State _state = State::Starting; // until the first apply: "not configured yet", distinct from a deliberate Stopped
    std::string _last_error;
    Desired _reported;
    nst_gateway_t *_reported_gateway = nullptr; // the live instance for egress_connected(); null while not Ready

    // Last on purpose. The constructor starts this thread in its initializer list and the thread at once locks
    // _queue_mutex and waits on _queue_cv: every member it touches must be constructed before it exists (members are
    // constructed in declaration order) and destroyed after it is joined (reverse order). With the thread declared
    // earlier, a worker that won the race parked on a not-yet-constructed condition variable, the construction then
    // ran over it, and every later notify was lost: the daemon stayed in Stopped and ignored SIGTERM until SIGKILL.
    std::thread _worker;
};
}
