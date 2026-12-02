// SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES. All rights reserved.
// SPDX-License-Identifier: Apache-2.0
#pragma once

// The one shared type between the layers: what the inputs layer decides the
// gateway should do, and what the runner layer executes. It names no D-Bus,
// no file and no platform; every field is a value the C API needs.

#include <cstdint>
#include <string>

namespace nst::openbmc
{
/** Lifecycle state of the gateway instance: the State enum of the contract. */
enum class State
{
    Stopped,
    Starting,
    Ready,
    Degraded
};

/** Everything the runner needs to create one gateway instance. A pure value. */
struct Desired
{
    // Decision
    bool run = false;   // false: no instance; reason says why
    bool fault = false; // with run false: a failure (State Degraded, retried), not the settings' choice (Stopped)
    std::string reason; // why run is false (for LastError and the log); empty when run
    // run is false because the stored configuration cannot be started as it is (no endpoint while a switch is on, or
    // an Address that is not a host name or IP address), not because both switches are off. The participant reads
    // Failed; only a settings change leaves that state.
    bool malformed = false;
    // malformed because the stored Transport is not the QUIC stream this gateway sends on (the participant's Reason
    // is TransportNotAllowed; any other malformed configuration reads InvalidConfiguration).
    bool transport_not_allowed = false;

    // Egress
    std::string egress_uri;       // quic://host:port, port always present; the QUIC stream is the only egress (D5-23)
    std::string quic_server_name; // SNI override, empty = host of the URI
    std::string client_cert_file; // optional mutual TLS
    std::string client_key_file;
    std::string client_identity;  // content hash of the two files: new content recreates the instance, empty = none read

    // Ingress the instance binds: the settings ingress object's Address and
    // Port when set, gateway.conf udp_bind and udp_port otherwise. The NST
    // specification (5.1, 9.5, 19) knows one endpoint and no actuation
    // address, so the TCP actuation ingress is not a second address and
    // port: it is the telemetry ingress address and port number over TCP,
    // opened when actuation is true.
    std::string udp_bind = "0.0.0.0";
    uint16_t udp_port = 10001;
    std::string ingress_source; // where udp_bind and udp_port came from, for the journal only (not an equality input)
    bool telemetry = true;      // add the UDP telemetry ingress; false = actuation-only instance (Enabled=false, ActuationEnabled=true)
    bool actuation = false;     // open the TCP actuation ingress on udp_bind:udp_port
    uint32_t udp_rcvbuf = 0;    // SO_RCVBUF request, 0 = system default

    /** Bind address of the TCP actuation ingress: the telemetry ingress address. Empty when actuation is off. */
    std::string tcp_bind() const
    {
        return actuation ? udp_bind : std::string();
    }
    /** Port number of the TCP actuation ingress: the telemetry ingress port. 0 when actuation is off. */
    uint16_t tcp_port() const
    {
        return actuation ? udp_port : 0;
    }

    /** Equality ignores the reason text: two Desired that would run the same instance are equal. */
    friend bool operator==(const Desired &a, const Desired &o)
    {
        return a.run == o.run && a.fault == o.fault && a.egress_uri == o.egress_uri && a.quic_server_name == o.quic_server_name && a.client_cert_file == o.client_cert_file
            && a.client_key_file == o.client_key_file && a.client_identity == o.client_identity && a.udp_bind == o.udp_bind && a.udp_port == o.udp_port && a.actuation == o.actuation
            && a.telemetry == o.telemetry && a.udp_rcvbuf == o.udp_rcvbuf;
    }
    friend bool operator!=(const Desired &a, const Desired &o)
    {
        return !(a == o);
    }
};
}
