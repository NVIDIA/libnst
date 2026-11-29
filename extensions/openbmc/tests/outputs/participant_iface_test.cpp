// SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES. All rights reserved.
// SPDX-License-Identifier: Apache-2.0
// Outputs layer: the common Participant façade (com.nvidia.Telemetry.Nst.Participant), the one interface on the object:
// five properties, no method.
// The mapping and the view are pure and tested without a bus; the vtable cases need a session bus
// (tests/with_session_bus.sh) and skip otherwise.
#include <atomic>
#include <catch2/catch_test_macros.hpp>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <string>
#include <systemd/sd-bus.h>
#include <thread>
#include "contract.hpp"
#include "outputs/dbus_iface.hpp"
#include "outputs/participant_iface.hpp"

using namespace nst::openbmc;

TEST_CASE("participant state is one of three: Stopped, Running, Failed", "[outputs][participant]")
{
    // not enabled: Stopped; enabled with an unusable stored configuration: Failed
    CHECK(participant_state(State::Stopped, false) == ParticipantState::Stopped);
    CHECK(participant_state(State::Stopped, true) == ParticipantState::Failed);
    // settings not read or applying: Stopped (the Reason says which)
    CHECK(participant_state(State::Starting, false) == ParticipantState::Stopped);
    // Ready, connected or not: Running (the library accepted the configuration, the ingress is bound)
    CHECK(participant_state(State::Ready, false) == ParticipantState::Running);
    // Degraded (the instance is not up, the runner retries): Failed, never Running, whatever the configuration
    CHECK(participant_state(State::Degraded, false) == ParticipantState::Failed);
    CHECK(participant_state(State::Degraded, true) == ParticipantState::Failed);
}


TEST_CASE("a Degraded runner's Reason comes from its failure text: bind, ended, anything else", "[outputs][participant]")
{
    // the runner's "gateway workers ended: " prefix (handle_instance_ended) after nst_gateway_wait returned without a stop
    CHECK(library_lost(State::Degraded, "gateway workers ended: output thread exited"));
    CHECK(library_lost(State::Degraded, "gateway workers ended: NST_GATEWAY_STATUS_RUNTIME_ERROR"));
    CHECK_FALSE(library_lost(State::Degraded, "start: runtime error"));
    CHECK_FALSE(library_lost(State::Degraded, "workers ended"));                            // not the runner's text
    CHECK_FALSE(library_lost(State::Ready, "gateway workers ended: output thread exited")); // only a Degraded runner
    CHECK_FALSE(library_lost(State::Stopped, "gateway workers ended: output thread exited"));
    CHECK(degraded_reason("start: failed to bind UDP 0.0.0.0:10001: Address already in use") == ParticipantReason::IngressUnavailable);
    CHECK(degraded_reason("start: failed to bind TCP 0.0.0.0:10001: Address already in use") == ParticipantReason::IngressUnavailable);
    CHECK(degraded_reason("gateway workers ended: output thread exited") == ParticipantReason::LibraryLost);
    // create, configure or any other start refusal: the configuration cannot be run as it is
    CHECK(degraded_reason("create: NST_GATEWAY_STATUS_OUT_OF_MEMORY") == ParticipantReason::InvalidConfiguration);
    CHECK(degraded_reason("set_quic_tls: cannot read CA file") == ParticipantReason::InvalidConfiguration);
    CHECK(degraded_reason("start: runtime error") == ParticipantReason::InvalidConfiguration);
    CHECK(degraded_reason("start: failed to create UDP socket for 0.0.0.0:10001: Too many open files") == ParticipantReason::InvalidConfiguration);
    CHECK(degraded_reason("") == ParticipantReason::InvalidConfiguration);
}


