// SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

// nst-gateway-openbmc: the OpenBMC extension of the Nst gateway.
//
// One generic daemon around one libnst_gateway instance, in three layers:
//   inputs/   settings object and Truststore  -> Desired value + trust bundle
//   runner/   the libnst_gateway C API        -> running instance, State
//   outputs/  participant interface, systemd, journal -> what the platform sees
// main.cpp only wires them on one sd-event loop. The daemon knows nothing about
// what sends to it and never speaks Redfish. See README.md.
//

#include <algorithm>
#include <array>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <systemd/sd-bus.h>
#include <systemd/sd-event.h>
#include <unistd.h>
#include "contract.hpp"
#include "inputs/config_file.hpp"
#include "inputs/settings_source.hpp"
#include "inputs/trust_bundle.hpp"
#include "outputs/dbus_iface.hpp"
#include "outputs/log.hpp"
#include "outputs/participant_iface.hpp"
#include "outputs/systemd_notify.hpp"
#include "runner/gateway_runner.hpp"

namespace nst::openbmc::gateway_main
{
static int on_settings_reply(sd_bus_message *m, void *userdata, sd_bus_error *);
static int on_truststore_reply(sd_bus_message *m, void *userdata, sd_bus_error *);

struct Daemon
{
    Config config;
    sd_bus *bus = nullptr;
    sd_event *loop = nullptr;
    sd_bus_slot *disconnect_match = nullptr;
    uint64_t watchdog_usec = 0;                        // ping interval, read once from WATCHDOG_USEC; 0 = no watchdog
    sd_bus_slot *settings_call = nullptr;              // the GetAll in flight, if any
    sd_bus_slot *trust_call = nullptr;                 // the Truststore GetManagedObjects in flight, if any
    Desired trust_desired;                             // the value waiting for that reply
    sd_event_source *wake_source = nullptr;            // the runner's eventfd in the loop; dropped before the runner closes the fd
    sd_event_source *settle_timer = nullptr;           // one-shot: the apply after the last settings change (kSettleUsec of quiet)
    static constexpr uint64_t kSettleUsec = 300 * 1000;
    sd_event_source *retry_timer = nullptr;            // one-shot with backoff: re-read unavailable settings, re-apply while Degraded
    sd_event_source *link_timer = nullptr;             // one-shot, re-armed while Ready: samples the egress connection (kLinkPollUsec)
    static constexpr uint64_t kLinkPollUsec = 1000000; // the connect finishes after Ready; 1 s keeps Connected live
    uint64_t retry_usec = kRetryMinUsec;
    static constexpr uint64_t kRetryMinUsec = 2 * 1000 * 1000;
    static constexpr uint64_t kRetryMaxUsec = 30 * 1000 * 1000;
    static constexpr std::chrono::seconds kWorkerStallLimit = std::chrono::seconds{ 10 }; // a library call longer than this is a stuck worker
    bool ready_sent = false;                                                              // READY=1 goes out once, when the first configuration has been applied
    bool settings_read = false;                                                           // the first usable GetAll reply has arrived
    bool read_due = false;                                                                // a GetAll failed (send or reply) and the retry timer owes a new read, whatever settings_read says
    bool trust_read_due = false;                                                          // a Truststore read failed and the retry timer owes a new one, even while Ready
    bool waiting_for_store = false;                                                       // the fault applied last is no certificate authority: only a Truststore change clears it
    std::string settings_error;                                                           // why the settings could not be read, for the journal and the STATUS line while SettingsNotRead
    std::unique_ptr<GatewayRunner> runner;
    GatewayView view;                                                                     // the runner's snapshot as the host last saw it
    std::unique_ptr<BusName> busname;                                                     // the daemon's bus name
    ParticipantView pview;                                                                // the Participant properties, derived from view
    std::unique_ptr<ParticipantInterface> participant;                                    // the one interface on the object: the participant façade
    SettingsSnapshot settings;
    std::string bundle;
    std::vector<std::string> bundles_in_use; // handed to the runner, so a start may still read them; pruned when it is idle

    /** The contract names no default store: the platform sets both keys, or there is no Truststore to read or watch. */
    bool truststore_configured() const
    {
        return !config.truststore_busname.empty() && !config.truststore_path.empty();
    }

