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


const SettingsObjectRef &SettingsObjects::ref(SettingsObject which) const
{
    switch(which)
    {
    case SettingsObject::Telemetry:
        return telemetry;
    case SettingsObject::Actuation:
        return actuation;
    case SettingsObject::Ingress:
        break;
    }
    return ingress;
}


std::optional<SettingsObject> SettingsObjects::by_interface(const std::string &interface) const
{
    if(interface == telemetry.interface)
        return SettingsObject::Telemetry;
    if(interface == actuation.interface)
        return SettingsObject::Actuation;
    if(interface == ingress.interface)
        return SettingsObject::Ingress;
    return std::nullopt;
}


SettingsObjects settings_objects(const Config &config)
{
    using namespace contract::settings_object;
    SettingsObjects o;
    // The D-Bus root "/" is a valid settings_path; its children are "/telemetry", not "//telemetry" (an invalid path
    // that GetAll could never be sent to), so the root slash is not repeated.
    const std::string channel_root = config.settings_path == "/" ? std::string() : config.settings_path;
    o.telemetry = { channel_root + kTelemetryPathSuffix, config.settings_interface + kTelemetryInterfaceSuffix };
    o.actuation = { channel_root + kActuationPathSuffix, config.settings_interface + kActuationInterfaceSuffix };
    o.ingress = { channel_root + kIngressPathSuffix, config.settings_interface + kIngressInterfaceSuffix };
    return o;
}


// Where a property of the object `which` lands in the snapshot: the telemetry object gives the egress fields and
// the telemetry switch, the actuation object's Enabled is the actuation switch, the ingress object's Address and
// Port are the ingress. Anything else of any object is not read.
struct PropertyTarget
{
    std::optional<bool> *flag = nullptr;
    std::optional<std::string> *text = nullptr;
    std::optional<uint16_t> *number = nullptr;
    bool enum_value = false; // the text is an enum: keep the tail after the last dot
};

static PropertyTarget target_of(SettingsObject which, const char *key, SettingsSnapshot &s)
{
    using namespace contract::setting;
    PropertyTarget t;
    switch(which)
    {
    case SettingsObject::Telemetry:
        if(name_is(key, Enabled))
            t.flag = &s.enabled;
        else if(name_is(key, Address))
            t.text = &s.address;
        else if(name_is(key, Port))
            t.number = &s.port;
        else if(name_is(key, Transport))
        {
            t.text = &s.transport;
            t.enum_value = true;
        }
        break;
    case SettingsObject::Actuation:
        if(name_is(key, Enabled))
            t.flag = &s.actuation_enabled;
        break;
    case SettingsObject::Ingress:
        if(name_is(key, Address))
            t.text = &s.ingress_address;
        else if(name_is(key, Port))
            t.number = &s.ingress_port;
        break;
    }
    return t;
}


// Assign one property from the variant currently open in the message; a name or type the object does not have is skipped.
static int read_property(sd_bus_message *m, SettingsObject which, const char *key, const char *contents, SettingsSnapshot &out)
{
    const PropertyTarget t = target_of(which, key, out);
    int r = 0;
    if(std::strcmp(contents, "b") == 0 && t.flag)
    {
        int v = 0;
        r = sd_bus_message_read_basic(m, 'b', &v);
        if(r < 0)
            return r;
        *t.flag = v != 0;
        return 0;
    }
    if(std::strcmp(contents, "s") == 0 && t.text)
    {
        const char *v = nullptr;
        r = sd_bus_message_read_basic(m, 's', &v);
        if(r < 0)
            return r;
        const std::string value = v ? v : "";
        *t.text = t.enum_value ? enum_tail(value) : value;
        return 0;
    }
    if(std::strcmp(contents, "q") == 0 && t.number)
    {
        uint16_t v = 0;
        r = sd_bus_message_read_basic(m, 'q', &v);
        if(r < 0)
            return r;
        *t.number = v;
        return 0;
    }
    return sd_bus_message_skip(m, contents);
}


// Read the a{sv} dictionary at the message's current position into the snapshot.
static int read_dictionary(sd_bus_message *m, SettingsObject which, SettingsSnapshot &snapshot)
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
        r = read_property(m, which, key, contents, snapshot);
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


bool parse_object_reply(sd_bus_message *reply, SettingsObject which, SettingsSnapshot &inout, std::string &error)
{
    SettingsSnapshot snapshot = inout;
    if(const int r = read_dictionary(reply, which, snapshot); r < 0)
    {
        error = std::string("settings object: cannot parse GetAll reply: ") + std::strerror(-r);
        return false;
    }
    inout = snapshot;
    return true;
}


