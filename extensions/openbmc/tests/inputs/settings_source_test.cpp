// SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES. All rights reserved.
// SPDX-License-Identifier: Apache-2.0
// Inputs layer: derive() as a pure function over the settings snapshot (the
// telemetry, actuation and ingress objects); the object names derived from
// gateway.conf; the GetAll and PropertiesChanged
// parsers on messages built on a session bus; and request_get_all against a
// missing object, which must return before the bus answers (all bus cases
// skipped without a session bus).
#include <catch2/catch_test_macros.hpp>
#include <chrono>
#include <functional>
#include <string>
#include <systemd/sd-bus.h>
#include "inputs/settings_source.hpp"

using namespace nst::openbmc;

TEST_CASE("derive: disabled, no address, Transport UDP not supported", "[inputs][settings]")
{
    Config c;
    SettingsSnapshot s;
    Desired d = derive(s, c);
    CHECK_FALSE(d.run);
    CHECK(d.reason == "Enabled and ActuationEnabled are false");

    s.enabled = true;
    d = derive(s, c);
    CHECK_FALSE(d.run);
    CHECK(d.reason.find("Address") != std::string::npos);

    s.address = "collector20.example"; // Transport absent reads as UDP: this gateway has no UDP egress
    d = derive(s, c);
    CHECK_FALSE(d.run);
    CHECK(d.reason == "egress transport UDP is not supported on this gateway; QUICStream only");
    CHECK(d.egress_uri.empty());

    s.actuation_enabled = true; // the same answer with actuation: the switch does not matter (closes review thread 14)
    d = derive(s, c);
    CHECK_FALSE(d.run);
    CHECK(d.reason == "egress transport UDP is not supported on this gateway; QUICStream only");
    s.enabled = false; // actuation-only over UDP: the same
    d = derive(s, c);
    CHECK_FALSE(d.run);
    CHECK(d.reason.find("QUICStream only") != std::string::npos);
}


TEST_CASE("derive: the Transport enum: QUICStream runs, anything else is not supported", "[inputs][settings]")
{
    Config c;
    SettingsSnapshot s;
    s.enabled = true;
    s.address = "collector20.example";
    s.port = 9095;
    s.transport = "QUICStream";
    s.actuation_enabled = true;
    Desired d = derive(s, c);
    CHECK((d.run && d.egress_uri == "quic://collector20.example:9095" && d.actuation));

    s.actuation_enabled = false;
    d = derive(s, c);
    CHECK((d.run && d.egress_uri == "quic://collector20.example:9095" && !d.actuation));

    s.transport = "QUICDatagram"; // the interface's value for other platforms; this gateway has no datagram egress
    d = derive(s, c);
    CHECK_FALSE(d.run);
    CHECK(d.reason == "egress transport QUICDatagram is not supported on this gateway; QUICStream only");

    s.transport = "TCP"; // not a value of the enum: the same answer, nothing is started
    d = derive(s, c);
    CHECK_FALSE(d.run);
    CHECK(d.reason == "egress transport TCP is not supported on this gateway; QUICStream only");
}


TEST_CASE("derive: Address and Port make the collector URI", "[inputs][settings]")
{
    Config c;
    SettingsSnapshot t;
    t.enabled = true;
    t.address = "collector30.example";
    t.port = 4433;
    t.transport = "QUICStream";
    Desired d = derive(t, c);
    CHECK((d.run && d.egress_uri == "quic://collector30.example:4433"));
    t.port = 0; // 0 = the default port
    d = derive(t, c);
    CHECK(d.egress_uri == "quic://collector30.example:9095");
    t.address = "fd00::2"; // an IPv6 literal is bracketed
    d = derive(t, c);
    CHECK(d.egress_uri == "quic://[fd00::2]:9095");
    t.address = "[fd00::2]"; // already bracketed: taken as it is
    d = derive(t, c);
    CHECK(d.egress_uri == "quic://[fd00::2]:9095");
    t.address = "10.0.0.7";
    t.port = 5000;
    d = derive(t, c);
    CHECK(d.egress_uri == "quic://10.0.0.7:5000");
}