    /** Copy the runner's state into the view, derive the participant properties and announce what moved. */
    void publish_state()
    {
        const GatewayRunner::Snapshot s = runner->snapshot(); // one lock: the four values agree with each other
        view.state = s.state;
        view.last_error = s.last_error;
        view.egress_connected = s.egress_connected;
        view.applied = s.applied;
        // Before the first apply the runner is Starting with no error of its own: say why, so "not configured yet" and
        // "settings unavailable" never look like a deliberate Stopped.
        if(view.state == State::Starting && !settings_read && view.last_error.empty())
            view.last_error = settings_error.empty() ? "settings not read yet" : settings_error;
        else if(view.state == State::Starting && trust_call && view.last_error.empty())
            view.last_error = "reading the Truststore";
        // The participant view follows the runner view; one PropertiesChanged when State, Reason or Connected
        // moved. The runner's own state name and reason go to the journal and the STATUS line below.
        if(pview.update(view) && participant)
            participant->refresh();
        arm_link_poll();
        std::string detail;
        if(view.state == State::Ready)
            detail = ": " + view.applied.egress_uri;
        else if(!view.last_error.empty())
            detail = ": " + view.last_error;
        notify_status(std::string(state_name(view.state)) + detail);
        // Ready for systemd means: the first configuration has been applied (Ready, Degraded or Stopped with a reason),
        // not merely that the bus name is ours. A start that never gets there is then a start timeout, which systemd
        // restarts, instead of a unit that looks healthy while doing nothing.
        if(!ready_sent && view.state != State::Starting)
        {
            notify_ready();
            ready_sent = true;
        }
        // No certificate authority is cleared by a Truststore change (InterfacesAdded, the service appearing), which
        // re-applies through the settle timer: a backoff retry would only re-read the same empty store.
        if(view.state == State::Degraded && !waiting_for_store)
            arm_retry("degraded");
        else if(view.state != State::Starting && !read_due && !trust_read_due)
            reset_retry(); // a Ready instance with a failed later read keeps its read retry
    }

    /**
     * The egress connection is made by the library after the runner reports Ready, so a snapshot taken at the state
     * change says "not connected" for good. While Ready, sample runner->egress_connected() every kLinkPollUsec and,
     * when it moved, refresh the participant (Connected). Off in every other state. A counter read under the
     * runner's state mutex; nothing here waits.
     */
    void arm_link_poll()
    {
        if(view.state != State::Ready)
        {
            if(link_timer)
                sd_event_source_set_enabled(link_timer, SD_EVENT_OFF);
            return;
        }
        uint64_t now = 0;
        int r = sd_event_now(loop, CLOCK_MONOTONIC, &now);
        if(r >= 0)
            r = link_timer ? sd_event_source_set_time(link_timer, now + kLinkPollUsec)
                           : sd_event_add_time(loop, &link_timer, CLOCK_MONOTONIC, now + kLinkPollUsec, kLinkPollUsec / 4, on_link_poll, this);
        if(r >= 0 && link_timer)
            r = sd_event_source_set_enabled(link_timer, SD_EVENT_ONESHOT);
        if(r < 0)
            log(LogLevel::Warning, std::string("link poll timer: ") + std::strerror(-r));
    }
    static int on_link_poll(sd_event_source *, uint64_t, void *userdata)
    {
        auto &d = *static_cast<Daemon *>(userdata);
        if(d.view.state == State::Ready)
        {
            const bool connected = d.runner->egress_connected();
            if(connected != d.view.egress_connected)
            {
                d.view.egress_connected = connected;
                if(d.pview.update(d.view) && d.participant)
                    d.participant->refresh();
                log(LogLevel::Info, std::string("egress ") + (connected ? "connected" : "disconnected"));
            }
        }
        d.arm_link_poll();
        return 0;
    }

