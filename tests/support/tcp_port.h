// SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include <arpa/inet.h>
#include <catch2/catch_test_macros.hpp>
#include <cstdint>
#include <netinet/in.h>
#include <sys/socket.h>
#include "socket.h"

namespace nst::test
{

// A loopback TCP port bound but never listening. Parallel test processes
// cannot take it while a test's listener is down, connects to it are refused,
// and SO_REUSEADDR still lets the test's own listeners bind it.
struct PortReservation
{
    network::FileDescriptor socket;
    uint16_t port = 0;
};

inline PortReservation ReserveLoopbackPort()
{
    network::FileDescriptor socket_fd(socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0));
    REQUIRE(socket_fd);
    const int enabled = 1;
    REQUIRE(setsockopt(socket_fd.Get(), SOL_SOCKET, SO_REUSEADDR, &enabled, sizeof(enabled)) == 0);
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    REQUIRE(bind(socket_fd.Get(), reinterpret_cast<const sockaddr *>(&address), sizeof(address)) == 0);
    socklen_t length = sizeof(address);
    REQUIRE(getsockname(socket_fd.Get(), reinterpret_cast<sockaddr *>(&address), &length) == 0);
    return { std::move(socket_fd), ntohs(address.sin_port) };
}

}