TEST_CASE("derive: an invalid collector Address is malformed, not a start to retry", "[inputs][settings]")
{
    Config c;
    SettingsSnapshot t;
    t.enabled = true;
    t.transport = "QUICStream";
    for(const char *bad : { "bad host", "[", "]", "[]", "[collector]", "[10.0.0.7]", "collector%2fexample", "host/path", "host?x=1", "user@host", "fd00::zz", "[fd00::2", "fd00::2]", "\t",
            "fe80::1%eth 0", "fe80::1%", "[fe80::1%]", "fe80::zz%eth0", "fe80::1%eth/0", "[fe80::1%a?b]", "fe80::1%a#b", "fe80::1%a@b" })
    {
        t.address = bad;
        const Desired d = derive(t, c);
        INFO("Address '" << bad << "'");
        CHECK_FALSE(d.run);
        CHECK(d.malformed);
        CHECK_FALSE(d.transport_not_allowed);
        CHECK(d.egress_uri.empty());
        CHECK(d.reason.find("cannot be parsed") != std::string::npos);
    }
    // the switch that is on does not matter, and an unsupported transport is reported first
    t.enabled = false;
    t.actuation_enabled = true;
    t.address = "bad host";
    Desired d = derive(t, c);
    CHECK((!d.run && d.malformed && !d.transport_not_allowed));
    t.transport = "UDP";
    d = derive(t, c);
    CHECK((!d.run && d.malformed && d.transport_not_allowed));
    // what the parser takes stays accepted: names, IPv4, IPv6 with or without brackets, a hyphen and an underscore
    t.transport = "QUICStream";
    for(const char *good : { "collector.example", "10.0.0.7", "fd00::2", "[fd00::2]", "::1", "my-collector_1" })
    {
        t.address = good;
        d = derive(t, c);
        INFO("Address '" << good << "'");
        CHECK(d.run);
        CHECK_FALSE(d.malformed);
    }
    // a scoped (link-local) IPv6 literal is accepted, bracketed or not, and the zone stays in the URI for the library
    // and getaddrinfo (libnst src/common/uri.cpp keeps everything inside the brackets as the host)
    t.port = 4433;
    for(const char *scoped : { "fe80::1%eth0", "[fe80::1%eth0]" })
    {
        t.address = scoped;
        d = derive(t, c);
        INFO("Address '" << scoped << "'");
        CHECK(d.run);
        CHECK_FALSE(d.malformed);
        CHECK(d.egress_uri == "quic://[fe80::1%eth0]:4433");
    }
    t.address = "fe80::1%3"; // a numeric zone index
    d = derive(t, c);
    CHECK((d.run && d.egress_uri == "quic://[fe80::1%3]:4433"));
}


TEST_CASE("derive: ingress and TLS come from the configuration file when the settings have no ingress object", "[inputs][settings]")
{
    Config c;
    std::string err;
    REQUIRE(parse_config_text("udp_bind=127.0.0.1\nudp_port=20001\nudp_rcvbuf=1024\nquic_server_name=col.example\nclient_cert_file=/c.pem\nclient_key_file=/k.pem\n", c, err));
    SettingsSnapshot s;
    s.enabled = true;
    s.address = "collector20.example";
    s.transport = "QUICStream";
    const Desired d = derive(s, c);
    CHECK(d.udp_bind == "127.0.0.1");
    CHECK(d.udp_port == 20001);
    CHECK(d.ingress_source == "gateway.conf");
    CHECK_FALSE(d.actuation); // ActuationEnabled absent: no TCP ingress
    CHECK(d.tcp_bind().empty());
    CHECK(d.tcp_port() == 0);
    // ActuationEnabled true: the TCP ingress is the telemetry ingress address and
    // port number (D5-21); nothing in the configuration file names it.
    s.actuation_enabled = true;
    const Desired with_actuation = derive(s, c);
    CHECK(with_actuation.actuation);
    CHECK(with_actuation.tcp_bind() == "127.0.0.1");
    CHECK(with_actuation.tcp_port() == 20001);
    CHECK(d.udp_rcvbuf == 1024);
    CHECK(d.quic_server_name == "col.example");
    CHECK(d.client_cert_file == "/c.pem");
    CHECK(d.client_key_file == "/k.pem");
    // a Stopped decision still carries the ingress so the facade can show it
    SettingsSnapshot off;
    const Desired stopped = derive(off, c);
    CHECK_FALSE(stopped.run);
    CHECK(stopped.udp_port == 20001);
}


