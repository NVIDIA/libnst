// SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES. All rights reserved.
// SPDX-License-Identifier: Apache-2.0
#pragma once

// Inputs layer: the settings object (xyz.openbmc_project.Telemetry.Nst) as
// read over D-Bus, and the pure function that turns it, together with the
// configuration file, into the Desired value the runner executes.

#include <cstdint>
#include <optional>
#include <string>
#include <systemd/sd-bus.h>
#include "inputs/config_file.hpp"
#include "runner/desired_state.hpp"

namespace nst::openbmc
{
/** The settings object as read: the five properties of the interface, each optional until read (contract.json "settings"). */
struct SettingsSnapshot
{
    std::optional<bool> enabled;
    std::optional<std::string> address;   // collector host: IPv4, IPv6 or a DNS name
    std::optional<uint16_t> port;         // 0 = default of the transport
    std::optional<std::string> transport; // enum tail: UDP | QUICStream | QUICDatagram; only QUICStream runs here (D5-23)
    std::optional<bool> actuation_enabled;

    friend bool operator==(const SettingsSnapshot &a, const SettingsSnapshot &o)
    {
        return a.enabled == o.enabled && a.address == o.address && a.port == o.port && a.transport == o.transport && a.actuation_enabled == o.actuation_enabled;
    }
    friend bool operator!=(const SettingsSnapshot &a, const SettingsSnapshot &o)
    {
        return !(a == o);
    }
};

/**
 * Parse the body of a GetAll reply (a{sv}) into a snapshot. Properties the
 * snapshot does not know are skipped. Returns false with error when the
 * message cannot be read.
 */
bool parse_settings_reply(sd_bus_message *reply, SettingsSnapshot &out, std::string &error);

/**
 * Apply a PropertiesChanged signal (sa{sv}as) to a snapshot in place: the
 * changed properties overwrite the snapshot's values, everything else is
 * kept. A property listed as invalidated has no value in the signal, so
 * full_read_needed is set and the caller asks the object again. On a
 * message that cannot be read the snapshot is left untouched.
 */
bool apply_properties_changed(sd_bus_message *signal, SettingsSnapshot &inout, bool &full_read_needed, std::string &error);

/**
 * Send GetAll to the settings object without waiting: the reply, or the
 * error reply, reaches handler(userdata) from the bus's event loop. The
 * returned slot owns the pending call; dropping it cancels the call. Returns
 * a negative errno when the message cannot be sent. Nothing in the daemon
 * waits for a D-Bus reply on the loop thread.
 */
int request_settings(sd_bus *bus, const Config &config, sd_bus_slot **slot, sd_bus_message_handler_t handler, void *userdata);

/**
 * Derive the desired gateway state from the settings and the configuration
 * file (ingress, TLS and QUIC defaults). Never fails: an unusable
 * configuration yields run=false with a reason.
 */
Desired derive(const SettingsSnapshot &settings, const Config &config);
}