    /**
     * One backoff timer for everything that must be tried again without a settings change: a settings object that
     * could not be read, and an instance that is Degraded (collector not resolvable yet, ingress port still busy: the
     * participant's Failed/IngressUnavailable clears here when the bind succeeds, rmem_max too small). 2 s doubling
     * to 30 s; reset by any success.
     */
    void arm_retry(const char *why)
    {
        // One failure is one step of the backoff: a retry already pending keeps its deadline and the next delay.
        if(int enabled = SD_EVENT_OFF; retry_timer && sd_event_source_get_enabled(retry_timer, &enabled) >= 0 && enabled != SD_EVENT_OFF)
            return;
        uint64_t now = 0;
        int r = sd_event_now(loop, CLOCK_MONOTONIC, &now);
        if(r >= 0)
            r = retry_timer ? sd_event_source_set_time(retry_timer, now + retry_usec) : sd_event_add_time(loop, &retry_timer, CLOCK_MONOTONIC, now + retry_usec, retry_usec / 4, on_retry, this);
        if(r >= 0 && retry_timer)
            r = sd_event_source_set_enabled(retry_timer, SD_EVENT_ONESHOT);
        if(r < 0)
            log(LogLevel::Error, std::string("retry timer (") + why + "): " + std::strerror(-r));
        else
            log(LogLevel::Debug, std::string(why) + ": retry in " + std::to_string(retry_usec / 1000000) + " s");
        retry_usec = std::min(retry_usec * 2, kRetryMaxUsec);
    }
    void reset_retry()
    {
        retry_usec = kRetryMinUsec;
        if(retry_timer)
            sd_event_source_set_enabled(retry_timer, SD_EVENT_OFF);
    }
    static int on_retry(sd_event_source *, uint64_t, void *userdata)
    {
        auto &d = *static_cast<Daemon *>(userdata);
        // A failed read is owed a new read even after a snapshot was applied once: with settings_read as the only gate
        // a Ready instance kept stale settings for good after one failed GetAll (its reply handler only re-applied).
        const bool settings_owed = d.read_due;
        if(settings_owed)
            d.request_full_read("retry");
        // An owed Truststore read does not wait for a failing settings service: it uses the last complete snapshot.
        if((!settings_owed && d.runner->state() == State::Degraded && !d.waiting_for_store) || (d.trust_read_due && d.settings_read))
            d.apply_settings();
        return 0;
    }

    /**
     * Derive the desired value from the settings and hand it to the runner,
     * which applies it on its own thread; the runner wakes the loop (on_wake)
     * when the reported state changes and publish_state() runs then. A
     * running value first reads the Truststore without waiting; the reply
     * builds the trust bundle and applies (finish_trust).
     */
    void apply_settings()
    {
        const Desired desired = derive(settings, config);
        if(!desired.run)
        {
            cancel_truststore_read();
            trust_read_due = false; // nothing runs, so no trust set is owed
            waiting_for_store = false;
            // Changes made while stopped are not read: the next start must not fall back to this trust set.
            bundle.clear();
            runner->apply(desired, std::string());
            return;
        }
        cancel_truststore_read(); // a newer value supersedes the one waiting for a reply
        trust_desired = desired;
        if(!truststore_configured())
        {
            finish_trust({}, std::string());
            return;
        }
        if(const int r = request_truststore(bus, config, &trust_call, on_truststore_reply, this); r < 0)
            finish_trust({}, std::string("GetManagedObjects could not be sent: ") + std::strerror(-r));
        else
            log(LogLevel::Debug, "Truststore " + config.truststore_path + ": GetManagedObjects requested");
    }

    void cancel_truststore_read()
    {
        if(trust_call)
        {
            sd_bus_slot_unref(trust_call); // cancels the pending call; its reply is discarded
            trust_call = nullptr;
        }
    }

    /**
     * Apply the value that was waiting for the Truststore read; decide_trust
     * (inputs/trust_bundle) says with which bundle, or why not. A failed read
     * is retried with the backoff until one succeeds, also while running.
     */
    void finish_trust(std::vector<TrustCertificate> certificates, const std::string &read_error)
    {
        Desired desired = trust_desired;
        // Without the retry a running instance would keep a trust set the Truststore has since changed (a CA deleted
        // or replaced) until the next certificate signal.
        trust_read_due = !read_error.empty();
        if(trust_read_due)
            arm_retry("Truststore read failed");
        const bool runner_idle = runner->completed_sequence() == runner->submitted_sequence();
        TrustDecision t = decide_trust(std::move(certificates), read_error, config, bundle, std::move(bundles_in_use), runner_idle);
        bundles_in_use = std::move(t.bundles_in_use);
        waiting_for_store = t.wait_for_store;
        if(t.keep)
        {
            log(LogLevel::Warning, "Truststore " + config.truststore_busname + " " + config.truststore_path + " unavailable: " + read_error + "; keeping the trust bundle " + bundle);
            runner->apply(desired, bundle);
            return;
        }
        if(!t.run)
        {
            // Without a certificate authority the gateway does not start, like a configuration error; the runner logs
            // the reason. The last bundle is forgotten: a later unreadable Truststore must not bring back its CAs.
            bundle.clear();
            desired.run = false;
            desired.fault = true;
            desired.reason = t.reason;
            runner->apply(desired, std::string());
            return;
        }
        if(t.bundle != bundle)
            log(LogLevel::Info, "trust: " + t.bundle + " (" + std::to_string(t.certificates) + " Truststore certificate" + (t.certificates == 1 ? "" : "s") + ")");
        bundle = t.bundle;
        runner->apply(desired, bundle);
    }