TEST_CASE("derive: the ingress object wins over gateway.conf when it has a value", "[inputs][settings]")
{
    Config c;
    std::string err;
    REQUIRE(parse_config_text("udp_bind=127.0.0.1\nudp_port=20001\n", c, err));
    SettingsSnapshot s;
    s.enabled = true;
    s.actuation_enabled = true;
    s.address = "collector20.example";
    s.transport = "QUICStream";
    // both set: the object's address and port, for the UDP and the TCP ingress alike
    s.ingress_address = "172.31.13.241";
    s.ingress_port = 9091;
    Desired d = derive(s, c);
    CHECK(d.run);
    CHECK(d.udp_bind == "172.31.13.241");
    CHECK(d.udp_port == 9091);
    CHECK(d.tcp_bind() == "172.31.13.241");
    CHECK(d.tcp_port() == 9091);
    CHECK(d.ingress_source == "settings ingress object");
    // the object at its defaults (empty Address, Port 0): gateway.conf, as without the object
    s.ingress_address = "";
    s.ingress_port = 0;
    d = derive(s, c);
    CHECK(d.udp_bind == "127.0.0.1");
    CHECK(d.udp_port == 20001);
    CHECK(d.ingress_source == "gateway.conf");
    // one of the two set: that one from the object, the other from gateway.conf, and the source says so
    s.ingress_port = 9091;
    d = derive(s, c);
    CHECK(d.udp_bind == "127.0.0.1");
    CHECK(d.udp_port == 9091);
    CHECK(d.ingress_source == "address from gateway.conf, port from the settings ingress object");
    s.ingress_address = "::";
    s.ingress_port = 0;
    d = derive(s, c);
    CHECK(d.udp_bind == "::");
    CHECK(d.udp_port == 20001);
    CHECK(d.ingress_source == "port from gateway.conf, address from the settings ingress object");
    // an Address the URI parser refuses is not taken: the bind stays gateway.conf's and the source says so, naming the
    // refused Address, instead of crediting the object for a bind the operator never set
    s.ingress_address = "10.0.0.9/24";
    s.ingress_port = 9091;
    d = derive(s, c);
    CHECK(d.malformed);
    CHECK(d.udp_bind == "127.0.0.1");
    CHECK(d.udp_port == 9091);
    CHECK(d.ingress_source == "address from gateway.conf, port from the settings ingress object (ingress object Address '10.0.0.9/24' is not a host name or IP address, not taken)");
    s.ingress_port = 0;
    d = derive(s, c);
    CHECK(d.udp_bind == "127.0.0.1");
    CHECK(d.udp_port == 20001);
    CHECK(d.ingress_source == "gateway.conf (ingress object Address '10.0.0.9/24' is not a host name or IP address, not taken)");
    s.ingress_address = "";
    // the ingress is carried even when nothing runs, so the facade and the journal can show it
    SettingsSnapshot off;
    off.ingress_address = "10.0.0.9";
    off.ingress_port = 7;
    const Desired stopped = derive(off, c);
    CHECK_FALSE(stopped.run);
    CHECK(stopped.udp_bind == "10.0.0.9");
    CHECK(stopped.udp_port == 7);
    // the source is journal text, not an equality input
    Desired x = d;
    x.ingress_source = "elsewhere";
    CHECK(x == d);
}


TEST_CASE("Desired equality ignores the reason text", "[inputs][settings]")
{
    Desired a;
    Desired b;
    a.reason = "x";
    CHECK(a == b);
    b.udp_port = 1;
    CHECK(a != b);
}


