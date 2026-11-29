// SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include "cli.h"
#include <algorithm>
#include <charconv>
#include <limits>
#include <sstream>
#include <system_error>
#include <utility>
#include "../uuid.h"

namespace nst::gateway_cli
{
namespace
{

bool parse_unsigned(std::string_view text, uint32_t maximum, uint32_t &value)
{
    if(text.empty())
        return false;

    uint32_t parsed = 0;
    if(const auto result = std::from_chars(text.data(), text.data() + text.size(), parsed, 10); result.ec != std::errc() || result.ptr != text.data() + text.size() || parsed > maximum)
        return false;

    value = parsed;
    return true;
}

bool parse_uuid(std::string_view text, std::array<uint8_t, 16> &uuid)
{
    if(text.size() != 36)
        return false;
    const std::string copy(text);
    return parse_system_uuid(copy.c_str(), uuid.data());
}

bool parse_endpoint(std::string_view text, Endpoint &endpoint, std::string &error)
{
    if(text.empty())
    {
        error = "endpoint cannot be empty";
        return false;
    }

    std::string_view host;
    std::string_view remainder;
    if(text.front() == '[')
    {
        const size_t closing_bracket = text.find(']');
        if(closing_bracket == std::string_view::npos)
        {
            error = "missing closing bracket in IPv6 endpoint '" + std::string(text) + "'";
            return false;
        }
        if(closing_bracket == 1)
        {
            error = "IPv6 host cannot be empty";
            return false;
        }
        if(closing_bracket + 1 >= text.size() || text[closing_bracket + 1] != ':')
        {
            error = "expected a port after bracketed host in endpoint '" + std::string(text) + "'";
            return false;
        }

        host = text.substr(1, closing_bracket - 1);
        remainder = text.substr(closing_bracket + 2);
    }
    else
    {
        if(text.find_first_of("[]") != std::string_view::npos)
        {
            error = "misplaced bracket in endpoint '" + std::string(text) + "'";
            return false;
        }

        const size_t separator = text.find(':');
        if(separator == std::string_view::npos)
        {
            error = "endpoint '" + std::string(text) + "' must include a port";
            return false;
        }
        host = text.substr(0, separator);
        remainder = text.substr(separator + 1);
    }

    if(remainder.find(':') != std::string_view::npos)
    {
        error = "input endpoint must use HOST:PORT; bracket IPv6 addresses";
        return false;
    }

    uint32_t port = 0;
    if(!parse_unsigned(remainder, std::numeric_limits<uint16_t>::max(), port) || port == 0)
    {
        error = "port must be a decimal number between 1 and 65535";
        return false;
    }
    endpoint.host = std::string(host);
    endpoint.port = static_cast<uint16_t>(port);

    return true;
}

std::string format_endpoint(const Endpoint &endpoint)
{
    std::string result;
    if(endpoint.host.find(':') != std::string::npos)
        result = '[' + endpoint.host + ']';
    else
        result = endpoint.host;
    return result + ':' + std::to_string(endpoint.port);
}

}

ParseResult parse_arguments(const std::vector<std::string_view> &arguments)
{
    ParseResult result;
    bool have_output = false;
    bool have_udp_receive_buffer_size = false;
    bool have_debug = false;
#ifndef NST_DISABLE_QUIC
    bool have_quic_ca = false;
    bool have_quic_client_certificate = false;
    bool have_quic_client_key = false;
    bool have_quic_server_name = false;
#endif

    for(size_t index = 0; index < arguments.size(); ++index)
    {
        const std::string_view argument = arguments[index];
        if(argument == "--help" || argument == "-h")
        {
            result.action = ParseAction::HELP;
            result.error.clear();
            return result;
        }
        if(argument == "--debug")
        {
            if(have_debug)
            {
                result.error = "--debug may only be specified once";
                return result;
            }
            have_debug = true;
            result.config.debug = true;
            continue;
        }

        const bool is_output = argument == "--output" || argument == "-o";
        const bool is_tcp_input = argument == "--tcp-input";
        const bool is_input = argument == "--input" || argument == "-i" || is_tcp_input;
        const bool is_system_uuid = argument == "--system-uuid";
        const bool is_udp_receive_buffer_size = argument == "--udp-receive-buffer-size";
        bool known = is_output || is_input || is_system_uuid || is_udp_receive_buffer_size;
#ifndef NST_DISABLE_QUIC
        const bool is_quic_mode = argument == "--quic-mode";
        const bool is_quic_ca = argument == "--quic-ca";
        const bool is_quic_client_certificate = argument == "--quic-client-cert";
        const bool is_quic_client_key = argument == "--quic-client-key";
        const bool is_quic_server_name = argument == "--quic-server-name";
        const bool is_quic_tls = is_quic_ca || is_quic_client_certificate || is_quic_client_key || is_quic_server_name;
        known = known || is_quic_mode || is_quic_tls;
#endif
        if(!known)
        {
            result.error = "unknown option '" + std::string(argument) + "'";
            return result;
        }
        if(index + 1 >= arguments.size())
        {
            result.error = "missing value for " + std::string(argument);
            return result;
        }

        const std::string_view value = arguments[++index];

        if(is_udp_receive_buffer_size)
        {
            if(have_udp_receive_buffer_size)
            {
                result.error = "--udp-receive-buffer-size may only be specified once";
                return result;
            }
            have_udp_receive_buffer_size = true;
            if(!parse_unsigned(value, std::numeric_limits<int>::max() / 2, result.config.udp_receive_buffer_size) || result.config.udp_receive_buffer_size == 0)
            {
                result.error = "--udp-receive-buffer-size requires a decimal byte count between 1 and " + std::to_string(std::numeric_limits<int>::max() / 2);
                return result;
            }
            continue;
        }

#ifndef NST_DISABLE_QUIC
        if(is_quic_mode)
        {
            if(result.config.quic_mode)
            {
                result.error = "--quic-mode may only be specified once";
                return result;
            }
            if(value == "stream")
                result.config.quic_mode = NST_GATEWAY_QUIC_MODE_STREAM;
            else if(value == "datagram")
                result.config.quic_mode = NST_GATEWAY_QUIC_MODE_DATAGRAM;
            else
            {
                result.error = "--quic-mode requires stream or datagram";
                return result;
            }
            continue;
        }
#endif

        if(is_system_uuid)
        {
            if(result.config.system_uuid)
            {
                result.error = "--system-uuid may only be specified once";
                return result;
            }
            std::array<uint8_t, 16> uuid{};
            if(!parse_uuid(value, uuid))
            {
                result.error = "--system-uuid requires a UUID in xxxxxxxx-xxxx-xxxx-xxxx-xxxxxxxxxxxx format";
                return result;
            }
            result.config.system_uuid = uuid;
            continue;
        }

        if(is_output)
        {
            if(have_output)
            {
                result.error = "output may only be specified once";
                return result;
            }
            have_output = true;
            result.config.output_uri = value;
            continue;
        }

#ifndef NST_DISABLE_QUIC
        if(is_quic_tls)
        {
            bool *seen = nullptr;
            std::string *destination = nullptr;
            if(is_quic_ca)
            {
                seen = &have_quic_ca;
                destination = &result.config.quic_ca_path;
            }
            else if(is_quic_client_certificate)
            {
                seen = &have_quic_client_certificate;
                destination = &result.config.quic_client_certificate_path;
            }
            else if(is_quic_client_key)
            {
                seen = &have_quic_client_key;
                destination = &result.config.quic_client_key_path;
            }
            else
            {
                seen = &have_quic_server_name;
                destination = &result.config.quic_server_name;
            }
            if(*seen)
            {
                result.error = std::string(argument) + " may only be specified once";
                return result;
            }
            *seen = true;
            *destination = value;
            result.config.quic_tls_configured = true;
            continue;
        }
#endif

        if(is_tcp_input)
        {
            result.config.inputs.push_back({ {}, 0, true, std::string(value) });
            continue;
        }

        Endpoint endpoint;
        if(std::string parse_error; !parse_endpoint(value, endpoint, parse_error))
        {
            result.error = parse_error;
            return result;
        }

        if(const bool duplicate = std::find(result.config.inputs.begin(), result.config.inputs.end(), endpoint) != result.config.inputs.end(); duplicate)
        {
            result.error = "duplicate input endpoint '" + format_endpoint(endpoint) + "'";
            return result;
        }
        result.config.inputs.push_back(std::move(endpoint));
    }

    if(!have_output)
    {
        result.error = "exactly one output is required";
        return result;
    }
    if(result.config.inputs.empty())
    {
        result.error = "at least one input is required";
        return result;
    }

    result.action = ParseAction::RUN;
    return result;
}

std::string usage(std::string_view program_name)
{
    std::ostringstream usage;
#ifndef NST_DISABLE_QUIC
    constexpr std::string_view QUIC_USAGE = " [QUIC options]";
    constexpr std::string_view OUTPUT_SCHEMES = "udp:// or quic://";
#else
    constexpr std::string_view QUIC_USAGE = "";
    constexpr std::string_view OUTPUT_SCHEMES = "udp://";
#endif
    usage << "Usage: " << program_name << " --output|-o URI (--input|-i HOST:PORT | --tcp-input URI) [...] [--udp-receive-buffer-size BYTES] [--system-uuid UUID]" << QUIC_USAGE << " [--debug]\n"
          << "\n"
          << "Options:\n"
          << "  --output, -o URI                " << OUTPUT_SCHEMES << " output destination\n"
          << "  --input, -i HOST:PORT           UDP bind endpoint; repeat for additional inputs\n"
          << "  --tcp-input URI                 TCP listen URI, e.g. tcp://:10002?listen; repeat for additional inputs\n"
          << "  --udp-receive-buffer-size BYTES Request 1.." << std::numeric_limits<int>::max() / 2 << " bytes per UDP input socket\n"
          << "                                 Default: system setting; startup fails if unmet\n"
          << "                                 Linux reports twice the accepted request; limited by net.core.rmem_max\n"
          << "  --system-uuid UUID              Wrap telemetry in type 3 with this system UUID\n";
#ifndef NST_DISABLE_QUIC
    usage << "  --quic-mode stream|datagram     QUIC output mode (default: stream)\n"
          << "  --quic-ca PATH                  Private CA bundle replacing system trust\n"
          << "  --quic-client-cert PATH         Client certificate for mutual TLS\n"
          << "  --quic-client-key PATH          Client private key for mutual TLS\n"
          << "  --quic-server-name NAME         Override QUIC SNI and certificate name\n";
#endif
    usage << "  --debug                         Log setup details and unusual socket conditions\n"
          << "  --help, -h                      Show this help message\n"
          << "\n"
          << "An empty input host binds all interfaces. IPv6 addresses must be bracketed\n"
          << "and should be quoted in the shell. Quote TCP URIs that contain '&'.\n";
    return usage.str();
}

}
