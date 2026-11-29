// SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES. All rights reserved.
// SPDX-License-Identifier: Apache-2.0
#include "inputs/settings_source.hpp"
#include <arpa/inet.h>
#include <cstring>
#include <netinet/in.h>
#include <systemd/sd-bus.h>
#include "contract.hpp"
#include "outputs/log.hpp"

namespace nst::openbmc
{
static bool name_is(const char *key, const char *name)
{
    return std::strcmp(key, name) == 0;
}


static std::string enum_tail(const std::string &value)
{
    const auto dot = value.rfind('.');
    return dot == std::string::npos ? value : value.substr(dot + 1);
}


// Assign one property from the variant currently open in the message; a name or type the interface does not have is skipped.
static int read_property(sd_bus_message *m, const char *key, const char *contents, SettingsSnapshot &out)
{
    using namespace contract::setting;
    int r = 0;
    if(std::strcmp(contents, "b") == 0 && (name_is(key, Enabled) || name_is(key, ActuationEnabled)))
    {
        int v = 0;
        r = sd_bus_message_read_basic(m, 'b', &v);
        if(r < 0)
            return r;
        (name_is(key, Enabled) ? out.enabled : out.actuation_enabled) = v != 0;
        return 0;
    }
    if(std::strcmp(contents, "s") == 0 && (name_is(key, Address) || name_is(key, Transport)))
    {
        const char *v = nullptr;
        r = sd_bus_message_read_basic(m, 's', &v);
        if(r < 0)
            return r;
        const std::string value = v ? v : "";
        if(name_is(key, Address))
            out.address = value;
        else
            out.transport = enum_tail(value);
        return 0;
    }
    if(std::strcmp(contents, "q") == 0 && name_is(key, Port))
    {
        uint16_t v = 0;
        r = sd_bus_message_read_basic(m, 'q', &v);
        if(r < 0)
            return r;
        out.port = v;
        return 0;
    }
    return sd_bus_message_skip(m, contents);
}


// Read the a{sv} dictionary at the message's current position into the snapshot.
static int read_dictionary(sd_bus_message *m, SettingsSnapshot &snapshot)
{
    int r = sd_bus_message_enter_container(m, 'a', "{sv}");
    if(r < 0)
        return r;
    while((r = sd_bus_message_enter_container(m, 'e', "sv")) > 0)
    {
        const char *key = nullptr;
        r = sd_bus_message_read_basic(m, 's', &key);
        if(r < 0)
            return r;
        const char *contents = nullptr;
        r = sd_bus_message_peek_type(m, nullptr, &contents);
        if(r < 0)
            return r;
        r = sd_bus_message_enter_container(m, 'v', contents);
        if(r < 0)
            return r;
        r = read_property(m, key, contents, snapshot);
        if(r < 0)
            return r;
        r = sd_bus_message_exit_container(m); // v
        if(r < 0)
            return r;
        r = sd_bus_message_exit_container(m); // e
        if(r < 0)
            return r;
    }
    if(r < 0)
        return r;
    return sd_bus_message_exit_container(m); // a{sv}
}


bool parse_settings_reply(sd_bus_message *reply, SettingsSnapshot &out, std::string &error)
{
    SettingsSnapshot snapshot;
    if(const int r = read_dictionary(reply, snapshot); r < 0)
    {
        error = std::string("settings object: cannot parse GetAll reply: ") + std::strerror(-r);
        return false;
    }
    out = snapshot;
    return true;
}


bool apply_properties_changed(sd_bus_message *signal, SettingsSnapshot &inout, bool &full_read_needed, std::string &error)
{
    full_read_needed = false;
    const char *interface = nullptr;
    int r = sd_bus_message_read_basic(signal, 's', &interface);
    SettingsSnapshot updated = inout;
    if(r >= 0)
        r = read_dictionary(signal, updated);
    if(r >= 0)
        r = sd_bus_message_enter_container(signal, 'a', "s");
    if(r >= 0)
    {
        const char *name = nullptr;
        while((r = sd_bus_message_read_basic(signal, 's', &name)) > 0)
            full_read_needed = true;
        if(r >= 0)
            r = sd_bus_message_exit_container(signal);
    }
    if(r < 0)
    {
        error = std::string("settings object: cannot parse PropertiesChanged: ") + std::strerror(-r);
        return false;
    }
    inout = updated;
    return true;
}


// libnst's URI parser rejects control characters, blanks and URI delimiters in host names and IPv6 zones.
static bool invalid_host_character(unsigned char ch)
{
    return ch <= 0x20 || ch == 0x7f || std::strchr("[]/?#@", ch) != nullptr;
}


// The collector host as the library's URI parser (libnst src/common/uri.cpp) will take it: an IPv6 literal, bracketed
// or not, must be one (it is bracketed in the URI), with an optional zone after '%' (fe80::1%eth0; the library keeps
// the zone in the host and getaddrinfo resolves the scope); anything else is a name or an IPv4 address with no
// control character, blank, bracket, URI delimiter or percent sign in it. An invalid address is a configuration
// that cannot run (Desired::malformed), not a start failure to retry. Returns false and leaves host untouched when refused.
static bool collector_host(const std::string &address, std::string &host)
{
    std::string bare = address;
    const bool bracketed = bare.size() >= 2 && bare.front() == '[' && bare.back() == ']';
    if(bracketed)
        bare = bare.substr(1, bare.size() - 2);
    if(bare.empty())
        return false;
    if(bracketed || bare.find(':') != std::string::npos)
    {
        // only the address part goes through inet_pton; the zone stays in the URI as the library takes it
        const auto percent = bare.find('%');
        const std::string literal = bare.substr(0, percent);
        const std::string zone = percent == std::string::npos ? std::string() : bare.substr(percent + 1);
        in6_addr parsed{};
        if(inet_pton(AF_INET6, literal.c_str(), &parsed) != 1)
            return false;
        if(percent != std::string::npos && zone.empty())
            return false; // a trailing '%' names no zone
        for(const unsigned char ch : zone)
            if(invalid_host_character(ch))
                return false;
        host = "[" + bare + "]";
        return true;
    }
    for(const unsigned char ch : bare)
        if(invalid_host_character(ch) || ch == '%')
            return false;
    host = bare;
    return true;
}


int request_settings(sd_bus *bus, const Config &config, sd_bus_slot **slot, sd_bus_message_handler_t handler, void *userdata) // NOSONAR cpp:S5205, cpp:S5008: sd-bus C ABI passthrough
{
    return sd_bus_call_method_async(bus, slot, config.settings_busname.c_str(), config.settings_path.c_str(), "org.freedesktop.DBus.Properties", "GetAll", handler, userdata, "s",
        config.settings_interface.c_str());
}


Desired derive(const SettingsSnapshot &s, const Config &config)
{
    Desired d;
    // Ingress and TLS come from the configuration file, whatever the settings say.
    d.udp_bind = config.udp_bind;
    d.udp_port = config.udp_port;
    d.udp_rcvbuf = config.udp_rcvbuf;
    d.quic_server_name = config.quic_server_name;
    d.client_cert_file = config.client_cert_file;
    d.client_key_file = config.client_key_file;
    // Chapter 6 decision (10 Nov 2026, confirmed by the NST team 11 Nov, owner 16 Nov): the two switches are independent.
    // The instance runs when either is on; with telemetry off it carries actuation only: no UDP ingress is added, so
    // nothing is forwarded to the collector, while the stream and the TCP actuation ingress stay up.
    const bool telemetry = s.enabled.value_or(false);
    const bool actuation_wanted = s.actuation_enabled.value_or(false);
    if(!telemetry && !actuation_wanted)
    {
        d.reason = "Enabled and ActuationEnabled are false";
        return d;
    }
    d.telemetry = telemetry;
    const std::string address = s.address.value_or("");
    if(address.empty())
    {
        d.reason = "no collector endpoint configured (Address is empty)";
        d.malformed = true;
        return d;
    }
    // Decision D5-23 (17 Nov 2026): the BMC sits on the customer network, so this gateway has one egress, the QUIC
    // stream, TLS 1.3 to the CA the operator installed; there is no UDP or QUIC datagram egress code path. The interface
    // keeps its three Transport values for other platforms (the HMC uses UDP on the internal link); here any value but
    // QUICStream (UDP, QUICDatagram, or absent, which the interface defaults to UDP) stops the gateway with a named reason.
    const std::string transport = s.transport.value_or("UDP");
    if(transport != "QUICStream")
    {
        d.reason = "egress transport " + transport + " is not supported on this gateway; QUICStream only";
        d.malformed = true;
        d.transport_not_allowed = true;
        return d;
    }
    // An IPv6 literal is bracketed in the URI; a name or an IPv4 address goes as it is. An Address the library's URI
    // parser would refuse is malformed here, so the participant reads Failed/InvalidConfiguration instead of a start
    // failure retried for good. Port 0 selects the default.
    std::string host;
    if(!collector_host(address, host))
    {
        d.reason = "collector endpoint cannot be parsed (Address '" + address + "' is not a host name or IP address)";
        d.malformed = true;
        return d;
    }
    const uint16_t port = s.port.value_or(0) != 0 ? *s.port : 9095;
    d.egress_uri = "quic://" + host + ":" + std::to_string(port);
    d.actuation = actuation_wanted;
    d.run = true;
    return d;
}
}