TEST_CASE("settings_objects: the channel objects derive from gateway.conf's root path and interface", "[inputs][settings]")
{
    Config c; // the contract defaults
    SettingsObjects o = settings_objects(c);
    CHECK(o.telemetry.path == "/xyz/openbmc_project/telemetry/nst/telemetry");
    CHECK(o.telemetry.interface == "xyz.openbmc_project.Telemetry.Nst.Telemetry");
    CHECK(o.actuation.path == "/xyz/openbmc_project/telemetry/nst/actuation");
    CHECK(o.actuation.interface == "xyz.openbmc_project.Telemetry.Nst.Actuation");
    CHECK(o.ingress.path == "/xyz/openbmc_project/telemetry/nst/ingress");
    CHECK(o.ingress.interface == "xyz.openbmc_project.Telemetry.Nst.Ingress");
    // the production root gives the phosphor-dbus-interfaces names
    std::string err;
    REQUIRE(parse_config_text("settings_interface=com.nvidia.Telemetry.Nst\n", c, err));
    o = settings_objects(c);
    CHECK(o.telemetry.interface == "com.nvidia.Telemetry.Nst.Telemetry");
    CHECK(o.actuation.interface == "com.nvidia.Telemetry.Nst.Actuation");
    CHECK(o.ingress.interface == "com.nvidia.Telemetry.Nst.Ingress");
    CHECK(o.ref(SettingsObject::Telemetry).path == o.telemetry.path);
    CHECK(o.ref(SettingsObject::Actuation).path == o.actuation.path);
    CHECK(o.ref(SettingsObject::Ingress).path == o.ingress.path);
    CHECK(o.by_interface("com.nvidia.Telemetry.Nst.Telemetry") == SettingsObject::Telemetry);
    CHECK(o.by_interface("com.nvidia.Telemetry.Nst.Actuation") == SettingsObject::Actuation);
    CHECK(o.by_interface("com.nvidia.Telemetry.Nst.Ingress") == SettingsObject::Ingress);
    // the root interface itself names no object the daemon reads (the single object of images built before the
    // split is gone from phosphor-dbus-interfaces)
    CHECK_FALSE(o.by_interface("com.nvidia.Telemetry.Nst").has_value());
    // the D-Bus root as the settings path: the channel objects are "/telemetry" and so on, never "//telemetry" (an
    // invalid path GetAll could not be sent to)
    REQUIRE(parse_config_text("settings_path=/\n", c, err));
    o = settings_objects(c);
    CHECK(o.telemetry.path == "/telemetry");
    CHECK(o.actuation.path == "/actuation");
    CHECK(o.ingress.path == "/ingress");
    CHECK(sd_bus_object_path_is_valid(o.telemetry.path.c_str()) > 0);
    CHECK_FALSE(o.by_interface("com.nvidia.Telemetry.Nst.Participant").has_value());
    CHECK_FALSE(o.by_interface("").has_value());
}


TEST_CASE("object_absent_error: the four errors of a missing object or interface, nothing else", "[inputs][settings]")
{
    sd_bus_error e = SD_BUS_ERROR_NULL;
    CHECK_FALSE(object_absent_error(nullptr));
    CHECK_FALSE(object_absent_error(&e)); // no name
    for(const char *name : { SD_BUS_ERROR_UNKNOWN_OBJECT, SD_BUS_ERROR_UNKNOWN_INTERFACE, SD_BUS_ERROR_UNKNOWN_METHOD, SD_BUS_ERROR_UNKNOWN_PROPERTY })
    {
        sd_bus_error_free(&e);
        sd_bus_error_set(&e, name, "x");
        INFO(name);
        CHECK(object_absent_error(&e));
    }
    for(const char *name : { SD_BUS_ERROR_SERVICE_UNKNOWN, SD_BUS_ERROR_NO_REPLY, SD_BUS_ERROR_FAILED, SD_BUS_ERROR_ACCESS_DENIED })
    {
        sd_bus_error_free(&e);
        sd_bus_error_set(&e, name, "x");
        INFO(name);
        CHECK_FALSE(object_absent_error(&e));
    }
    sd_bus_error_free(&e);
}


namespace
{
struct Bus
{
    sd_bus *bus = nullptr;
    Bus()
    {
        if(sd_bus_open_user(&bus) < 0)
            bus = nullptr;
    }
    Bus(const Bus &) = delete;
    Bus &operator=(const Bus &) = delete;
    ~Bus()
    {
        if(bus)
            sd_bus_flush_close_unref(bus);
    }
};

/** A sealed message with the given body, rewound for reading; a PropertiesChanged signal takes the sender's path. */
template<typename Fill>
static sd_bus_message *sealed(sd_bus *bus, const char *signature, const Fill &fill, const char *path = "/test/settings")
{
    sd_bus_message *m = nullptr;
    REQUIRE(sd_bus_message_new_signal(bus, &m, path, "test.Settings", "PropertiesChanged") >= 0);
    (void)signature;
    fill(m);
    REQUIRE(sd_bus_message_seal(m, 1, 0) >= 0);
    REQUIRE(sd_bus_message_rewind(m, 1) >= 0);
    return m;
}
}