bool apply_properties_changed(sd_bus_message *signal, const SettingsObjects &objects, SettingsSnapshot &inout, bool &full_read_needed, bool &ignored, std::string &error)
{
    full_read_needed = false;
    ignored = false;
    const char *interface = nullptr;
    int r = sd_bus_message_read_basic(signal, 's', &interface);
    if(r < 0)
    {
        error = std::string("settings object: cannot parse PropertiesChanged: ") + std::strerror(-r);
        return false;
    }
    const auto which = objects.by_interface(interface ? interface : "");
    if(!which)
    {
        ignored = true; // another interface under the settings path (the root interface included): not one of the objects
        return true;
    }
    const char *path = sd_bus_message_get_path(signal);
    if(!path || objects.ref(*which).path != path)
    {
        ignored = true; // the interface of one of the objects on another path under the root: not that object
        return true;
    }
    SettingsSnapshot updated = inout;
    r = read_dictionary(signal, *which, updated);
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


int request_get_all(sd_bus *bus, const Config &config, const SettingsObjectRef &object, sd_bus_slot **slot, sd_bus_message_handler_t handler,
    void *userdata) // NOSONAR cpp:S5205, cpp:S5008: sd-bus C ABI passthrough
{
    return sd_bus_call_method_async(bus, slot, config.settings_busname.c_str(), object.path.c_str(), "org.freedesktop.DBus.Properties", "GetAll", handler, userdata, "s", object.interface.c_str());
}


bool object_absent_error(const sd_bus_error *error)
{
    if(!error || !error->name)
        return false;
    for(const char *name : { SD_BUS_ERROR_UNKNOWN_OBJECT, SD_BUS_ERROR_UNKNOWN_INTERFACE, SD_BUS_ERROR_UNKNOWN_METHOD, SD_BUS_ERROR_UNKNOWN_PROPERTY })
        if(std::strcmp(error->name, name) == 0)
            return true;
    return false;
}


Desired derive(const SettingsSnapshot &s, const Config &config)
{
    Desired d;
    // The ingress: the ingress object's Address and Port when it has them, gateway.conf otherwise (a Manager without the
    // object, an image built before the split, or the object at its defaults). The source is named for the journal.
    const std::string ingress_address = s.ingress_address.value_or("");
    const uint16_t ingress_port = s.ingress_port.value_or(0);
    // The object's Address is taken as the collector Address is, by the rules of the library's URI parser (the runner
    // builds the listen URIs from it); the IPv6 brackets collector_host adds are dropped, the runner adds its own.
    std::string ingress_host = config.udp_bind;
    const bool ingress_address_ok = ingress_address.empty() || collector_host(ingress_address, ingress_host);
    if(ingress_host.size() >= 2 && ingress_host.front() == '[' && ingress_host.back() == ']')
        ingress_host = ingress_host.substr(1, ingress_host.size() - 2);
    d.udp_bind = ingress_host;
    d.udp_port = ingress_port == 0 ? config.udp_port : ingress_port;
    // The source names what is in udp_bind and udp_port: a refused Address leaves the bind at gateway.conf's, so the
    // journal credits gateway.conf and names the Address it did not take, not the object that set it.
    const bool address_from_object = !ingress_address.empty() && ingress_address_ok;
    const bool port_from_object = ingress_port != 0;
    if(address_from_object && port_from_object)
        d.ingress_source = "settings ingress object";
    else if(!address_from_object && !port_from_object)
        d.ingress_source = "gateway.conf";
    else
        d.ingress_source = std::string(address_from_object ? "port" : "address") + " from gateway.conf, " + (address_from_object ? "address" : "port") + " from the settings ingress object";
    if(!ingress_address_ok)
        d.ingress_source += " (ingress object Address '" + ingress_address + "' is not a host name or IP address, not taken)";
    // TLS comes from the configuration file, whatever the settings say.
    d.udp_rcvbuf = config.udp_rcvbuf;
    d.quic_server_name = config.quic_server_name;
    d.client_cert_file = config.client_cert_file;
    d.client_key_file = config.client_key_file;
    // The two switches are independent. The instance runs when either is on; with telemetry off it carries actuation
    // only: no UDP ingress is added, so nothing is forwarded to the collector, while the stream and the TCP actuation
    // ingress stay up.
    const bool telemetry = s.enabled.value_or(false);
    const bool actuation_wanted = s.actuation_enabled.value_or(false);
    if(!telemetry && !actuation_wanted)
    {
        d.reason = "Enabled and ActuationEnabled are false";
        return d;
    }
    d.telemetry = telemetry;
    // An ingress Address the URI parser would refuse (a blank, brackets, a port, a path or query character) is a
    // configuration that cannot run, not a bind failure to retry: the participant reads Failed/InvalidConfiguration.
    if(!ingress_address_ok)
    {
        d.reason = "ingress address cannot be parsed (ingress object Address '" + ingress_address + "' is not a host name or IP address)";
        d.malformed = true;
        return d;
    }
    const std::string address = s.address.value_or("");
    if(address.empty())
    {
        d.reason = "no collector endpoint configured (Address is empty)";
        d.malformed = true;
        return d;
    }
    // The BMC sits on the customer network, so this gateway has one egress, the QUIC stream, TLS 1.3 to the CA the
    // operator installed; there is no UDP or QUIC datagram egress code path. The interface keeps its three Transport
    // values for other platforms (the HMC uses UDP on the internal link); here any value but QUICStream (UDP,
    // QUICDatagram, or absent, which the interface defaults to UDP) stops the gateway with a named reason.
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
