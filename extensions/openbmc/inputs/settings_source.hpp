// SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES. All rights reserved.
// SPDX-License-Identifier: Apache-2.0
#pragma once

// Inputs layer: the NST settings objects as read over D-Bus (the telemetry,
// actuation and ingress objects of the settings service), and the pure
// function that turns them, together with the configuration file, into the
// Desired value the runner executes.

#include <cstdint>
#include <optional>
#include <string>
#include <systemd/sd-bus.h>
#include "inputs/config_file.hpp"
#include "runner/desired_state.hpp"

namespace nst::openbmc
{
/** The settings objects, each one object of the settings service (contract.json "settings"). */
enum class SettingsObject
{
    Telemetry, // <settings_path>/telemetry, <settings_interface>.Telemetry: Enabled, Address, Port, Transport, AllowedTransports
    Actuation, // <settings_path>/actuation, <settings_interface>.Actuation: Enabled (the daemon reads nothing else of it)
    Ingress,   // <settings_path>/ingress, <settings_interface>.Ingress: Address, Port (gateway only; absent on a Manager without one)
};

/** Path and interface of one settings object. */
struct SettingsObjectRef
{
    std::string path;
    std::string interface;
};

/** The three objects as gateway.conf names them: they hang under the root path and interface (settings_path,
 *  settings_interface) with fixed suffixes, so one pair of keys names them all. */
struct SettingsObjects
{
    SettingsObjectRef telemetry;
    SettingsObjectRef actuation;
    SettingsObjectRef ingress;

    const SettingsObjectRef &ref(SettingsObject which) const;
    /** The object whose interface is `interface`, if any. */
    std::optional<SettingsObject> by_interface(const std::string &interface) const;
};
SettingsObjects settings_objects(const Config &config);

/** What the daemon reads of the settings objects, each value optional until read. The telemetry object gives the
 *  egress and its switch, the actuation object its switch, the ingress object the bind. */
struct SettingsSnapshot
{
    std::optional<bool> enabled;
    std::optional<std::string> address;         // collector host: IPv4, IPv6 or a DNS name
    std::optional<uint16_t> port;               // 0 = default of the transport
    std::optional<std::string> transport;       // enum tail: UDP | QUICStream | QUICDatagram; only QUICStream runs here
    std::optional<bool> actuation_enabled;
    std::optional<std::string> ingress_address; // ingress object Address; empty = gateway.conf udp_bind
    std::optional<uint16_t> ingress_port;       // ingress object Port; 0 = gateway.conf udp_port

    friend bool operator==(const SettingsSnapshot &a, const SettingsSnapshot &o)
    {
        return a.enabled == o.enabled && a.address == o.address && a.port == o.port && a.transport == o.transport && a.actuation_enabled == o.actuation_enabled
            && a.ingress_address == o.ingress_address && a.ingress_port == o.ingress_port;
    }
    friend bool operator!=(const SettingsSnapshot &a, const SettingsSnapshot &o)
    {
        return !(a == o);
    }
};

/**
 * Parse the body of a GetAll reply (a{sv}) of the object `which` into the
 * snapshot in place: the properties the daemon reads of that object are
 * set, everything else in the snapshot is kept, properties the object does
 * not have (or has with another type) are skipped. Returns false with error,
 * and the snapshot untouched, when the message cannot be read.
 */
bool parse_object_reply(sd_bus_message *reply, SettingsObject which, SettingsSnapshot &inout, std::string &error);

/**
 * Apply a PropertiesChanged signal (sa{sv}as) to a snapshot in place: the
 * signal's interface names the object (objects.by_interface) and the
 * signal's path must be that object's; its changed properties overwrite the
 * snapshot's values for that object, everything else is kept. A property
 * listed as invalidated has no value in the signal, so full_read_needed is
 * set and the caller asks the objects again. A signal of an interface that
 * is none of the objects (another interface under the root path, the root
 * interface itself included), or of one of their interfaces on another path
 * under the root, is not a settings change: the snapshot is left untouched,
 * ignored is set and true is returned, so the caller neither restarts a
 * read nor applies. A signal that carries the current values is applied
 * like any other (an idempotent write is a settings change the daemon acts
 * on). On a message that cannot be read the snapshot is left untouched and
 * false is returned with error.
 */
bool apply_properties_changed(sd_bus_message *signal, const SettingsObjects &objects, SettingsSnapshot &inout, bool &full_read_needed, bool &ignored, std::string &error);

/**
 * Send GetAll to one settings object without waiting: the reply, or the
 * error reply, reaches handler(userdata) from the bus's event loop. The
 * returned slot owns the pending call; dropping it cancels the call. Returns
 * a negative errno when the message cannot be sent. Nothing in the daemon
 * waits for a D-Bus reply on the loop thread.
 */
int request_get_all(sd_bus *bus, const Config &config, const SettingsObjectRef &object, sd_bus_slot **slot, sd_bus_message_handler_t handler, void *userdata);

/**
 * True when an error reply says the object or the interface is not there
 * (UnknownObject, UnknownInterface, UnknownMethod, UnknownProperty): the
 * shape of the image differs, not the availability of the settings service.
 * The ingress object absent means the ingress comes from gateway.conf; the
 * telemetry or the actuation object absent is a failed read like any other.
 */
bool object_absent_error(const sd_bus_error *error);

/**
 * Derive the desired gateway state from the settings and the configuration
 * file (ingress, TLS and QUIC defaults). The ingress object's Address and
 * Port win over gateway.conf udp_bind and udp_port when set (non-empty,
 * non-zero); Desired::ingress_source says which source each came from. An
 * ingress Address that is not a host name or IP address by the rules the
 * collector Address follows is malformed (Failed, InvalidConfiguration)
 * while a switch is on, as a collector Address that cannot be parsed is.
 * Never fails: an unusable configuration yields run=false with a reason.
 */
Desired derive(const SettingsSnapshot &settings, const Config &config);
}
