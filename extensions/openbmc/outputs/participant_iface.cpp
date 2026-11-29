// SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES. All rights reserved.
// SPDX-License-Identifier: Apache-2.0
#include "outputs/participant_iface.hpp"
#include <cstring>
#include <systemd/sd-bus.h>
#include "outputs/log.hpp"

namespace nst::openbmc
{
namespace
{
namespace prop
{
constexpr const char *Name = "Name";
constexpr const char *Role = "Role";
constexpr const char *State = "State";
constexpr const char *Reason = "Reason";
constexpr const char *Connected = "Connected";
}

// The runner's failure text for a start whose ingress could not be bound. "start: " is the runner's prefix for a
// failed nst_gateway_start (runner/gateway_runner.cpp); the rest is the library's own text from
// libnst/src/network/socket.cpp: "failed to bind " + kind + " " + description, kind "UDP" for the telemetry ingress
// (network_transport_udp.cpp) and "TCP" for the actuation ingress (network_transport_tcp.cpp), then the errno text
// ("Address already in use", "Cannot assign requested address"). Matching the text is a stand-in: a distinct library
// status code for a bind failure is asked of the NST team, and the classification moves to it when it exists.
constexpr const char *kStartBindPrefixes[] = { "start: failed to bind UDP ", "start: failed to bind TCP " };
// The runner's failure text for an instance that ended on its own (GatewayRunner::handle_instance_ended):
// "gateway workers ended: " followed by the status text of nst_gateway_wait.
constexpr const char *kInstanceEndedPrefix = "gateway workers ended: ";

bool starts_with(const std::string &text, const char *prefix)
{
    return text.rfind(prefix, 0) == 0;
}
}


const char *participant_state_value(ParticipantState state)
{
    switch(state)
    {
    case ParticipantState::Stopped:
        return "com.nvidia.Telemetry.Nst.Participant.State.Stopped";
    case ParticipantState::Running:
        return "com.nvidia.Telemetry.Nst.Participant.State.Running";
    case ParticipantState::Failed:
        return "com.nvidia.Telemetry.Nst.Participant.State.Failed";
    }
    return "com.nvidia.Telemetry.Nst.Participant.State.Failed";
}


const char *participant_reason_value(ParticipantReason reason)
{
    switch(reason)
    {
    case ParticipantReason::None:
        return "com.nvidia.Telemetry.Nst.Participant.Reason.None";
    case ParticipantReason::Disabled:
        return "com.nvidia.Telemetry.Nst.Participant.Reason.Disabled";
    case ParticipantReason::SettingsNotRead:
        return "com.nvidia.Telemetry.Nst.Participant.Reason.SettingsNotRead";
    case ParticipantReason::LibraryNotReady:
        return "com.nvidia.Telemetry.Nst.Participant.Reason.LibraryNotReady";
    case ParticipantReason::InvalidConfiguration:
        return "com.nvidia.Telemetry.Nst.Participant.Reason.InvalidConfiguration";
    case ParticipantReason::TransportNotAllowed:
        return "com.nvidia.Telemetry.Nst.Participant.Reason.TransportNotAllowed";
    case ParticipantReason::IngressUnavailable:
        return "com.nvidia.Telemetry.Nst.Participant.Reason.IngressUnavailable";
    case ParticipantReason::LibraryLost:
        return "com.nvidia.Telemetry.Nst.Participant.Reason.LibraryLost";
    }
    return "com.nvidia.Telemetry.Nst.Participant.Reason.InvalidConfiguration";
}


bool ingress_unavailable(State runner_state, const std::string &last_error)
{
    if(runner_state != State::Degraded)
        return false;
    for(const char *prefix : kStartBindPrefixes)
        if(starts_with(last_error, prefix))
            return true;
    return false;
}


bool library_lost(State runner_state, const std::string &last_error)
{
    return runner_state == State::Degraded && starts_with(last_error, kInstanceEndedPrefix);
}


ParticipantReason degraded_reason(const std::string &last_error)
{
    if(ingress_unavailable(State::Degraded, last_error))
        return ParticipantReason::IngressUnavailable;
    if(library_lost(State::Degraded, last_error))
        return ParticipantReason::LibraryLost;
    return ParticipantReason::InvalidConfiguration;
}


ParticipantReason participant_reason(ParticipantState state, const GatewayView &gateway)
{
    const Desired &d = gateway.applied;
    switch(state)
    {
    case ParticipantState::Running:
        return ParticipantReason::None;
    case ParticipantState::Failed:
        if(gateway.state == State::Degraded)
            return degraded_reason(gateway.last_error); // the instance is not up; the text says why
        return d.transport_not_allowed ? ParticipantReason::TransportNotAllowed : ParticipantReason::InvalidConfiguration;
    case ParticipantState::Stopped:
        break;
    }
    if(gateway.state == State::Starting)
        // settings not read yet, or an applied configuration whose instance the runner is still creating
        return d.run ? ParticipantReason::LibraryNotReady : ParticipantReason::SettingsNotRead;
    return ParticipantReason::Disabled;
}


ParticipantState participant_state(State runner_state, bool config_malformed)
{
    switch(runner_state)
    {
    case State::Stopped:
        return config_malformed ? ParticipantState::Failed : ParticipantState::Stopped;
    case State::Starting:
        return ParticipantState::Stopped;
    case State::Degraded:
        // the instance is not up (create, configure or start refused, or it ended): never Running; the runner's
        // retry clears it, the Reason says why (degraded_reason)
        return ParticipantState::Failed;
    case State::Ready:
        return ParticipantState::Running;
    }
    return ParticipantState::Failed;
}


bool ParticipantView::update(const GatewayView &gateway)
{
    const Desired &d = gateway.applied;
    const ParticipantState next = participant_state(gateway.state, !d.run && d.malformed);
    const ParticipantReason next_reason = participant_reason(next, gateway);
    // Connected is the egress link of a Ready instance; Running is Ready only, so the state alone decides
    const bool next_connected = next == ParticipantState::Running && gateway.state == State::Ready && gateway.egress_connected;
    if(next == state && next_reason == reason && next_connected == connected)
        return false;
    state = next;
    reason = next_reason;
    connected = next_connected;
    return true;
}


// ---- sd-bus vtable -------------------------------------------------------------------------

static int get_property(sd_bus *, const char *, const char *, const char *property, sd_bus_message *reply, void *userdata, sd_bus_error *) // NOSONAR cpp:S5008 sd-bus callback type
{
    const auto &self = *static_cast<ParticipantInterface *>(userdata);
    const ParticipantView &v = self.view();
    if(std::strcmp(property, prop::Name) == 0)
        return sd_bus_message_append(reply, "s", kParticipantNameGateway);
    if(std::strcmp(property, prop::Role) == 0)
        return sd_bus_message_append(reply, "s", kParticipantRoleGateway);
    if(std::strcmp(property, prop::State) == 0)
        return sd_bus_message_append(reply, "s", participant_state_value(v.state));
    if(std::strcmp(property, prop::Reason) == 0)
        return sd_bus_message_append(reply, "s", participant_reason_value(v.reason));
    if(std::strcmp(property, prop::Connected) == 0)
        return sd_bus_message_append(reply, "b", v.connected ? 1 : 0);
    return -EINVAL;
}


// Five properties, no method. Name and Role are constant (never in PropertiesChanged); the other three announce
// their changes.
constexpr unsigned long kFlags = SD_BUS_VTABLE_PROPERTY_EMITS_CHANGE;
const sd_bus_vtable kParticipantVtable[] = { // NOSONAR cpp:S5945 sd-bus requires a C array of sd_bus_vtable
    SD_BUS_VTABLE_START(0), SD_BUS_PROPERTY(prop::Name, "s", get_property, 0, SD_BUS_VTABLE_PROPERTY_CONST), SD_BUS_PROPERTY(prop::Role, "s", get_property, 0, SD_BUS_VTABLE_PROPERTY_CONST),
    SD_BUS_PROPERTY(prop::State, "s", get_property, 0, kFlags), SD_BUS_PROPERTY(prop::Reason, "s", get_property, 0, kFlags), SD_BUS_PROPERTY(prop::Connected, "b", get_property, 0, kFlags),
    SD_BUS_VTABLE_END
};


ParticipantInterface::ParticipantInterface(sd_bus *bus, std::string path, const ParticipantView &view)
    : _bus(bus)
    , _path(std::move(path))
    , _view(view)
{
}


ParticipantInterface::~ParticipantInterface()
{
    if(_slot)
        sd_bus_slot_unref(_slot);
}


bool ParticipantInterface::publish(std::string &error)
{
    const int r = sd_bus_add_object_vtable(_bus, &_slot, _path.c_str(), kParticipantInterface, kParticipantVtable, this);
    if(r < 0)
    {
        error = std::string("add_object_vtable ") + kParticipantInterface + ": " + std::strerror(-r);
        return false;
    }
    return true;
}


void ParticipantInterface::refresh()
{
    const int r = sd_bus_emit_properties_changed(_bus, _path.c_str(), kParticipantInterface, prop::State, prop::Reason, prop::Connected, nullptr);
    if(r < 0)
        log(LogLevel::Warning, std::string("Participant PropertiesChanged not emitted: ") + std::strerror(-r));
}
}
