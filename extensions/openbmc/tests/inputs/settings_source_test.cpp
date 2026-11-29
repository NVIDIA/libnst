// SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES. All rights reserved.
// SPDX-License-Identifier: Apache-2.0
// Inputs layer: derive() as a pure function over the five settings; the
// GetAll and PropertiesChanged parsers on messages built on a session bus; and
// request_settings against a missing object, which must return before the
// bus answers (all bus cases skipped without a session bus).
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


TEST_CASE("derive: ingress and TLS come from the configuration file", "[inputs][settings]")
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


TEST_CASE("Desired equality ignores the reason text", "[inputs][settings]")
{
    Desired a;
    Desired b;
    a.reason = "x";
    CHECK(a == b);
    b.udp_port = 1;
    CHECK(a != b);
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

/** A sealed message with the given body, rewound for reading. */
template<typename Fill>
static sd_bus_message *sealed(sd_bus *bus, const char *signature, const Fill &fill)
{
    sd_bus_message *m = nullptr;
    REQUIRE(sd_bus_message_new_signal(bus, &m, "/test/settings", "test.Settings", "PropertiesChanged") >= 0);
    (void)signature;
    fill(m);
    REQUIRE(sd_bus_message_seal(m, 1, 0) >= 0);
    REQUIRE(sd_bus_message_rewind(m, 1) >= 0);
    return m;
}
}

TEST_CASE("parse_settings_reply reads every property shape and skips unknown ones", "[inputs][settings][bus]")
{
    Bus b;
    if(!b.bus)
        SKIP("no session bus");
    sd_bus_message *m = sealed(b.bus, "a{sv}",
        [](sd_bus_message *x)
        {
            // the five properties of the interface, plus names and types it does not have, which are skipped:
            // a property of the old shape (TelemetryEndpoint), one with the right name and a wrong type (Port as "u"), an unknown one
            REQUIRE(sd_bus_message_append(x, "a{sv}", 8, "Enabled", "b", 1, "Address", "s", "collector20.example", "Port", "q", 9095, "Transport", "s",
                        "xyz.openbmc_project.Telemetry.Nst.Transport.QUICStream", "TelemetryEndpoint", "s", "udp://ignored.example:1", "TelemetryPayloadTypes", "a(uu)", 1, 42623, 1, "Unknown", "i", 7,
                        "Port", "u", 7)
                    >= 0);
        });
    SettingsSnapshot out;
    std::string err;
    REQUIRE(parse_settings_reply(m, out, err));
    CHECK(out.enabled == true);
    CHECK(out.address == "collector20.example");
    CHECK(out.port == 9095); // the "q" value; the wrongly typed repeat was skipped
    CHECK(out.transport == "QUICStream");
    CHECK_FALSE(out.actuation_enabled.has_value());
    sd_bus_message_unref(m);
}


TEST_CASE("apply_properties_changed merges the changed values and flags invalidated ones", "[inputs][settings][bus]")
{
    Bus b;
    if(!b.bus)
        SKIP("no session bus");
    SettingsSnapshot snap;
    snap.enabled = false;
    snap.address = "collector20.example";
    bool full = true;
    std::string err;
    sd_bus_message *m = sealed(b.bus, "sa{sv}as", [](sd_bus_message *x) { REQUIRE(sd_bus_message_append(x, "sa{sv}as", "xyz.openbmc_project.Telemetry.Nst", 1, "Enabled", "b", 1, 0) >= 0); });
    REQUIRE(apply_properties_changed(m, snap, full, err));
    CHECK_FALSE(full);
    CHECK(snap.enabled == true);
    CHECK(snap.address == "collector20.example"); // untouched
    sd_bus_message_unref(m);
    // an invalidated property has no value in the signal: a full read is needed, the rest is still merged
    m = sealed(b.bus, "sa{sv}as", [](sd_bus_message *x) { REQUIRE(sd_bus_message_append(x, "sa{sv}as", "xyz.openbmc_project.Telemetry.Nst", 1, "ActuationEnabled", "b", 1, 1, "Address") >= 0); });
    REQUIRE(apply_properties_changed(m, snap, full, err));
    CHECK(full);
    CHECK(snap.actuation_enabled == true);
    sd_bus_message_unref(m);
    // an unreadable signal leaves the snapshot alone
    const SettingsSnapshot before = snap;
    m = sealed(b.bus, "i", [](sd_bus_message *x) { REQUIRE(sd_bus_message_append(x, "i", 3) >= 0); });
    CHECK_FALSE(apply_properties_changed(m, snap, full, err));
    CHECK(snap == before);
    CHECK(err.find("PropertiesChanged") != std::string::npos);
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

TEST_CASE("request_settings returns before the bus answers; a missing object is an error reply", "[inputs][settings][bus]")
{
    Bus b;
    if(!b.bus)
        SKIP("no session bus");
    Config c;
    c.settings_busname = "test.nst.nosuch.settings";
    Reply reply;
    sd_bus_slot *slot = nullptr;
    const auto t0 = std::chrono::steady_clock::now();
    REQUIRE(request_settings(b.bus, c, &slot, on_reply, &reply) >= 0);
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
