// SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include <array>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>
#include "nst_gateway.h"

namespace nst::gateway_cli
{

// UDP inputs use host and port; TCP inputs keep their URI unchanged for the C API.
struct Endpoint
{
    std::string host;
    uint16_t port = 0;
    bool tcp = false;
    std::string uri;

    friend bool operator==(const Endpoint &lhs, const Endpoint &rhs)
    {
        return lhs.host == rhs.host && lhs.port == rhs.port && lhs.tcp == rhs.tcp && lhs.uri == rhs.uri;
    }
};

struct Config
{
    std::string output_uri;
    std::vector<Endpoint> inputs;
    uint32_t udp_receive_buffer_size = 0;
    std::optional<std::array<uint8_t, 16>> system_uuid;
#ifndef NST_DISABLE_QUIC
    std::string quic_ca_path;
    std::string quic_client_certificate_path;
    std::string quic_client_key_path;
    std::string quic_server_name;
    std::optional<nst_gateway_quic_mode_t> quic_mode;
    bool quic_tls_configured = false;
#endif
    bool debug = false;
};

enum class ParseAction
{
    RUN,
    HELP,
    ERROR,
};

struct ParseResult
{
    ParseAction action = ParseAction::ERROR;
    Config config;
    std::string error;
};

ParseResult parse_arguments(const std::vector<std::string_view> &arguments);
std::string usage(std::string_view program_name);

}
