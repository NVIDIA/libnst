// SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <csignal>
#include <exception>
#include <iostream>
#include <memory>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>
#include "cli.h"
#include "nst_gateway.h"
#ifndef NST_DISABLE_QUIC
#include "uri.h"
#endif

namespace
{

using GatewayPtr = std::unique_ptr<nst_gateway_t, decltype(&nst_gateway_destroy)>;

class SignalMask
{
public:
    explicit SignalMask(const sigset_t &signals)
    {
        const int status = pthread_sigmask(SIG_BLOCK, &signals, &_previous);
        if(status != 0)
            throw std::system_error(status, std::generic_category(), "failed to block SIGINT");
        _active = true;
    }

    ~SignalMask()
    {
        if(_active)
            static_cast<void>(pthread_sigmask(SIG_SETMASK, &_previous, nullptr));
    }

    SignalMask(const SignalMask &) = delete;
    SignalMask &operator=(const SignalMask &) = delete;

private:
    sigset_t _previous{};
    bool _active = false;
};

void debug_log(void *, char const *message)
{
    try
    {
        std::cerr << "gateway debug: " << message << '\n';
    }
    catch(...)
    {
    }
}

std::string error_detail(nst_gateway_t *gateway, nst_gateway_status_t status)
{
    size_t required_size = 0;
    if(gateway == nullptr || nst_gateway_get_last_error(gateway, nullptr, 0, &required_size) != NST_GATEWAY_STATUS_BUFFER_TOO_SMALL)
        return nst_gateway_status_string(status);

    std::string detail(required_size, '\0');
    if(nst_gateway_get_last_error(gateway, detail.data(), detail.size(), &required_size) != NST_GATEWAY_STATUS_OK || detail.empty() || detail.front() == '\0')
        return nst_gateway_status_string(status);
    detail.pop_back();
    return detail;
}

#ifndef NST_DISABLE_QUIC
std::string quic_output_with_tls_overrides(const nst::gateway_cli::Config &config, std::string query)
{
    for(const auto &[key, value] : config.quic_tls_overrides)
    {
        const std::string prefix = std::string(key) + '=';
        const std::string replacement = prefix + nst::network::percent_encode(value);
        const auto options = nst::network::split_query(query);
        const auto existing = std::find_if(options.begin(), options.end(), [&prefix](std::string_view option) { return option.substr(0, prefix.size()) == prefix; });
        if(existing != options.end())
            query.replace(existing->data() - query.data(), existing->size(), replacement);
        else
        {
            if(!query.empty())
                query += '&';
            query += replacement;
        }
    }
    return config.output_uri.substr(0, config.output_uri.find('?')) + '?' + query;
}
#endif

bool apply_configuration(nst_gateway_t *gateway, const nst::gateway_cli::Config &config)
{
    std::string output_uri = config.output_uri;
#ifndef NST_DISABLE_QUIC
    bool tls_on_udp_output = false;
    if(!config.quic_tls_overrides.empty())
    {
        auto parsed = nst::network::parse_uri(output_uri);
        if(parsed && parsed.uri.scheme == "quic")
            output_uri = quic_output_with_tls_overrides(config, std::move(parsed.uri.query));
        else if(parsed && parsed.uri.scheme == "udp")
            tls_on_udp_output = true;
    }
#endif
    nst_gateway_status_t status = nst_gateway_set_output_uri(gateway, output_uri.c_str());
    if(status != NST_GATEWAY_STATUS_OK)
    {
        std::cerr << "gateway: error: " << error_detail(gateway, status) << '\n';
        return false;
    }

#ifndef NST_DISABLE_QUIC
    if(config.quic_mode)
    {
        status = nst_gateway_set_quic_mode(gateway, *config.quic_mode);
        if(status != NST_GATEWAY_STATUS_OK)
        {
            std::cerr << "gateway: error: " << error_detail(gateway, status) << '\n';
            return false;
        }
    }

    if(tls_on_udp_output)
    {
        std::cerr << "gateway: error: QUIC TLS configuration cannot be used with a UDP output\n";
        return false;
    }
#endif

    if(config.udp_receive_buffer_size != 0)
    {
        status = nst_gateway_set_udp_receive_buffer_size(gateway, config.udp_receive_buffer_size);
        if(status != NST_GATEWAY_STATUS_OK)
        {
            std::cerr << "gateway: error: " << error_detail(gateway, status) << '\n';
            return false;
        }
    }

    if(config.system_uuid)
    {
        status = nst_gateway_set_system_uuid(gateway, config.system_uuid->data());
        if(status != NST_GATEWAY_STATUS_OK)
        {
            std::cerr << "gateway: error: " << error_detail(gateway, status) << '\n';
            return false;
        }
    }

    for(const auto &input : config.inputs)
    {
        if(input.tcp)
            status = nst_gateway_add_tcp_input(gateway, input.uri.c_str());
        else if(!input.uri.empty())
            status = nst_gateway_add_input_uri(gateway, input.uri.c_str());
        else
            status = nst_gateway_add_input(gateway, input.host.c_str(), input.port);
        if(status != NST_GATEWAY_STATUS_OK)
        {
            std::cerr << "gateway: error: " << error_detail(gateway, status) << '\n';
            return false;
        }
    }

    if(config.debug)
    {
        status = nst_gateway_set_log_callback(gateway, &debug_log, nullptr);
        if(status != NST_GATEWAY_STATUS_OK)
        {
            std::cerr << "gateway: error: " << error_detail(gateway, status) << '\n';
            return false;
        }
    }
    return true;
}

#ifdef NST_ENABLE_STATISTICS
void print_statistics(nst_gateway_t *gateway)
{
    constexpr std::array COUNTER_NAMES{
        "packets_sent",
        "bytes_sent",
        "send_failures",
        "packets_received",
        "bytes_received",
        "packets_forwarded",
        "async_send_failures",
        "connection_attempts",
        "connections_established",
        "connection_failures",
        "connections_closed",
    };
    // Keep gateway output limited to its contiguous transport counter range.
    static_assert(COUNTER_NAMES.size() == NST_STATISTICS_CONNECTIONS_CLOSED + 1);

    std::cout << "gateway statistics:\n";
    for(size_t index = 0; index < COUNTER_NAMES.size(); ++index)
    {
        uint64_t value = 0;
        const auto status = nst_gateway_get_statistics_counter(gateway, static_cast<StatisticsCounter>(index), &value);
        if(status != NST_GATEWAY_STATUS_OK)
        {
            std::cerr << "gateway: error: failed to read statistics: " << nst_gateway_status_string(status) << '\n';
            return;
        }
        std::cout << "  " << COUNTER_NAMES[index] << ": " << value << '\n';
    }
}
#endif

int run(const nst::gateway_cli::Config &config)
{
    nst_gateway_t *raw_gateway = nullptr;
    nst_gateway_status_t status = nst_gateway_create(&raw_gateway);
    if(status != NST_GATEWAY_STATUS_OK)
    {
        std::cerr << "gateway: error: " << nst_gateway_status_string(status) << '\n';
        return 1;
    }
    GatewayPtr gateway(raw_gateway, &nst_gateway_destroy);
    if(!apply_configuration(gateway.get(), config))
        return 1;

    sigset_t interrupt_set;
    sigemptyset(&interrupt_set);
    sigaddset(&interrupt_set, SIGINT);
    SignalMask signal_mask(interrupt_set);

    status = nst_gateway_start(gateway.get());
    if(status != NST_GATEWAY_STATUS_OK)
    {
        std::cerr << "gateway: error: " << error_detail(gateway.get(), status) << '\n';
        return 1;
    }

    std::atomic<bool> signal_waiter_done{ false };
    std::atomic<int> signal_waiter_error{ 0 };
    std::atomic<nst_gateway_status_t> stop_status{ NST_GATEWAY_STATUS_OK };
    std::thread signal_waiter(
        [&interrupt_set, &gateway, &signal_waiter_done, &signal_waiter_error, &stop_status]
        {
            while(!signal_waiter_done.load())
            {
                timespec timeout{};
                timeout.tv_nsec = 100'000'000;
                const int received_signal = sigtimedwait(&interrupt_set, nullptr, &timeout);
                if(received_signal == SIGINT)
                {
                    stop_status = nst_gateway_stop(gateway.get());
                    continue;
                }
                if(received_signal < 0 && errno != EAGAIN && errno != EINTR)
                {
                    signal_waiter_error = errno;
                    static_cast<void>(nst_gateway_stop(gateway.get()));
                    return;
                }
            }
        });

    status = nst_gateway_wait(gateway.get());
    signal_waiter_done = true;
    signal_waiter.join();

#ifdef NST_ENABLE_STATISTICS
    print_statistics(gateway.get());
#endif

    if(signal_waiter_error != 0)
    {
        std::cerr << "gateway: error: failed to wait for SIGINT: " << std::error_code(signal_waiter_error, std::generic_category()).message() << '\n';
        return 1;
    }
    if(stop_status != NST_GATEWAY_STATUS_OK)
    {
        std::cerr << "gateway: error: " << error_detail(gateway.get(), stop_status) << '\n';
        return 1;
    }
    if(status != NST_GATEWAY_STATUS_OK)
    {
        std::cerr << "gateway: error: " << error_detail(gateway.get(), status) << '\n';
        return 1;
    }
    return 0;
}

}

int main(int argc, char *argv[])
{
    const std::string_view program_name = argc > 0 ? argv[0] : "gateway";
    const std::vector<std::string_view> arguments(argc > 0 ? argv + 1 : argv, argv + argc);

    const nst::gateway_cli::ParseResult result = nst::gateway_cli::parse_arguments(arguments);
    if(result.action == nst::gateway_cli::ParseAction::HELP)
    {
        std::cout << nst::gateway_cli::usage(program_name);
        return 0;
    }
    if(result.action == nst::gateway_cli::ParseAction::ERROR)
    {
        std::cerr << "gateway: error: " << result.error << '\n';
        std::cerr << nst::gateway_cli::usage(program_name);
        return 1;
    }

    try
    {
        return run(result.config);
    }
    catch(const std::exception &error)
    {
        std::cerr << "gateway: error: " << error.what() << '\n';
        return 1;
    }
    catch(...)
    {
        std::cerr << "gateway: error: unhandled exception\n";
        return 1;
    }
}
