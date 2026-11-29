// SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES. All rights reserved.
// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <cstdint>
#include <string>
#include <vector>
#include "contract.hpp"

namespace nst::openbmc
{
/**
 * Daemon configuration that is NOT a Nst setting: where the settings object
 * lives, where the daemon listens, where it publishes. Read once at start
 * from a key=value file. Every key has a default; an absent file is valid.
 */
struct Config
{
    // D-Bus bus to use for everything: "system" (default) or "session" (tests).
    std::string bus = "system";

    // The settings object the daemon reads (xyz.openbmc_project.Telemetry.Nst).
    std::string settings_busname = contract::kSettingsDefaultBusname;
    std::string settings_path = contract::kSettingsDefaultPath;
    std::string settings_interface = contract::kSettingsInterface;

    // Trust roots: the certificate manager's authority (Truststore) objects.
    std::string truststore_busname = contract::kTruststoreDefaultBusname;
    std::string truststore_path = contract::kTruststoreDefaultPath;
    std::string bundle_dir = "/run/nst";

    // Where the daemon publishes: the bus name it owns and the object that carries the participant interface
    // (the interface name is fixed by phosphor-dbus-interfaces, not a key). The bus name is a placeholder until the
    // NST team picks a vendor-neutral one (see README, "Open asks").
    std::string dbus_busname = contract::kDbusNamespace;
    std::string dbus_path = contract::kDbusDefaultPath;

    // Ingress the daemon tells the gateway to bind. The TCP actuation ingress
    // has no keys of its own: it binds udp_bind and the port number udp_port.
    std::string udp_bind = "0.0.0.0";
    uint16_t udp_port = 10001;
    uint32_t udp_rcvbuf = 0; // 0 = system default

    // Egress details not carried by the settings object.
    std::string quic_server_name; // SNI override, empty = from the endpoint host
    std::string client_cert_file; // optional mutual TLS
    std::string client_key_file;

    std::string log_level = "info";

    // Keys of earlier contracts found in the file (contract::kRetiredConfigKeys), accepted and ignored; the parser logs
    // one warning per key and lists them here so the caller and the tests can see what was skipped.
    std::vector<std::string> retired_keys_seen;
};

/**
 * Parse key=value text. '#' starts a comment. An unknown key, a key given
 * twice, an empty value for a key that needs one, or a value of the wrong
 * type is an error that names the line and the key. A key of an earlier
 * contract (kRetiredConfigKeys, today dbus_interface) is accepted and
 * ignored with one warning, so an installed file keeps loading across an
 * upgrade.
 */
bool parse_config_text(const std::string &text, Config &config, std::string &error);

/**
 * Read and parse a file. Only a missing directory entry leaves the defaults
 * and returns true. Everything else that is not a readable regular file of at
 * most 1 MiB (a dangling symlink, a directory, a FIFO or device, a file the
 * daemon may not read, a failed read) is an error: the daemon exits rather
 * than running with defaults in place of the configuration it was given.
 */
bool load_config_file(const std::string &path, Config &config, std::string &error);
}