TEST_CASE("parse_object_reply reads every property shape of the telemetry object and skips unknown ones", "[inputs][settings][bus]")
{
    Bus b;
    if(!b.bus)
        SKIP("no session bus");
    sd_bus_message *m = sealed(b.bus, "a{sv}",
        [](sd_bus_message *x)
        {
            // the properties the daemon reads, plus names and types the object does not have, which are skipped: a
            // property of an earlier shape (TelemetryEndpoint, ActuationEnabled), one with the right name and a wrong
            // type (Port as "u"), an unknown one
            REQUIRE(sd_bus_message_append(x, "a{sv}", 9, "Enabled", "b", 1, "Address", "s", "collector20.example", "Port", "q", 9095, "Transport", "s",
                        "xyz.openbmc_project.Telemetry.Nst.Telemetry.Transport.QUICStream", "TelemetryEndpoint", "s", "udp://ignored.example:1", "TelemetryPayloadTypes", "a(uu)", 1, 42623, 1,
                        "ActuationEnabled", "b", 1, "Unknown", "i", 7, "Port", "u", 7)
                    >= 0);
        });
    SettingsSnapshot out;
    std::string err;
    REQUIRE(parse_object_reply(m, SettingsObject::Telemetry, out, err));
    CHECK(out.enabled == true);
    CHECK(out.address == "collector20.example");
    CHECK(out.port == 9095);                        // the "q" value; the wrongly typed repeat was skipped
    CHECK(out.transport == "QUICStream");
    CHECK_FALSE(out.actuation_enabled.has_value()); // the actuation switch is the actuation object's Enabled, nothing else
    CHECK_FALSE(out.ingress_address.has_value());
    sd_bus_message_unref(m);
}


TEST_CASE("parse_object_reply merges each channel object into the snapshot by its own meaning", "[inputs][settings][bus]")
{
    Bus b;
    if(!b.bus)
        SKIP("no session bus");
    SettingsSnapshot snap;
    std::string err;
    // telemetry: the egress and its switch; AllowedTransports (as) is skipped
    sd_bus_message *m = sealed(b.bus, "a{sv}",
        [](sd_bus_message *x)
        {
            REQUIRE(sd_bus_message_append(x, "a{sv}", 5, "Enabled", "b", 1, "Address", "s", "collector20.example", "Port", "q", 9095, "Transport", "s",
                        "com.nvidia.Telemetry.Nst.Telemetry.Transport.QUICStream", "AllowedTransports", "as", 1, "com.nvidia.Telemetry.Nst.Telemetry.Transport.QUICStream")
                    >= 0);
        });
    REQUIRE(parse_object_reply(m, SettingsObject::Telemetry, snap, err));
    sd_bus_message_unref(m);
    CHECK(snap.enabled == true);
    CHECK(snap.address == "collector20.example");
    CHECK(snap.port == 9095);
    CHECK(snap.transport == "QUICStream");
    CHECK_FALSE(snap.actuation_enabled.has_value());
    // actuation: only Enabled is taken; its Address and Port never touch the egress or the ingress
    m = sealed(b.bus, "a{sv}",
        [](sd_bus_message *x) {
            REQUIRE(
                sd_bus_message_append(x, "a{sv}", 4, "Enabled", "b", 1, "Address", "s", "172.31.13.241", "Port", "q", 9091, "Transport", "s", "com.nvidia.Telemetry.Nst.Actuation.Transport.TCP") >= 0);
        });
    REQUIRE(parse_object_reply(m, SettingsObject::Actuation, snap, err));
    sd_bus_message_unref(m);
    CHECK(snap.actuation_enabled == true);
    CHECK(snap.address == "collector20.example");
    CHECK(snap.port == 9095);
    CHECK(snap.transport == "QUICStream");
    CHECK_FALSE(snap.ingress_address.has_value());
    // ingress: Address and Port are the bind; the protocols are skipped
    m = sealed(b.bus, "a{sv}",
        [](sd_bus_message *x)
        {
            REQUIRE(sd_bus_message_append(x, "a{sv}", 4, "Address", "s", "172.31.13.241", "Port", "q", 9091, "TelemetryProtocol", "s", "com.nvidia.Telemetry.Nst.Ingress.Protocol.UDP",
                        "ActuationProtocol", "s", "com.nvidia.Telemetry.Nst.Ingress.Protocol.TCP")
                    >= 0);
        });
    REQUIRE(parse_object_reply(m, SettingsObject::Ingress, snap, err));
    sd_bus_message_unref(m);
    CHECK(snap.ingress_address == "172.31.13.241");
    CHECK(snap.ingress_port == 9091);
    CHECK(snap.address == "collector20.example"); // the egress is untouched by the ingress object
    CHECK(snap.port == 9095);
    CHECK(snap.enabled == true);
    CHECK(snap.actuation_enabled == true);
    // what the three give derive(): both ingresses on the object's address and port
    Config c;
    const Desired d = derive(snap, c);
    CHECK(d.run);
    CHECK(d.egress_uri == "quic://collector20.example:9095");
    CHECK(d.udp_bind == "172.31.13.241");
    CHECK(d.udp_port == 9091);
    CHECK(d.tcp_port() == 9091);
    // an unreadable reply leaves the snapshot alone
    const SettingsSnapshot before = snap;
    m = sealed(b.bus, "i", [](sd_bus_message *x) { REQUIRE(sd_bus_message_append(x, "i", 3) >= 0); });
    CHECK_FALSE(parse_object_reply(m, SettingsObject::Telemetry, snap, err));
    CHECK(snap == before);
    CHECK(err.find("GetAll") != std::string::npos);
    sd_bus_message_unref(m);
}


