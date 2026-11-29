// SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES. All rights reserved.
// SPDX-License-Identifier: Apache-2.0
#pragma once

// Outputs layer: the common NST participant façade (com.nvidia.Telemetry.Nst.Participant,
// phosphor-dbus-interfaces). Every NST participant, this gateway and each producer daemon,
// publishes the same five read-only properties, Name, Role, State, Reason and Connected, and
// no method; a reader finds them by the interface name alone and composes one status view.
// It is the only interface on the gateway's object, registered before the bus name is
// requested so it is there from the moment the name arrives; it never includes the runner
// or the library, it reads a view the host fills. Name and Role never change and are never
// announced; State, Reason and Connected are announced once per change. The runner's own
// state names and its error text stay in the journal.

#include <string>
#include <systemd/sd-bus.h>
#include "contract.hpp"
#include "outputs/dbus_iface.hpp"
#include "runner/desired_state.hpp"

namespace nst::openbmc
{
/** The interface and the Role this daemon publishes. Fixed by the PDI, not configuration; the spellings come from
 *  the "participant" section of contract.json through the generated contract.hpp. */
inline constexpr const char *kParticipantInterface = contract::kParticipantInterface;
inline constexpr const char *kParticipantRoleGateway = contract::kParticipantRoleValue;
/** The Name this daemon publishes: its stable short name, for lists. */
inline constexpr const char *kParticipantNameGateway = contract::kParticipantName;

/** The PDI's State enumeration: the participant vocabulary, shared with the producers. Three states only:
 *  Stopped says why in Reason; Running means the library accepted the configuration and the ingress socket is
 *  bound (Connected says whether the egress to the collector is up; false while Running means the egress is being
 *  retried); Failed is a configuration this daemon cannot run as it is, or an instance that is not up (the runner's
 *  Degraded: create, configure or start refused, or the instance ended). A Degraded runner is never Running. */
enum class ParticipantState
{
    Stopped,
    Running,
    Failed
};
/** The PDI's Reason enumeration: why the participant is Stopped or Failed; None while Running. */
enum class ParticipantReason
{
    None,
    Disabled,
    SettingsNotRead,
    LibraryNotReady,
    InvalidConfiguration,
    TransportNotAllowed,
    IngressUnavailable,
    LibraryLost
};
/** The enum value as the PDI spells it on the wire ("com.nvidia.Telemetry.Nst.Participant.State.Running"). */
const char *participant_state_value(ParticipantState state);
const char *participant_reason_value(ParticipantReason reason);

/**
 * True when the runner's failure text says the instance could not start because an ingress socket could not be
 * bound: the runner's "start: " prefix (a failed nst_gateway_start) followed by the library's bind failure text,
 * "failed to bind UDP <address>" for the telemetry ingress or "failed to bind TCP <address>" for the actuation
 * ingress (libnst src/network/socket.cpp, kind "UDP" or "TCP", then the address and the errno text). Only a
 * Degraded runner can say so. Text matching until the library reports a distinct status code for a bind failure
 * (asked of the NST team); any other failure text reads another Reason (degraded_reason). Pure.
 */
bool ingress_unavailable(State runner_state, const std::string &last_error);

/**
 * True when the runner's failure text says the instance ended on its own: the runner's "gateway workers ended: "
 * prefix (GatewayRunner::handle_instance_ended, after nst_gateway_wait returned without a stop) followed by the
 * library's detail. Only a Degraded runner can say so. Pure.
 */
bool library_lost(State runner_state, const std::string &last_error);

/**
 * The Reason of a Degraded runner, from its failure text: IngressUnavailable for a start whose ingress could not be
 * bound (ingress_unavailable), LibraryLost for an instance that ended on its own (library_lost), InvalidConfiguration
 * for any other create, configure or start refusal (a CA file the library cannot load, a URI it rejects). Pure.
 */
ParticipantReason degraded_reason(const std::string &last_error);

/**
 * The gateway's runner state in the participant vocabulary. Not enabled (runner Stopped) is Stopped, unless the
 * runner is stopped because the stored configuration is unusable (Desired::malformed): then Failed. Starting (settings
 * not read, or applying) is Stopped with the reason. Ready is Running, whether or not the collector connection is up
 * (the library retries by itself; Connected says). Degraded is Failed, always: the instance is not up (create,
 * configure or start refused, or it ended); egress problems never make the runner Degraded. The runner's own retry
 * (2 s doubling to 30 s) clears it to Running when a start succeeds. Pure.
 */
ParticipantState participant_state(State runner_state, bool config_malformed);

/**
 * The Reason for a participant state derived from the gateway view. Stopped: Disabled (both switches off),
 * SettingsNotRead (no settings reply yet) or LibraryNotReady (the instance is being created for an applied
 * configuration). Failed with the runner Degraded: degraded_reason (IngressUnavailable, LibraryLost or
 * InvalidConfiguration; all three clear by themselves on a successful retry). Failed with the runner Stopped:
 * TransportNotAllowed (the stored Transport is not the QUIC stream) or InvalidConfiguration (no endpoint while a
 * switch is on, or an Address that is not a host name or IP address). Running: None. Pure.
 */
ParticipantReason participant_reason(ParticipantState state, const GatewayView &gateway);

/** The changing properties as last derived; the host owns one and refreshes it from the GatewayView. */
struct ParticipantView
{
    ParticipantState state = ParticipantState::Stopped;
    ParticipantReason reason = ParticipantReason::SettingsNotRead;
    bool connected = false;

    /**
     * Derive State, Reason and Connected from the gateway view. Returns true when one of the three differs from
     * the current value (the host then emits PropertiesChanged); false means nothing is announced. Pure apart from
     * the fields it updates.
     */
    bool update(const GatewayView &gateway);
};

/**
 * Serves com.nvidia.Telemetry.Nst.Participant on the gateway's object, the only vtable there. The bus name is
 * owned by BusName (dbus_iface.hpp), requested after this vtable is registered. Every property is read from the
 * view at request time; refresh() emits PropertiesChanged for State, Reason and Connected (Name and Role are
 * constant and never in a change signal). No methods.
 */
class ParticipantInterface
{
public:
    ParticipantInterface(sd_bus *bus, std::string path, const ParticipantView &view);
    ~ParticipantInterface();
    ParticipantInterface(const ParticipantInterface &) = delete;
    ParticipantInterface &operator=(const ParticipantInterface &) = delete;

    /** Register the vtable. Returns false with error when sd-bus refuses it locally. */
    bool publish(std::string &error);
    /** Emit PropertiesChanged for State, Reason and Connected. */
    void refresh();

    const ParticipantView &view() const
    {
        return _view;
    }
    const std::string &path() const
    {
        return _path;
    }

private:
    sd_bus *_bus;
    std::string _path;
    const ParticipantView &_view;
    sd_bus_slot *_slot = nullptr;
};
}
