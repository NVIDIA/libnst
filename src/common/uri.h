// SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace nst::network
{

enum class UriParseError
{
    NONE,
    EMPTY,
    MISSING_SCHEME,
    INVALID_SCHEME,
    UNSUPPORTED_COMPONENT,
    EMPTY_HOST,
    INVALID_AUTHORITY,
    IPV6_REQUIRES_BRACKETS,
    INVALID_IPV6_LITERAL,
    MISSING_PORT,
    INVALID_PORT,
    INVALID_QUERY,
};

// An empty host (scheme://:port) and the raw query are returned as-is;
// each consumer decides whether it accepts them.
struct Uri
{
    std::string scheme;
    std::string host;
    uint16_t port = 0;
    std::string query;
};

struct UriParseResult
{
    Uri uri;
    UriParseError error = UriParseError::NONE;
    std::string message;

    explicit operator bool() const
    {
        return error == UriParseError::NONE;
    }
};

std::string format_endpoint(std::string_view host, uint16_t port);
UriParseResult parse_uri(std::string_view text);

// Splits a raw URI query on '&'. Empty options are kept so callers can reject them.
std::vector<std::string_view> split_query(std::string_view query);

// Percent-encodes a query value. Unreserved characters stay literal; every other byte becomes uppercase %XX.
std::string percent_encode(std::string_view value);

// Percent-decodes a query value. `key` names the option when the encoding is truncated or not hexadecimal.
std::string percent_decode(std::string_view key, std::string_view value);

} // namespace nst::network