TEST_CASE("apply_properties_changed merges the changed values of the telemetry object and flags invalidated ones", "[inputs][settings][bus]")
{
    Bus b;
    if(!b.bus)
        SKIP("no session bus");
    const SettingsObjects objects = settings_objects(Config{});
    SettingsSnapshot snap;
    snap.enabled = false;
    snap.address = "collector20.example";
    bool full = true;
    bool ignored = true;
    std::string err;
    const char *telemetry = "/xyz/openbmc_project/telemetry/nst/telemetry";
    sd_bus_message *m =
        sealed(b.bus, "sa{sv}as", [](sd_bus_message *x) { REQUIRE(sd_bus_message_append(x, "sa{sv}as", "xyz.openbmc_project.Telemetry.Nst.Telemetry", 1, "Enabled", "b", 1, 0) >= 0); }, telemetry);
    REQUIRE(apply_properties_changed(m, objects, snap, full, ignored, err));
    CHECK_FALSE(full);
    CHECK_FALSE(ignored);
    CHECK(snap.enabled == true);
    CHECK(snap.address == "collector20.example"); // untouched
    sd_bus_message_unref(m);
    // an invalidated property has no value in the signal: a full read is needed, the rest is still merged
    m = sealed(
        b.bus, "sa{sv}as", [](sd_bus_message *x) { REQUIRE(sd_bus_message_append(x, "sa{sv}as", "xyz.openbmc_project.Telemetry.Nst.Telemetry", 1, "Port", "q", 7, 1, "Address") >= 0); }, telemetry);
    REQUIRE(apply_properties_changed(m, objects, snap, full, ignored, err));
    CHECK(full);
    CHECK_FALSE(ignored);
    CHECK(snap.port == 7);
    sd_bus_message_unref(m);
    // an unreadable signal leaves the snapshot alone
    const SettingsSnapshot before = snap;
    m = sealed(b.bus, "i", [](sd_bus_message *x) { REQUIRE(sd_bus_message_append(x, "i", 3) >= 0); });
    CHECK_FALSE(apply_properties_changed(m, objects, snap, full, ignored, err));
    CHECK(snap == before);
    CHECK(err.find("PropertiesChanged") != std::string::npos);
    sd_bus_message_unref(m);
}