TEST_CASE("a bind failure is recognised by the library's text behind the runner's start prefix", "[outputs][participant]")
{
    // libnst socket.cpp: "failed to bind " + kind + " " + description (+ errno text); kind UDP for the telemetry
    // ingress, TCP for the actuation ingress; the runner puts "start: " in front of a failed nst_gateway_start
    CHECK(ingress_unavailable(State::Degraded, "start: failed to bind UDP 0.0.0.0:10001: Address already in use"));
    CHECK(ingress_unavailable(State::Degraded, "start: failed to bind TCP 0.0.0.0:10001: Address already in use"));
    CHECK(ingress_unavailable(State::Degraded, "start: failed to bind UDP 10.0.0.9:10001: Cannot assign requested address"));
    // other start failures, a lost instance and a configure failure are not a bind failure (they read Failed too, with another Reason)
    CHECK_FALSE(ingress_unavailable(State::Degraded, "start: failed to create UDP socket for 0.0.0.0:10001: Too many open files"));
    CHECK_FALSE(ingress_unavailable(State::Degraded, "start: no usable address family for UDP 0.0.0.0:10001"));
    CHECK_FALSE(ingress_unavailable(State::Degraded, "start: runtime error"));
    CHECK_FALSE(ingress_unavailable(State::Degraded, "gateway workers ended: output thread exited"));
    CHECK_FALSE(ingress_unavailable(State::Degraded, "set_quic_tls: cannot read CA file"));
    CHECK_FALSE(ingress_unavailable(State::Degraded, "failed to bind UDP 0.0.0.0:10001: Address already in use")); // not a start failure text
    // the text alone never decides: only a Degraded runner can be IngressUnavailable
    CHECK_FALSE(ingress_unavailable(State::Ready, "start: failed to bind UDP 0.0.0.0:10001: Address already in use"));
    CHECK_FALSE(ingress_unavailable(State::Stopped, "start: failed to bind UDP 0.0.0.0:10001: Address already in use"));
    CHECK_FALSE(ingress_unavailable(State::Starting, ""));
}