    /**
     * Settings arrive as several property writes (bmcweb turns one PATCH into N PropertiesChanged) and a settings
     * service that restarts briefly exposes its defaults. Applying each signal at once destroyed and recreated the
     * instance several times per PATCH, and an intermediate combination (ActuationEnabled before the quic:// endpoint)
     * could refuse and tear down a running instance. Every change re-arms a one-shot timer instead; apply_settings()
     * runs once when the bus has been quiet for kSettleUsec, on the complete snapshot. The usual OpenBMC settle
     * pattern (entity-manager, phosphor-fan). Replaces the direct apply_settings() calls from the bus handlers.
     */
    void schedule_apply()
    {
        uint64_t now = 0;
        int r = sd_event_now(loop, CLOCK_MONOTONIC, &now);
        if(r >= 0)
            r = settle_timer ? sd_event_source_set_time(settle_timer, now + kSettleUsec) : sd_event_add_time(loop, &settle_timer, CLOCK_MONOTONIC, now + kSettleUsec, kSettleUsec / 4, on_settle, this);
        if(r >= 0 && settle_timer)
            r = sd_event_source_set_enabled(settle_timer, SD_EVENT_ONESHOT);
        if(r < 0)
        {
            log(LogLevel::Warning, std::string("settle timer: ") + std::strerror(-r) + "; applying at once");
            apply_settings();
        }
    }
    static int on_settle(sd_event_source *, uint64_t, void *userdata)
    {
        static_cast<Daemon *>(userdata)->apply_settings();
        return 0;
    }