TEST_CASE("apply_properties_changed tells the channel objects apart by the interface", "[inputs][settings][bus]")
{
    Bus b;
    if(!b.bus)
        SKIP("no session bus");
    Config c;
    std::string err;
    REQUIRE(parse_config_text("settings_interface=com.nvidia.Telemetry.Nst\n", c, err));
    const SettingsObjects objects = settings_objects(c);
    SettingsSnapshot snap; // came from the channel objects
    snap.enabled = true;
    snap.address = "collector20.example";
    snap.port = 9095;
    bool full = true;
    bool ignored = true;
    // actuation object: Enabled is the actuation switch, its Port is not the egress port
    const char *root = "/xyz/openbmc_project/telemetry/nst";
    sd_bus_message *m = sealed(
        b.bus, "sa{sv}as", [](sd_bus_message *x) { REQUIRE(sd_bus_message_append(x, "sa{sv}as", "com.nvidia.Telemetry.Nst.Actuation", 2, "Enabled", "b", 1, "Port", "q", 9091, 0) >= 0); },
        "/xyz/openbmc_project/telemetry/nst/actuation");
    REQUIRE(apply_properties_changed(m, objects, snap, full, ignored, err));
    CHECK_FALSE(full);
    CHECK_FALSE(ignored);
    CHECK(snap.actuation_enabled == true);
    CHECK(snap.enabled == true);
    CHECK(snap.port == 9095);
    sd_bus_message_unref(m);
    // ingress object: Address and Port are the ingress
    m = sealed(
        b.bus, "sa{sv}as", [](sd_bus_message *x) { REQUIRE(sd_bus_message_append(x, "sa{sv}as", "com.nvidia.Telemetry.Nst.Ingress", 2, "Address", "s", "172.31.13.241", "Port", "q", 9091, 0) >= 0); },
        "/xyz/openbmc_project/telemetry/nst/ingress");
    REQUIRE(apply_properties_changed(m, objects, snap, full, ignored, err));
    CHECK(snap.ingress_address == "172.31.13.241");
    CHECK(snap.ingress_port == 9091);
    CHECK(snap.address == "collector20.example");
    sd_bus_message_unref(m);
    // telemetry object: the egress, with the per-interface enum prefix
    m = sealed(
        b.bus, "sa{sv}as", [](sd_bus_message *x)
        { REQUIRE(sd_bus_message_append(x, "sa{sv}as", "com.nvidia.Telemetry.Nst.Telemetry", 1, "Transport", "s", "com.nvidia.Telemetry.Nst.Telemetry.Transport.QUICStream", 0) >= 0); },
        "/xyz/openbmc_project/telemetry/nst/telemetry");
    REQUIRE(apply_properties_changed(m, objects, snap, full, ignored, err));
    CHECK_FALSE(ignored);
    CHECK(snap.transport == "QUICStream");
    sd_bus_message_unref(m);
    // the same value written again (an idempotent write) is a settings change like any other, not an ignored signal
    SettingsSnapshot before = snap;
    m = sealed(
        b.bus, "sa{sv}as", [](sd_bus_message *x)
        { REQUIRE(sd_bus_message_append(x, "sa{sv}as", "com.nvidia.Telemetry.Nst.Telemetry", 1, "Transport", "s", "com.nvidia.Telemetry.Nst.Telemetry.Transport.QUICStream", 0) >= 0); },
        "/xyz/openbmc_project/telemetry/nst/telemetry");
    REQUIRE(apply_properties_changed(m, objects, snap, full, ignored, err));
    CHECK_FALSE(full);
    CHECK_FALSE(ignored);
    CHECK(snap == before);
    sd_bus_message_unref(m);
    // the root interface on the root path (the single object of images built before the split, no longer read): another
    // interface under the root, ignored, even with a property invalidated
    m = sealed(b.bus, "sa{sv}as", [](sd_bus_message *x) { REQUIRE(sd_bus_message_append(x, "sa{sv}as", "com.nvidia.Telemetry.Nst", 1, "Enabled", "b", 0, 1, "Address") >= 0); }, root);
    REQUIRE(apply_properties_changed(m, objects, snap, full, ignored, err));
    CHECK_FALSE(full);
    CHECK(ignored);
    CHECK(snap == before);
    sd_bus_message_unref(m);
    // an interface that is none of the objects (another object under the settings path): ignored
    m = sealed(b.bus, "sa{sv}as", [](sd_bus_message *x) { REQUIRE(sd_bus_message_append(x, "sa{sv}as", "com.nvidia.Telemetry.Nst.Participant", 1, "Enabled", "b", 0, 0) >= 0); }, root);
    REQUIRE(apply_properties_changed(m, objects, snap, full, ignored, err));
    CHECK_FALSE(full);
    CHECK(ignored);
    CHECK(snap == before);
    sd_bus_message_unref(m);
    // the telemetry interface on another path under the root (not the telemetry object): ignored, nothing merged
    m = sealed(
        b.bus, "sa{sv}as", [](sd_bus_message *x) { REQUIRE(sd_bus_message_append(x, "sa{sv}as", "com.nvidia.Telemetry.Nst.Telemetry", 1, "Address", "s", "elsewhere.example", 0) >= 0); },
        "/xyz/openbmc_project/telemetry/nst/other");
    REQUIRE(apply_properties_changed(m, objects, snap, full, ignored, err));
    CHECK_FALSE(full);
    CHECK(ignored);
    CHECK(snap == before);
    CHECK(snap.address == "collector20.example");
    sd_bus_message_unref(m);
}


namespace
{
struct Reply
{
    bool got = false;
    std::string error_name;
};
int on_reply(sd_bus_message *m, void *userdata, sd_bus_error *)
{
    auto &r = *static_cast<Reply *>(userdata);
    r.got = true;
    const sd_bus_error *e = sd_bus_message_get_error(m);
    r.error_name = e && e->name ? e->name : "";
    return 0;
}
}