TEST_CASE("participant view reports a change only when State, Reason or Connected moved", "[outputs][participant]")
{
    GatewayView g;
    ParticipantView p;
    // initial view: Stopped, SettingsNotRead; the default already says so (object on the bus from start)
    CHECK(p.state == ParticipantState::Stopped);
    CHECK(p.reason == ParticipantReason::SettingsNotRead);
    CHECK_FALSE(p.connected);
    CHECK_FALSE(p.update(g)); // same as the default: nothing moves
    g.last_error = "settings object unavailable: GetAll on /x: no reply";
    CHECK_FALSE(p.update(g)); // the runner's text is not a property: a changed text alone announces nothing
    // applied configuration whose instance is still being created: Stopped, LibraryNotReady
    g.last_error.clear();
    g.applied.run = true;
    g.applied.egress_uri = "quic://collector.example:9095";
    REQUIRE(p.update(g));
    CHECK(p.state == ParticipantState::Stopped);
    CHECK(p.reason == ParticipantReason::LibraryNotReady);
    CHECK_FALSE(p.connected);
    // Ready on a QUIC egress, connected
    g.state = State::Ready;
    g.egress_connected = true;
    REQUIRE(p.update(g));
    CHECK(p.state == ParticipantState::Running);
    CHECK(p.reason == ParticipantReason::None);
    CHECK(p.connected);
    // connection lost while Ready: still Running (the library retries the egress), Connected false
    g.egress_connected = false;
    REQUIRE(p.update(g));
    CHECK(p.state == ParticipantState::Running);
    CHECK(p.reason == ParticipantReason::None);
    CHECK_FALSE(p.connected);
    CHECK_FALSE(p.update(g));
    // a start refused for another reason than a bind (the runner is Degraded and retries): Failed, InvalidConfiguration,
    // never Running; a stale connection sample cannot make it look connected
    g.state = State::Degraded;
    g.last_error = "start: runtime error";
    REQUIRE(p.update(g));
    CHECK(p.state == ParticipantState::Failed);
    CHECK(p.reason == ParticipantReason::InvalidConfiguration);
    CHECK_FALSE(p.connected);
    g.egress_connected = true;
    CHECK_FALSE(p.update(g));
    CHECK_FALSE(p.connected);
    g.egress_connected = false;
    // the instance ended on its own (the runner's text): Failed, LibraryLost, until the retry starts it again
    g.last_error = "gateway workers ended: output thread exited";
    REQUIRE(p.update(g));
    CHECK(p.state == ParticipantState::Failed);
    CHECK(p.reason == ParticipantReason::LibraryLost);
    CHECK_FALSE(p.connected);
    CHECK_FALSE(p.update(g)); // the retry ending the same way announces nothing
    // the retry succeeds: Running again, the reason clears by itself
    g.state = State::Ready;
    g.last_error.clear();
    REQUIRE(p.update(g));
    CHECK(p.state == ParticipantState::Running);
    CHECK(p.reason == ParticipantReason::None);
    // stopped by the settings: Disabled
    g.state = State::Stopped;
    g.last_error = "Enabled and ActuationEnabled are false";
    g.applied.run = false;
    REQUIRE(p.update(g));
    CHECK(p.state == ParticipantState::Stopped);
    CHECK(p.reason == ParticipantReason::Disabled);
    CHECK_FALSE(p.connected);
    // stopped because the stored configuration is unusable: Failed, InvalidConfiguration
    g.last_error = "no collector endpoint configured (Address is empty)";
    g.applied.malformed = true;
    REQUIRE(p.update(g));
    CHECK(p.state == ParticipantState::Failed);
    CHECK(p.reason == ParticipantReason::InvalidConfiguration);
    CHECK_FALSE(p.update(g));
    // a transport this gateway cannot use: Failed, TransportNotAllowed
    g.last_error = "egress transport UDP is not supported on this gateway; QUICStream only";
    g.applied.transport_not_allowed = true;
    REQUIRE(p.update(g));
    CHECK(p.state == ParticipantState::Failed);
    CHECK(p.reason == ParticipantReason::TransportNotAllowed);
    CHECK_FALSE(p.update(g));
}


TEST_CASE("a start that cannot bind the ingress is Failed/IngressUnavailable until the retry binds it", "[outputs][participant]")
{
    GatewayView g;
    ParticipantView p;
    g.applied.run = true;
    g.applied.egress_uri = "quic://collector.example:9095";
    g.applied.udp_bind = "0.0.0.0";
    g.applied.udp_port = 10001;
    // the runner is Degraded on the library's bind failure text: Failed, IngressUnavailable, not connected
    g.state = State::Degraded;
    g.last_error = "start: failed to bind UDP 0.0.0.0:10001: Address already in use";
    REQUIRE(p.update(g));
    CHECK(p.state == ParticipantState::Failed);
    CHECK(p.reason == ParticipantReason::IngressUnavailable);
    CHECK_FALSE(p.connected);
    CHECK_FALSE(p.update(g)); // the retry failing the same way announces nothing
    // the actuation ingress failing instead reads the same
    g.last_error = "start: failed to bind TCP 0.0.0.0:10001: Address already in use";
    CHECK_FALSE(p.update(g));
    CHECK(p.reason == ParticipantReason::IngressUnavailable);
    // the runner's retry (same configuration, 2 s doubling to 30 s) binds the port: Running, the reason clears by itself
    g.state = State::Ready;
    g.last_error.clear();
    REQUIRE(p.update(g));
    CHECK(p.state == ParticipantState::Running);
    CHECK(p.reason == ParticipantReason::None);
    CHECK_FALSE(p.connected); // the egress connects after Ready; the link poll sets it
    g.egress_connected = true;
    REQUIRE(p.update(g));
    CHECK(p.connected);
    // a bind failure after a different start failure: Failed/InvalidConfiguration gives way to Failed/IngressUnavailable
    g.egress_connected = false;
    g.state = State::Degraded;
    g.last_error = "start: runtime error";
    REQUIRE(p.update(g));
    CHECK(p.state == ParticipantState::Failed);
    CHECK(p.reason == ParticipantReason::InvalidConfiguration);
    g.last_error = "start: failed to bind UDP 0.0.0.0:10001: Address already in use";
    REQUIRE(p.update(g));
    CHECK(p.state == ParticipantState::Failed);
    CHECK(p.reason == ParticipantReason::IngressUnavailable);
    // a settings change while the port is busy: both switches off ends the retry, Stopped/Disabled
    g.state = State::Stopped;
    g.last_error = "Enabled and ActuationEnabled are false";
    g.applied.run = false;
    REQUIRE(p.update(g));
    CHECK(p.state == ParticipantState::Stopped);
    CHECK(p.reason == ParticipantReason::Disabled);
}