    /**
     * Ask the settings object for every property. Nothing waits: the reply
     * reaches on_settings_reply from the loop. A request still in flight is
     * dropped in favour of the new one.
     */
    void request_full_read(const char *why)
    {
        if(settings_call)
        {
            sd_bus_slot_unref(settings_call); // cancels the pending call; its reply is discarded
            settings_call = nullptr;
        }
        const int r = request_settings(bus, config, &settings_call, on_settings_reply, this);
        if(r < 0)
        {
            // Nothing else would trigger another read (the settings service already owns its name, so no
            // NameOwnerChanged): retry with the same backoff as a failed reply.
            log(LogLevel::Warning, std::string(why) + ": GetAll could not be sent: " + std::strerror(-r) + (settings_read ? "; keeping the last known settings" : "; not configured yet"));
            settings_error = std::string("settings object unavailable: GetAll could not be sent: ") + std::strerror(-r);
            read_due = true;
            if(!settings_read && participant)
                publish_state();
            arm_retry("GetAll send failed");
        }
        else
            log(LogLevel::Debug, std::string(why) + ": GetAll requested");
    }
};


static void runner_log(int level, const std::string &message)
{
    log(static_cast<LogLevel>(level), "gateway: " + message);
}


// GetAll reply: a fresh snapshot, or an error (service absent, object missing)
// in which case the last known settings stay in force.
static int on_settings_reply(sd_bus_message *m, void *userdata, sd_bus_error *) // NOSONAR cpp:S5008: required sd_bus_message_handler_t C callback signature
{
    auto &d = *static_cast<Daemon *>(userdata);
    sd_bus_slot_unref(d.settings_call);
    d.settings_call = nullptr;
    const sd_bus_error *e = sd_bus_message_get_error(m);
    std::string error;
    SettingsSnapshot fresh;
    if(e)
        error = "settings object unavailable: GetAll on " + d.config.settings_path + ": " + (e->message ? e->message : e->name ? e->name : "error reply");
    else if(!parse_settings_reply(m, fresh, error))
        error = "settings object unreadable: " + error;
    if(!error.empty())
    {
        // Nothing is applied from a failed read: an empty snapshot would derive "Enabled is false" and a
        // never-read settings object would look like a deliberate stop. The reason is published while Starting, the
        // last known settings stay in force otherwise, and the read is retried with backoff.
        log(LogLevel::Warning, error + (d.settings_read ? "; keeping the last known settings" : "; not configured yet"));
        d.settings_error = error;
        d.read_due = true;
        if(!d.settings_read)
            d.publish_state();
        d.arm_retry("settings read failed");
        return 0;
    }
    d.settings = fresh;
    d.settings_read = true;
    d.read_due = false;
    d.settings_error.clear();
    d.schedule_apply();
    return 0;
}


// PropertiesChanged carries the new values: apply them in place, no round
// trip. An invalidated property (value not in the signal), a read in flight,
// or no complete snapshot yet needs GetAll.
static int on_settings_changed(sd_bus_message *m, void *userdata, sd_bus_error *) // NOSONAR cpp:S5008: required sd_bus_message_handler_t C callback signature
{
    auto &d = *static_cast<Daemon *>(userdata);
    bool full_read = false;
    if(std::string error; !apply_properties_changed(m, d.settings, full_read, error))
    {
        log(LogLevel::Warning, "settings changed: " + error);
        d.request_full_read("settings changed, signal unreadable");
        return 0;
    }
    if(full_read)
    {
        d.request_full_read("settings changed, properties invalidated");
        return 0;
    }
    if(d.settings_call)
    {
        // A GetAll is still in flight: its reply would replace the whole snapshot and could undo the values this signal
        // just carried. Cancel it and read everything again from the bus's current state.
        d.request_full_read("settings changed during a read");
        return 0;
    }
    if(!d.settings_read)
    {
        // No complete snapshot yet (the startup or retry GetAll failed) and no read in flight: the signal's values are
        // kept, but a partial snapshot is never applied. A signal carrying Enabled alone would otherwise derive
        // "no collector endpoint configured", publish Stopped and send READY=1 before the settings were ever read.
        d.request_full_read("settings changed before the first complete read");
        return 0;
    }
    log(LogLevel::Debug, "settings changed: applied from the signal");
    d.schedule_apply();
    return 0;
}


static int on_name_owner_changed(sd_bus_message *m, void *userdata, sd_bus_error *) // NOSONAR cpp:S5008: required sd_bus_message_handler_t C callback signature
{
    const char *name = nullptr;
    const char *old_owner = nullptr;
    const char *new_owner = nullptr;
    if(sd_bus_message_read(m, "sss", &name, &old_owner, &new_owner) < 0)
        return 0;
    auto &d = *static_cast<Daemon *>(userdata);
    if(!name || !new_owner || !*new_owner)
        return 0;
    if(name == d.config.settings_busname)
        d.request_full_read("settings service appeared");
    else if(name == d.config.truststore_busname && d.settings_read)
    {
        log(LogLevel::Debug, "Truststore service appeared");
        d.schedule_apply();
    }
    return 0;
}


// GetManagedObjects reply from the Truststore. An error reply (service absent,
// no ObjectManager at the path) is "no certificates", logged by finish_trust.
static int on_truststore_reply(sd_bus_message *m, void *userdata, sd_bus_error *) // NOSONAR cpp:S5008: required sd_bus_message_handler_t C callback signature
{
    auto &d = *static_cast<Daemon *>(userdata);
    sd_bus_slot_unref(d.trust_call);
    d.trust_call = nullptr;
    std::vector<TrustCertificate> certificates;
    std::string error;
    if(const sd_bus_error *e = sd_bus_message_get_error(m))
        error = e->message ? e->message : e->name ? e->name : "error reply";
    else
        parse_truststore_reply(m, d.config, certificates, error);
    d.finish_trust(std::move(certificates), error);
    return 0;
}


// A certificate installed, deleted or replaced in the Truststore: rebuild the
// bundle on the settled path. An unchanged bundle keeps the running instance.
static int on_truststore_changed(sd_bus_message *m, void *userdata, sd_bus_error *) // NOSONAR cpp:S5008: required sd_bus_message_handler_t C callback signature
{
    auto &d = *static_cast<Daemon *>(userdata);
    if(!d.settings_read)
        return 0;
    log(LogLevel::Debug, std::string("Truststore changed: ") + (sd_bus_message_get_member(m) ? sd_bus_message_get_member(m) : "signal"));
    d.schedule_apply();
    return 0;
}


// The runner's worker changed the reported state (Starting, Ready, Degraded,
// Stopped, or the instance ended on its own): read it and publish.
static int on_wake(sd_event_source *, int, uint32_t, void *userdata)
{
    auto &d = *static_cast<Daemon *>(userdata);
    d.runner->on_wake();
    d.publish_state();
    return 0;
}


static std::string match_rule(const std::string &sender, const std::string &path, const char *member, const std::string &arg0)
{
    std::string rule = "type='signal',sender='" + sender + "',interface='org.freedesktop.DBus.Properties',member='" + member + "'";
    if(!path.empty())
        rule += ",path='" + path + "'";
    if(!arg0.empty())
        rule += ",arg0='" + arg0 + "'";
    return rule;
}


static int on_signal(sd_event_source *, const struct signalfd_siginfo *, void *userdata)
{
    auto &d = *static_cast<Daemon *>(userdata);
    log(LogLevel::Info, "terminating");
    notify_stopping();
    sd_event_exit(d.loop, 0);
    return 0;
}


static int on_watchdog(sd_event_source *s, uint64_t usec, void *userdata)
{
    auto &d = *static_cast<Daemon *>(userdata);
    // The loop being alive is not the daemon being alive: the work happens on the runner's worker. A worker inside one
    // library call for longer than the limit is stuck; stop pinging and leave through the normal teardown (bounded stop,
    // exit 1) so systemd restarts the unit now rather than after WatchdogSec.
    const auto busy = d.runner->busy_for();
    if(busy > Daemon::kWorkerStallLimit)
    {
        log(LogLevel::Error, "worker inside a library call for " + std::to_string(std::chrono::duration_cast<std::chrono::seconds>(busy).count()) + " s; exiting for systemd to restart the unit");
        sd_event_exit(d.loop, 1);
        return 0;
    }
    notify_watchdog();
    // A time source fires once and is then disabled; move the deadline and
    // re-arm it, or systemd sees a single ping and restarts the unit. A timer
    // that cannot be re-armed means the next ping never comes: exit now with
    // a reason in the log rather than wait for the watchdog kill.
    int r = sd_event_source_set_time(s, usec + d.watchdog_usec);
    if(r >= 0)
        r = sd_event_source_set_enabled(s, SD_EVENT_ONESHOT);
    if(r < 0)
    {
        log(LogLevel::Error, std::string("watchdog timer re-arm: ") + std::strerror(-r));
        sd_event_exit(d.loop, 1);
    }
    return 0;
}


// sd-bus synthesises org.freedesktop.DBus.Local.Disconnected on the connection
// itself when the bus goes away. A lost bus takes the published interface with
// it and there is no reconnect, so the loop ends with code 1 and systemd
// restarts the unit (Restart=always). Done as a match, not with
// sd_bus_set_exit_on_disconnect, so that the teardown after sd_event_loop
// (runner stop, wait thread joined) runs instead of exit() from inside a
// bus callback.
static int on_disconnected(sd_bus_message *, void *userdata, sd_bus_error *)
{
    auto &d = *static_cast<Daemon *>(userdata);
    log(LogLevel::Error, "bus connection lost; exiting for systemd to restart the unit");
    sd_event_exit(d.loop, 1);
    return 0;
}


/**
 * Timer accuracy for the watchdog ping. sd-event coalesces a timer within its
 * accuracy window (250 ms by default), which is longer than half of a short
 * WatchdogSec; a quarter of the ping interval keeps every ping inside the
 * deadline whatever the interval is. Never 0, which selects the default.
 */
static uint64_t watchdog_accuracy_usec(uint64_t interval)
{
    return std::max<uint64_t>(1, interval / 4);
}
}