TEST_CASE("request_get_all returns before the bus answers; a missing object is an error reply", "[inputs][settings][bus]")
{
    Bus b;
    if(!b.bus)
        SKIP("no session bus");
    Config c;
    c.settings_busname = "test.nst.nosuch.settings";
    Reply reply;
    sd_bus_slot *slot = nullptr;
    const auto t0 = std::chrono::steady_clock::now();
    REQUIRE(request_get_all(b.bus, c, settings_objects(c).telemetry, &slot, on_reply, &reply) >= 0);
    CHECK(std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count() < 100);
    CHECK_FALSE(reply.got); // nothing was waited for
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while(!reply.got && std::chrono::steady_clock::now() < deadline)
    {
        const int r = sd_bus_process(b.bus, nullptr);
        REQUIRE(r >= 0);
        if(r == 0)
            sd_bus_wait(b.bus, 100000);
    }
    REQUIRE(reply.got);
    CHECK(reply.error_name == "org.freedesktop.DBus.Error.ServiceUnknown");
    sd_bus_slot_unref(slot);
}


TEST_CASE("derive: an ingress Address that is not a host name or IP address is malformed, not a bind to retry", "[inputs][settings]")
{
    Config c;
    std::string err;
    REQUIRE(parse_config_text("udp_bind=127.0.0.1\nudp_port=20001\n", c, err));
    SettingsSnapshot s;
    s.enabled = true;
    s.address = "collector20.example";
    s.transport = "QUICStream";
    for(const char *bad : { "10.0.0.1:1?x", "bad host", "a/b#c", "[", "fe80::1%", "host@x" })
    {
        s.ingress_address = bad;
        const Desired d = derive(s, c);
        INFO(bad);
        CHECK_FALSE(d.run);
        CHECK(d.malformed);
        CHECK_FALSE(d.transport_not_allowed);
        CHECK(d.reason.find("ingress address cannot be parsed") != std::string::npos);
        CHECK(d.udp_bind == "127.0.0.1"); // nothing is bound from it
    }
    // both switches off: Stopped/Disabled, whatever the ingress Address says
    s.enabled = false;
    s.ingress_address = "bad host";
    Desired d = derive(s, c);
    CHECK_FALSE(d.malformed);
    CHECK(d.reason == "Enabled and ActuationEnabled are false");
    // an IPv6 literal, bracketed or not, binds as the bare address (the runner brackets it in the listen URI)
    s.enabled = true;
    s.ingress_address = "[fd00::2]";
    d = derive(s, c);
    CHECK(d.run);
    CHECK(d.udp_bind == "fd00::2");
    s.ingress_address = "fd00::2";
    d = derive(s, c);
    CHECK(d.run);
    CHECK(d.udp_bind == "fd00::2");
    // a host name and an IPv4 address go as they are
    s.ingress_address = "bmc-internal.example";
    CHECK(derive(s, c).udp_bind == "bmc-internal.example");
    s.ingress_address = "172.31.13.241";
    CHECK(derive(s, c).udp_bind == "172.31.13.241");
}


TEST_CASE("derive: the switches are independent", "[inputs][settings]")
{
    Config c;
    SettingsSnapshot s;
    s.address = "10.0.0.1";
    s.port = 4433;
    s.transport = "QUICStream";
    SECTION("telemetry off, actuation on: actuation-only instance on the quic stream")
    {
        s.enabled = false;
        s.actuation_enabled = true;
        const Desired d = derive(s, c);
        CHECK(d.run);
        CHECK_FALSE(d.telemetry);
        CHECK(d.actuation);
        CHECK(d.tcp_port() == d.udp_port);
    }
    SECTION("telemetry off, actuation on, Transport UDP: refused like every UDP egress (D5-23)")
    {
        s.transport = "UDP";
        s.enabled = false;
        s.actuation_enabled = true;
        const Desired d = derive(s, c);
        CHECK_FALSE(d.run);
        CHECK(d.reason.find("QUICStream only") != std::string::npos);
    }
    SECTION("telemetry on, actuation on: both ingresses")
    {
        s.enabled = true;
        s.actuation_enabled = true;
        const Desired d = derive(s, c);
        CHECK(d.run);
        CHECK(d.telemetry);
        CHECK(d.actuation);
    }
    SECTION("a telemetry toggle with actuation on is a different Desired, so the instance is re-applied")
    {
        s.enabled = true;
        s.actuation_enabled = true;
        const Desired on = derive(s, c);
        s.enabled = false;
        const Desired off = derive(s, c);
        CHECK(on != off);
    }
}