TEST_CASE("participant state values are the PDI's", "[outputs][participant]")
{
    CHECK(std::string(participant_state_value(ParticipantState::Running)) == "com.nvidia.Telemetry.Nst.Participant.State.Running");
    CHECK(std::string(participant_state_value(ParticipantState::Failed)) == "com.nvidia.Telemetry.Nst.Participant.State.Failed");
    CHECK(std::string(participant_reason_value(ParticipantReason::None)) == "com.nvidia.Telemetry.Nst.Participant.Reason.None");
    CHECK(std::string(participant_reason_value(ParticipantReason::TransportNotAllowed)) == "com.nvidia.Telemetry.Nst.Participant.Reason.TransportNotAllowed");
    CHECK(std::string(participant_reason_value(ParticipantReason::IngressUnavailable)) == "com.nvidia.Telemetry.Nst.Participant.Reason.IngressUnavailable");
    CHECK(std::string(participant_reason_value(ParticipantReason::LibraryLost)) == "com.nvidia.Telemetry.Nst.Participant.Reason.LibraryLost");
    CHECK(std::string(kParticipantInterface) == "com.nvidia.Telemetry.Nst.Participant");
    CHECK(std::string(kParticipantNameGateway) == "gateway");
}


namespace
{
struct Bus
{
    sd_bus *bus = nullptr;
    Bus()
    {
        sd_bus_open_user(&bus);
    }
    Bus(const Bus &) = delete;
    Bus &operator=(const Bus &) = delete;
    ~Bus()
    {
        if(bus)
            sd_bus_flush_close_unref(bus);
    }
};

struct Pump
{
    sd_bus *bus;
    std::atomic<bool> stop = false;
    std::thread thread;
    explicit Pump(sd_bus *b)
        : bus(b)
    {
        thread = std::thread(
            [this]
            {
                while(!stop)
                {
                    const int r = sd_bus_process(bus, nullptr);
                    if(r < 0)
                        break;
                    if(r == 0)
                        sd_bus_wait(bus, 100000);
                }
            });
    }
    Pump(const Pump &) = delete;
    Pump &operator=(const Pump &) = delete;
    ~Pump()
    {
        stop = true;
        if(thread.joinable())
            thread.join();
    }
};

bool wait_name(const BusName &name, int timeout_ms = 3000)
{
    for(int waited = 0; waited < timeout_ms; waited += 10)
    {
        if(name.name_acquired())
            return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    return name.name_acquired();
}

std::string introspect(sd_bus *bus, const char *busname, const char *path)
{
    sd_bus_error err = SD_BUS_ERROR_NULL;
    sd_bus_message *reply = nullptr;
    const int r = sd_bus_call_method(bus, busname, path, "org.freedesktop.DBus.Introspectable", "Introspect", &err, &reply, "");
    std::string xml;
    if(r >= 0)
    {
        if(const char *s = nullptr; sd_bus_message_read(reply, "s", &s) >= 0 && s)
            xml = s;
        sd_bus_message_unref(reply);
    }
    sd_bus_error_free(&err);
    return xml;
}

std::string get_string(sd_bus *bus, const char *busname, const char *path, const char *prop)
{
    sd_bus_error err = SD_BUS_ERROR_NULL;
    sd_bus_message *reply = nullptr;
    const int r = sd_bus_get_property(bus, busname, path, kParticipantInterface, prop, &err, &reply, "s");
    INFO("property " << prop << ": " << (err.message ? err.message : ""));
    CHECK(r >= 0);
    sd_bus_error_free(&err);
    std::string out;
    if(r >= 0)
    {
        const char *raw = nullptr;
        if(sd_bus_message_read(reply, "s", &raw) > 0 && raw)
            out = raw;
        sd_bus_message_unref(reply);
    }
    return out;
}

/** Call a method on the participant interface; returns the error name ("" on success). */
std::string call(sd_bus *bus, const char *busname, const char *path, const char *method)
{
    sd_bus_error err = SD_BUS_ERROR_NULL;
    sd_bus_message *reply = nullptr;
    const int r = sd_bus_call_method(bus, busname, path, kParticipantInterface, method, &err, &reply, "");
    std::string name = r < 0 && err.name ? err.name : "";
    if(reply)
        sd_bus_message_unref(reply);
    sd_bus_error_free(&err);
    return name;
}

/** Read a boolean property. */
bool get_bool(sd_bus *bus, const char *busname, const char *path, const char *prop)
{
    sd_bus_error err = SD_BUS_ERROR_NULL;
    sd_bus_message *reply = nullptr;
    const int r = sd_bus_get_property(bus, busname, path, kParticipantInterface, prop, &err, &reply, "b");
    INFO("property " << prop << ": " << (err.message ? err.message : ""));
    CHECK(r >= 0);
    sd_bus_error_free(&err);
    int out = 0;
    if(r >= 0)
    {
        sd_bus_message_read(reply, "b", &out);
        sd_bus_message_unref(reply);
    }
    return out != 0;
}

/** The error name a string property read returns, "" when it succeeds. */
std::string get_error(sd_bus *bus, const char *busname, const char *path, const char *prop)
{
    sd_bus_error err = SD_BUS_ERROR_NULL;
    sd_bus_message *reply = nullptr;
    const int r = sd_bus_get_property(bus, busname, path, kParticipantInterface, prop, &err, &reply, "s");
    std::string name = r < 0 && err.name ? err.name : "";
    if(reply)
        sd_bus_message_unref(reply);
    sd_bus_error_free(&err);
    return name;
}
}


TEST_CASE("participant facade is the only interface on the object, serves the five properties and no method", "[outputs][participant][dbus]")
{
    Bus server;
    Bus client;
    if(const bool provisioned = std::getenv("DBUS_SESSION_BUS_ADDRESS") != nullptr; !provisioned && (!server.bus || !client.bus))
        SKIP("no session bus");
    REQUIRE(server.bus != nullptr);
    REQUIRE(client.bus != nullptr);
    GatewayView gview;
    ParticipantView pview;
    pview.update(gview);
    const DbusEndpoint ep{ "test.nst.ext.participant", contract::kDbusDefaultPath };
    BusName name(server.bus, ep);
    ParticipantInterface participant(server.bus, ep.path, pview);
    std::string error;
    REQUIRE(participant.publish(error)); // the vtable first, then the name: the object is complete when the name arrives
    REQUIRE(name.request(error));
    // sd-bus is not thread-safe and the property callbacks read the view: the pump is stopped (joined) while the test
    // moves the view and emits, and started again for the client's reads
    auto pump = std::make_unique<Pump>(server.bus);
    REQUIRE(wait_name(name));
    // the object carries the participant interface and no gateway-specific interface; the interface has no method
    const std::string xml = introspect(client.bus, ep.busname.c_str(), ep.path.c_str());
    REQUIRE_FALSE(xml.empty());
    CHECK(xml.find(std::string("<interface name=\"") + kParticipantInterface + "\">") != std::string::npos);
    CHECK(xml.find("Gateway1") == std::string::npos);
    const size_t iface_at = xml.find(std::string("<interface name=\"") + kParticipantInterface + "\">");
    const std::string iface_xml = xml.substr(iface_at, xml.find("</interface>", iface_at) - iface_at);
    CHECK(iface_xml.find("<method") == std::string::npos); // the standard interfaces have methods; this one has none
    CHECK(xml.find("<method name=\"Apply\"") == std::string::npos);
    CHECK(xml.find("<property name=\"Message\"") == std::string::npos);
    CHECK(xml.find("<property name=\"Generation\"") == std::string::npos);
    for(const char *prop : { "Name", "Role", "State", "Reason", "Connected" })
        CHECK(xml.find(std::string("<property name=\"") + prop + "\"") != std::string::npos);
    // Name and Role are constant: sd-bus marks them so in the introspection, and they are never in a change signal
    const auto annotated_const = [&xml](const char *prop)
    {
        const size_t at = xml.find(std::string("<property name=\"") + prop + "\"");
        const size_t next = xml.find("<property", at + 1);
        const std::string block = at == std::string::npos ? std::string() : xml.substr(at, next == std::string::npos ? std::string::npos : next - at);
        return block.find("EmitsChangedSignal\" value=\"const\"") != std::string::npos;
    };
    CHECK(annotated_const("Name"));
    CHECK(annotated_const("Role"));
    CHECK_FALSE(annotated_const("State"));

    CHECK(get_string(client.bus, ep.busname.c_str(), ep.path.c_str(), "Name") == "gateway");
    CHECK(get_string(client.bus, ep.busname.c_str(), ep.path.c_str(), "Role") == kParticipantRoleGateway);
    CHECK(get_string(client.bus, ep.busname.c_str(), ep.path.c_str(), "State") == "com.nvidia.Telemetry.Nst.Participant.State.Stopped");
    CHECK(get_string(client.bus, ep.busname.c_str(), ep.path.c_str(), "Reason") == "com.nvidia.Telemetry.Nst.Participant.Reason.SettingsNotRead");
    CHECK_FALSE(get_bool(client.bus, ep.busname.c_str(), ep.path.c_str(), "Connected"));
    // the retired names are gone from the wire
    CHECK(get_error(client.bus, ep.busname.c_str(), ep.path.c_str(), "Message") == "org.freedesktop.DBus.Error.UnknownProperty");
    CHECK(get_error(client.bus, ep.busname.c_str(), ep.path.c_str(), "Generation") == "org.freedesktop.DBus.Error.UnknownProperty");
    CHECK(call(client.bus, ep.busname.c_str(), ep.path.c_str(), "Apply") == "org.freedesktop.DBus.Error.UnknownMethod");
    CHECK(call(client.bus, ep.busname.c_str(), ep.path.c_str(), "Start") == "org.freedesktop.DBus.Error.UnknownMethod");

    // the view moves to Failed/IngressUnavailable: the wire reads it after refresh()
    pump.reset();
    gview.state = State::Degraded;
    gview.applied.run = true;
    gview.applied.egress_uri = "quic://collector.example:9095";
    gview.last_error = "start: failed to bind UDP 127.0.0.1:47771: Address already in use";
    REQUIRE(pview.update(gview));
    participant.refresh();
    pump = std::make_unique<Pump>(server.bus);
    CHECK(get_string(client.bus, ep.busname.c_str(), ep.path.c_str(), "State") == "com.nvidia.Telemetry.Nst.Participant.State.Failed");
    CHECK(get_string(client.bus, ep.busname.c_str(), ep.path.c_str(), "Reason") == "com.nvidia.Telemetry.Nst.Participant.Reason.IngressUnavailable");
}