int main(int argc, char **argv)
{
    using namespace nst::openbmc;
    using namespace nst::openbmc::gateway_main;
    Daemon d;
    const std::string config_path = argc > 1 ? argv[1] : "/etc/nst/gateway.conf";
    std::string error;
    if(!load_config_file(config_path, d.config, error))
    {
        log(LogLevel::Error, "config " + config_path + ": " + error);
        return 1;
    }
    LogLevel level = LogLevel::Info;
    if(!parse_log_level(d.config.log_level, level))
    {
        log(LogLevel::Error, "config: log_level '" + d.config.log_level + "' is not error, warning, info or debug");
        return 1;
    }
    set_log_level(level);

    // Block the termination signals before any thread exists: the runner's
    // worker (and the library's threads) inherit this mask, so SIGTERM and
    // SIGINT can only arrive through the loop's signal sources below.
    sigset_t mask;
    sigemptyset(&mask);
    sigaddset(&mask, SIGTERM);
    sigaddset(&mask, SIGINT);
    if(sigprocmask(SIG_BLOCK, &mask, nullptr) < 0)
    {
        log(LogLevel::Error, std::string("sigprocmask: ") + std::strerror(errno));
        return 1;
    }

    int r = d.config.bus == "session" ? sd_bus_open_user(&d.bus) : sd_bus_open_system(&d.bus);
    if(r < 0)
    {
        log(LogLevel::Error, std::string("cannot connect to the ") + d.config.bus + " bus: " + std::strerror(-r));
        return 1;
    }
    r = sd_event_default(&d.loop);
    if(r < 0)
    {
        log(LogLevel::Error, std::string("sd_event_default: ") + std::strerror(-r));
        return 1;
    }
    r = sd_bus_match_signal(d.bus, &d.disconnect_match, "org.freedesktop.DBus.Local", "/org/freedesktop/DBus/Local", "org.freedesktop.DBus.Local", "Disconnected", on_disconnected, &d);
    if(r < 0)
    {
        log(LogLevel::Error, std::string("match Disconnected: ") + std::strerror(-r));
        return 1;
    }
    r = sd_bus_attach_event(d.bus, d.loop, SD_EVENT_PRIORITY_NORMAL);
    if(r < 0)
    {
        log(LogLevel::Error, std::string("sd_bus_attach_event: ") + std::strerror(-r));
        return 1;
    }

    d.runner = std::make_unique<GatewayRunner>(runner_log);
    // The one interface on the object: the common participant façade, Name "gateway", Role Gateway, the state in the
    // PDI vocabulary, no methods. Its vtable is registered before the bus name is requested, so the participant is on
    // the bus from daemon start (Stopped, SettingsNotRead) and never invisible to a reader.
    Daemon *dp = &d;
    d.participant = std::make_unique<ParticipantInterface>(d.bus, d.config.dbus_path, d.pview);
    if(!d.participant->publish(error))
    {
        log(LogLevel::Error, error);
        return 1;
    }
    // The bus answers the name request on the loop. READY=1 is NOT sent here: it goes out from publish_state() when
    // the first configuration has been applied (see there). A refusal ends the daemon with code 1 (bus policy missing
    // or another owner), see README "D-Bus".
    d.busname = std::make_unique<BusName>(d.bus, DbusEndpoint{ d.config.dbus_busname, d.config.dbus_path });
    if(!d.busname->request(
           error, [] { log(LogLevel::Debug, "bus name acquired"); },
           [dp](const std::string &reason)
           {
               log(LogLevel::Error, reason);
               sd_event_exit(dp->loop, 1);
           }))
    {
        log(LogLevel::Error, error);
        return 1;
    }

    // Watches: settings PropertiesChanged, settings service (re)appearing, the
    // Truststore's certificates and service, and the runner wake-up (reported
    // state changed). A watch
    // that cannot be installed leaves the daemon deaf to its inputs, so each
    // failure is logged with the call name and ends the start before READY=1.
    struct Watch
    {
        const char *name;
        std::string rule;
        sd_bus_message_handler_t handler;
        bool truststore = false; // installed only when a Truststore is configured
    };
    const std::array watches = {
        Watch{ "match settings PropertiesChanged", match_rule(d.config.settings_busname, d.config.settings_path, "PropertiesChanged", d.config.settings_interface), on_settings_changed },
        // arg0 = the settings bus name: without it every connect and disconnect on the system bus (bmcweb clients, busctl,
        // ipmid sessions) would wake the daemon and run the handler.
        Watch{ "match NameOwnerChanged", "type='signal',sender='org.freedesktop.DBus',interface='org.freedesktop.DBus',member='NameOwnerChanged',arg0='" + d.config.settings_busname + "'",
              on_name_owner_changed },
        // Certificate installed or deleted (InterfacesAdded/Removed from the Truststore's ObjectManager) and replaced
        // (PropertiesChanged of CertificateString); the service appearing later than this daemon.
        Watch{ "match Truststore ObjectManager",
              "type='signal',sender='" + d.config.truststore_busname + "',interface='org.freedesktop.DBus.ObjectManager',path_namespace='" + d.config.truststore_path + "'", on_truststore_changed,
              true },
        Watch{ "match Truststore PropertiesChanged",
              "type='signal',sender='" + d.config.truststore_busname + "',interface='org.freedesktop.DBus.Properties',member='PropertiesChanged',path_namespace='" + d.config.truststore_path + "',arg0='"
                + contract::kTruststoreInterface + "'",
              on_truststore_changed, true },
        Watch{ "match Truststore NameOwnerChanged", "type='signal',sender='org.freedesktop.DBus',interface='org.freedesktop.DBus',member='NameOwnerChanged',arg0='" + d.config.truststore_busname + "'",
              on_name_owner_changed, true },
    };
    if(!d.truststore_configured())
        log(LogLevel::Warning, "no Truststore configured (truststore_busname and truststore_path are not set in the configuration file): QUIC egress has no Truststore certificates");
    for(const auto &w : watches)
    {
        if(w.truststore && !d.truststore_configured())
            continue;
        r = sd_bus_add_match(d.bus, nullptr, w.rule.c_str(), w.handler, &d);
        if(r < 0)
        {
            log(LogLevel::Error, std::string(w.name) + ": " + std::strerror(-r));
            return 1;
        }
    }
    r = sd_event_add_io(d.loop, &d.wake_source, d.runner->wake_fd(), EPOLLIN, on_wake, &d);
    if(r < 0)
    {
        log(LogLevel::Error, std::string("runner wake-up io source: ") + std::strerror(-r));
        return 1;
    }

    // Every event source is required: without the signal sources the unit can
    // only be killed, without the watchdog source systemd restarts it. Fail
    // before READY rather than run half-wired.
    for(const int sig : { SIGTERM, SIGINT })
    {
        r = sd_event_add_signal(d.loop, nullptr, sig, on_signal, &d);
        if(r < 0)
        {
            log(LogLevel::Error, std::string("sd_event_add_signal(") + strsignal(sig) + "): " + std::strerror(-r));
            return 1;
        }
    }
    d.watchdog_usec = watchdog_interval_usec();
    if(d.watchdog_usec > 0)
    {
        const uint64_t wd = d.watchdog_usec;
        uint64_t now = 0;
        r = sd_event_now(d.loop, CLOCK_MONOTONIC, &now);
        if(r >= 0)
            r = sd_event_add_time(d.loop, nullptr, CLOCK_MONOTONIC, now + wd, watchdog_accuracy_usec(wd), on_watchdog, &d);
        if(r < 0)
        {
            log(LogLevel::Error, std::string("watchdog timer: ") + std::strerror(-r));
            return 1;
        }
    }
    if(d.config.dbus_busname != contract::kDbusNamespace)
        log(LogLevel::Warning, "dbus_busname '" + d.config.dbus_busname + "' differs from the contract default; the installed bus policy grants ownership of '" + std::string(contract::kDbusNamespace)
                                   + "' only, so a matching policy file must be installed for this name");

    // Startup: the first GetAll is in flight when the loop starts; the runner
    // stays Starting until the reply arrives. Nothing below waits for the bus.
    d.request_full_read("startup");
    r = sd_event_loop(d.loop);
    // sd_event_loop returns the code given to sd_event_exit: 0 from on_signal,
    // 1 from on_disconnected or a failed watchdog re-arm; negative is a loop error.
    if(r < 0)
        log(LogLevel::Error, std::string("event loop: ") + std::strerror(-r));

    // Teardown: the one place the daemon waits for the worker, and only for GatewayRunner::kStopDeadline. A worker
    // stuck inside the library would otherwise keep the process alive until systemd's SIGKILL; exit 1 instead so
    // Restart= brings a fresh instance up at once.
    if(!d.runner->stop())
    {
        log(LogLevel::Error, "worker stuck; exiting without waiting for it");
        sd_bus_flush_close_unref(d.bus);
        std::_Exit(1);
    }
    d.busname.reset();
    d.participant.reset();
    if(d.wake_source)
        sd_event_source_unref(d.wake_source); // before the runner closes the eventfd: no epoll delete on a closed descriptor
    d.runner.reset();
    if(d.settle_timer)
        sd_event_source_unref(d.settle_timer);
    if(d.retry_timer)
        sd_event_source_unref(d.retry_timer);
    if(d.link_timer)
        sd_event_source_unref(d.link_timer);
    if(d.settings_call)
        sd_bus_slot_unref(d.settings_call);
    d.cancel_truststore_read();
    sd_bus_slot_unref(d.disconnect_match);
    sd_bus_flush_close_unref(d.bus);
    sd_event_unref(d.loop);
    return r == 0 ? 0 : 1;
}
