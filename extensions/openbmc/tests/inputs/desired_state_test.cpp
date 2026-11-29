// SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES. All rights reserved.
// SPDX-License-Identifier: Apache-2.0
//
// The actuation ingress is derived, never configured (decision D5-21): the
// NST specification (5.1, 9.5, 19) defines one endpoint and no actuation
// address, so the TCP actuation ingress is the telemetry ingress address and
// port number over TCP, present only while actuation is on.

#include <catch2/catch_test_macros.hpp>
#include "runner/desired_state.hpp"

using namespace nst::openbmc;

TEST_CASE("actuation on: the TCP ingress is the UDP ingress address and port", "[inputs][desired]")
{
    Desired d;
    d.udp_bind = "127.0.0.1";
    d.udp_port = 47771;
    d.actuation = true;
    CHECK(d.tcp_bind() == d.udp_bind);
    CHECK(d.tcp_port() == d.udp_port);
    CHECK(d.tcp_bind() == "127.0.0.1");
    CHECK(d.tcp_port() == 47771);
}


TEST_CASE("actuation off: no TCP ingress", "[inputs][desired]")
{
    Desired d;
    d.udp_bind = "127.0.0.1";
    d.udp_port = 47771;
    d.actuation = false;
    CHECK(d.tcp_bind().empty());
    CHECK(d.tcp_port() == 0);
}


TEST_CASE("the TCP ingress follows the UDP ingress; it is no separate equality input", "[inputs][desired]")
{
    Desired a;
    a.actuation = true;
    Desired b = a;
    CHECK(a == b);
    b.udp_port = static_cast<uint16_t>(a.udp_port + 1);
    CHECK(a != b); // moving the telemetry port moves the actuation port
    CHECK(b.tcp_port() == b.udp_port);
    b.udp_port = a.udp_port;
    b.actuation = false;
    CHECK(a != b); // opening or closing the actuation ingress is a change
}
