// SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include "uri.h"
#include <charconv>
#include <limits>
#include <system_error>
#include <utility>
#include "throw_error.h"

namespace nst::network
{
namespace
{

constexpr std::string_view SCHEME_SEPARATOR = "://";

UriParseResult failure(UriParseError error, std::string message)
{
    UriParseResult result;
    result.error = error;
    result.message = std::move(message);
    return result;
}

bool is_scheme_start(char value)
{
    return (value >= 'A' && value <= 'Z') || (value >= 'a' && value <= 'z');
}

bool is_scheme_character(char value)
{
    return is_scheme_start(value) || (value >= '0' && value <= '9') || value == '+' || value == '-' || value == '.';
}

bool contains_invalid_host_character(std::string_view host)
{
    for(const unsigned char value : host)
    {
        if(value <= 0x20 || value == 0x7f)
            return true;
    }
    return false;
}

} // namespace

std::string format_endpoint(std::string_view host, uint16_t port)
{
    std::string result;
    if(host.find(':') != std::string_view::npos)
    {
        result += '[';
        result += host;
        result += ']';
    }
    else
    {
        result += host;
    }
    result += ':';
    result += std::to_string(port);
    return result;
}

UriParseResult parse_uri(std::string_view text)
{
    if(text.empty())
        return failure(UriParseError::EMPTY, "URI cannot be empty");

    const size_t scheme_end = text.find(SCHEME_SEPARATOR);
    if(scheme_end == std::string_view::npos || scheme_end == 0)
        return failure(UriParseError::MISSING_SCHEME, "URI must use scheme://host:port syntax");

    const std::string_view scheme = text.substr(0, scheme_end);
    if(!is_scheme_start(scheme.front()))
        return failure(UriParseError::INVALID_SCHEME, "URI scheme must begin with an ASCII letter");
    for(const char value : scheme)
    {
        if(!is_scheme_character(value))
            return failure(UriParseError::INVALID_SCHEME, "URI scheme contains an invalid character");
    }

    std::string_view authority = text.substr(scheme_end + SCHEME_SEPARATOR.size());
    std::string_view query;
    if(const size_t query_start = authority.find('?'); query_start != std::string_view::npos)
    {
        query = authority.substr(query_start + 1);
        authority = authority.substr(0, query_start);
        if(query.empty())
            return failure(UriParseError::INVALID_QUERY, "URI query cannot be empty");
        if(contains_invalid_host_character(query) || query.find_first_of("/?#") != std::string_view::npos)
            return failure(UriParseError::INVALID_QUERY, "URI query contains an invalid character");
    }
    if(authority.find_first_of("/#@") != std::string_view::npos)
        return failure(UriParseError::UNSUPPORTED_COMPONENT, "URI paths, fragments, and user information are not supported");
    if(authority.empty())
        return failure(UriParseError::EMPTY_HOST, "URI host cannot be empty");

    std::string_view host;
    std::string_view port_text;
    if(authority.front() == '[')
    {
        const size_t closing_bracket = authority.find(']');
        if(closing_bracket == std::string_view::npos || authority.find('[', 1) != std::string_view::npos || authority.find(']', closing_bracket + 1) != std::string_view::npos)
            return failure(UriParseError::INVALID_IPV6_LITERAL, "URI contains invalid IPv6 brackets");
        host = authority.substr(1, closing_bracket - 1);
        if(host.empty() || host.find(':') == std::string_view::npos || contains_invalid_host_character(host))
            return failure(UriParseError::INVALID_IPV6_LITERAL, "URI contains an invalid bracketed IPv6 host");
        if(closing_bracket + 1 == authority.size() || authority[closing_bracket + 1] != ':')
            return failure(UriParseError::MISSING_PORT, "URI must include a port after the bracketed IPv6 host");
        port_text = authority.substr(closing_bracket + 2);
    }
    else
    {
        if(authority.find_first_of("[]") != std::string_view::npos)
            return failure(UriParseError::INVALID_AUTHORITY, "URI contains misplaced brackets");

        const size_t separator = authority.find(':');
        if(separator == std::string_view::npos)
            return failure(UriParseError::MISSING_PORT, "URI must include a port");
        if(authority.find(':', separator + 1) != std::string_view::npos)
            return failure(UriParseError::IPV6_REQUIRES_BRACKETS, "IPv6 URI hosts must be enclosed in brackets");

        host = authority.substr(0, separator);
        port_text = authority.substr(separator + 1);
        if(contains_invalid_host_character(host))
            return failure(UriParseError::INVALID_AUTHORITY, "URI host contains an invalid character");
    }

    if(port_text.empty())
        return failure(UriParseError::MISSING_PORT, "URI port is not specified");

    uint32_t parsed_port = 0;
    const auto port_result = std::from_chars(port_text.data(), port_text.data() + port_text.size(), parsed_port, 10);
    if(port_result.ec != std::errc() || port_result.ptr != port_text.data() + port_text.size() || parsed_port == 0 || parsed_port > std::numeric_limits<uint16_t>::max())
        return failure(UriParseError::INVALID_PORT, "URI port must be a decimal number between 1 and 65535");

    std::string normalized_scheme(scheme);
    for(char &value : normalized_scheme)
    {
        if(value >= 'A' && value <= 'Z')
            value = static_cast<char>(value - 'A' + 'a');
    }

    UriParseResult result;
    result.uri = { std::move(normalized_scheme), std::string(host), static_cast<uint16_t>(parsed_port), std::string(query) };
    return result;
}


std::vector<std::string_view> split_query(std::string_view query)
{
    std::vector<std::string_view> options;
    for(size_t start = 0; !query.empty();)
    {
        const size_t end = query.find('&', start);
        options.push_back(query.substr(start, end == std::string_view::npos ? std::string_view::npos : end - start));
        if(end == std::string_view::npos)
            break;
        start = end + 1;
    }
    return options;
}


std::string percent_encode(std::string_view value)
{
    static constexpr char HEX[] = "0123456789ABCDEF";
    std::string encoded;
    encoded.reserve(value.size());
    for(const unsigned char character : value)
    {
        // Letters, digits, and -._~ stay literal. Every other byte, including bytes above 0x7F, is encoded.
        const bool digit = character >= '0' && character <= '9';
        const bool upper = character >= 'A' && character <= 'Z';
        const bool lower = character >= 'a' && character <= 'z';
        if(digit || upper || lower || character == '-' || character == '.' || character == '_' || character == '~')
        {
            encoded.push_back(static_cast<char>(character));
            continue;
        }
        encoded.push_back('%');
        encoded.push_back(HEX[character >> 4]);
        encoded.push_back(HEX[character & 0x0F]);
    }
    return encoded;
}


static int hex_value(char digit)
{
    if(digit >= '0' && digit <= '9')
        return digit - '0';
    if(digit >= 'a' && digit <= 'f')
        return digit - 'a' + 10;
    if(digit >= 'A' && digit <= 'F')
        return digit - 'A' + 10;
    return -1;
}


std::string percent_decode(std::string_view key, std::string_view value)
{
    std::string decoded;
    decoded.reserve(value.size());
    for(size_t index = 0; index < value.size(); ++index)
    {
        if(value[index] != '%')
        {
            decoded.push_back(value[index]);
            continue;
        }
        if(index + 2 >= value.size())
            throw_error("invalid QUIC URI option '{}': truncated percent-encoding", key);
        const int high = hex_value(value[index + 1]);
        const int low = hex_value(value[index + 2]);
        if(high < 0 || low < 0)
            throw_error("invalid QUIC URI option '{}': invalid percent-encoding", key);
        decoded.push_back(static_cast<char>((high << 4) | low));
        index += 2;
    }
    return decoded;
}

} // namespace nst::network
