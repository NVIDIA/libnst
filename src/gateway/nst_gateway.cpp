// SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include "nst_gateway.h"
#include <algorithm>
#include <array>
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <cstring>
#include <exception>
#include <functional>
#include <limits>
#include <memory>
#include <mutex>
#include <new>
#include <set>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include "network_transport_tcp.h"
#include "network_transport_udp.h"
#include "output.h"
#include "runtime.h"
#include "uri.h"

namespace
{

enum class Lifecycle
{
    CONFIGURING,
    STARTING,
    RUNNING,
    STOPPING,
    FINISHED,
};

constexpr uint64_t API_CALL_DESTROYING = UINT64_C(1) << 63;
constexpr uint64_t API_CALL_COUNT_MASK = ~API_CALL_DESTROYING;

struct ApiCallRegistry
{
    std::mutex mutex;
    std::set<nst_gateway_t const *> live_gateways;
};


static ApiCallRegistry &api_call_registry()
{
    // Admission outlives each handle so delayed callers cannot lock freed memory.
    static ApiCallRegistry registry;
    return registry;
}

#ifdef NST_GATEWAY_TESTING
static std::function<void()> &api_entry_hook()
{
    static thread_local std::function<void()> hook;
    return hook;
}
#endif

}

struct nst_gateway_context
{
#ifdef NST_ENABLE_STATISTICS
    nst::Statistics statistics;
#endif
    mutable std::mutex mutex;
    nst::gateway::Config config;
    std::unique_ptr<nst::gateway::Runtime> runtime;
    std::string last_error;
    nst_gateway_log_callback_t log_callback = nullptr;
    void *log_user_data = nullptr;
    Lifecycle lifecycle = Lifecycle::CONFIGURING;
    nst_gateway_status_t terminal_status = NST_GATEWAY_STATUS_OK;
    bool output_configured = false;
    bool wait_in_progress = false;
    mutable std::atomic<uint64_t> api_call_state{ 0 };
    mutable std::mutex api_call_mutex;
    mutable std::condition_variable api_call_condition;
};

namespace
{

class ApiCallGuard
{
public:
    explicit ApiCallGuard(nst_gateway_t const *gateway) noexcept
    {
        if(gateway == nullptr)
            return;

#ifdef NST_GATEWAY_TESTING
        if(const auto &hook = api_entry_hook(); hook)
            hook();
#endif
        auto &registry = api_call_registry();
        std::scoped_lock lock(registry.mutex);
        if(registry.live_gateways.count(gateway) != 0)
        {
            gateway->api_call_state.fetch_add(1);
            _gateway = gateway;
        }
    }

    ~ApiCallGuard()
    {
        if(_gateway == nullptr)
            return;

        std::unique_lock lock(_gateway->api_call_mutex);
        const uint64_t previous = _gateway->api_call_state.fetch_sub(1);
        const bool last_call = (previous & API_CALL_COUNT_MASK) == 1;
        if(last_call)
            _gateway->api_call_condition.notify_all();
    }

    ApiCallGuard(const ApiCallGuard &) = delete;
    ApiCallGuard &operator=(const ApiCallGuard &) = delete;

    explicit operator bool() const
    {
        return _gateway != nullptr;
    }

private:
    nst_gateway_t const *_gateway = nullptr;
};

#ifndef NST_DISABLE_QUIC
bool has_custom_quic_tls_configuration(const nst::gateway::QuicTlsConfig &tls)
{
    return !tls.ca_path.empty() || !tls.client_certificate_path.empty() || !tls.client_key_path.empty() || !tls.server_name.empty();
}
#endif

nst_gateway_status_t set_error_locked(nst_gateway_t *gateway, nst_gateway_status_t status, std::string_view message)
{
    gateway->last_error.assign(message);
    return status;
}

nst_gateway_status_t set_error(nst_gateway_t *gateway, nst_gateway_status_t status, std::string_view message) noexcept
{
    if(gateway == nullptr)
        return status;

    try
    {
        std::scoped_lock lock(gateway->mutex);
        gateway->last_error.assign(message);
    }
    catch(...)
    {
    }
    return status;
}

// URI setters pass INVALID_ARGUMENT as error_status: everything they throw, other than allocation failure, rejects the URI.
template<typename Fn>
nst_gateway_status_t translate(nst_gateway_t *gateway, Fn &&fn, nst_gateway_status_t error_status = NST_GATEWAY_STATUS_RUNTIME_ERROR) noexcept
{
    try
    {
        return fn();
    }
    catch(const std::bad_alloc &)
    {
        return set_error(gateway, NST_GATEWAY_STATUS_OUT_OF_MEMORY, "memory allocation failed");
    }
    catch(const std::invalid_argument &error)
    {
        return set_error(gateway, NST_GATEWAY_STATUS_INVALID_ARGUMENT, error.what());
    }
    catch(const std::exception &error)
    {
        return set_error(gateway, error_status, error.what());
    }
    catch(...)
    {
        return set_error(gateway, NST_GATEWAY_STATUS_UNKNOWN_ERROR, "unknown failure");
    }
}

#ifndef NST_DISABLE_QUIC
nst_gateway_status_t configure_quic_mode(nst_gateway_t *gateway, nst_gateway_quic_mode_t mode)
{
    std::scoped_lock lock(gateway->mutex);
    if(gateway->lifecycle != Lifecycle::CONFIGURING)
        return set_error_locked(gateway, NST_GATEWAY_STATUS_INVALID_STATE, "QUIC mode cannot be changed after start");
    if(!gateway->output_configured)
        return set_error_locked(gateway, NST_GATEWAY_STATUS_INVALID_STATE, "configure the QUIC output URI before its mode");
    if(gateway->config.output.transport != nst::gateway::OutputTransport::QUIC)
        return set_error_locked(gateway, NST_GATEWAY_STATUS_INVALID_ARGUMENT, "QUIC mode cannot be used with a UDP output");
    switch(mode)
    {
    case NST_GATEWAY_QUIC_MODE_STREAM:
        gateway->config.output.quic_mode = nst::gateway::QuicMode::STREAM;
        break;
    case NST_GATEWAY_QUIC_MODE_DATAGRAM:
        gateway->config.output.quic_mode = nst::gateway::QuicMode::DATAGRAM;
        break;
    default:
        return set_error_locked(gateway, NST_GATEWAY_STATUS_INVALID_ARGUMENT, "QUIC mode must be stream or datagram");
    }
    return NST_GATEWAY_STATUS_OK;
}
#endif

nst_gateway_status_t finish(nst_gateway_t *gateway, nst_gateway_status_t status, std::string_view message) noexcept
{
    try
    {
        std::scoped_lock lock(gateway->mutex);
        gateway->lifecycle = Lifecycle::FINISHED;
        gateway->terminal_status = status;
        gateway->wait_in_progress = false;
        gateway->last_error.assign(message);
    }
    catch(...)
    {
    }
    return status;
}

nst_gateway_status_t finish_with_exception(nst_gateway_t *gateway, std::exception_ptr failure) noexcept
{
    try
    {
        std::rethrow_exception(std::move(failure));
    }
    catch(const std::bad_alloc &)
    {
        return finish(gateway, NST_GATEWAY_STATUS_OUT_OF_MEMORY, "memory allocation failed");
    }
    catch(const std::exception &error)
    {
        return finish(gateway, NST_GATEWAY_STATUS_RUNTIME_ERROR, error.what());
    }
    catch(...)
    {
        return finish(gateway, NST_GATEWAY_STATUS_UNKNOWN_ERROR, "unknown failure");
    }
}

}

extern "C" char const *nst_gateway_status_string(nst_gateway_status_t status)
{
    switch(status)
    {
    case NST_GATEWAY_STATUS_OK:
        return "success";
    case NST_GATEWAY_STATUS_INVALID_ARGUMENT:
        return "invalid argument";
    case NST_GATEWAY_STATUS_INVALID_STATE:
        return "invalid state";
    case NST_GATEWAY_STATUS_BUFFER_TOO_SMALL:
        return "buffer too small";
    case NST_GATEWAY_STATUS_OUT_OF_MEMORY:
        return "out of memory";
    case NST_GATEWAY_STATUS_RUNTIME_ERROR:
        return "runtime error";
    case NST_GATEWAY_STATUS_UNKNOWN_ERROR:
        return "unknown error";
    }
    return "invalid status";
}

extern "C" nst_gateway_status_t nst_gateway_create(nst_gateway_t **out_gateway)
{
    if(out_gateway == nullptr)
        return NST_GATEWAY_STATUS_INVALID_ARGUMENT;
    *out_gateway = nullptr;

    try
    {
        auto gateway = std::make_unique<nst_gateway_t>();
        {
            auto &registry = api_call_registry();
            std::scoped_lock lock(registry.mutex);
            registry.live_gateways.insert(gateway.get());
        }
        *out_gateway = gateway.release();
        return NST_GATEWAY_STATUS_OK;
    }
    catch(const std::bad_alloc &)
    {
        return NST_GATEWAY_STATUS_OUT_OF_MEMORY;
    }
    catch(...)
    {
        return NST_GATEWAY_STATUS_UNKNOWN_ERROR;
    }
}

extern "C" void nst_gateway_destroy(nst_gateway_t *gateway)
{
    if(gateway == nullptr)
        return;

    {
        auto &registry = api_call_registry();
        std::scoped_lock lock(registry.mutex);
        if(registry.live_gateways.erase(gateway) == 0)
            return;
        gateway->api_call_state.fetch_or(API_CALL_DESTROYING);
    }

    // Takes ownership after this call wins the destruction gate; the guard is
    // intentionally retained for its destructor.
    // cppcheck-suppress unreadVariable
    std::unique_ptr<nst_gateway_t> owned_gateway(gateway);

    nst::gateway::Runtime *runtime = nullptr;
    {
        std::scoped_lock lock(gateway->mutex);
        runtime = gateway->runtime.get();
        if(runtime != nullptr && gateway->lifecycle != Lifecycle::FINISHED)
            gateway->lifecycle = Lifecycle::STOPPING;
    }
    if(runtime != nullptr)
        runtime->Stop();

    {
        std::unique_lock lock(gateway->api_call_mutex);
        gateway->api_call_condition.wait(lock, [gateway] { return (gateway->api_call_state.load() & API_CALL_COUNT_MASK) == 0; });
    }

    {
        std::scoped_lock lock(gateway->mutex);
        runtime = gateway->runtime.get();
        if(runtime != nullptr && gateway->lifecycle != Lifecycle::FINISHED)
            gateway->lifecycle = Lifecycle::STOPPING;
    }
    if(runtime != nullptr)
    {
        runtime->Stop();
        try
        {
            runtime->Wait();
        }
        catch(...)
        {
        }
    }
}

extern "C" nst_gateway_status_t nst_gateway_set_output_uri(nst_gateway_t *gateway, char const *uri)
{
    if(gateway == nullptr)
        return NST_GATEWAY_STATUS_INVALID_ARGUMENT;
    ApiCallGuard api_call(gateway);
    if(!api_call)
        return NST_GATEWAY_STATUS_INVALID_STATE;
    if(uri == nullptr)
        return set_error(gateway, NST_GATEWAY_STATUS_INVALID_ARGUMENT, "output requires a nonnull URI");

    return translate(
        gateway,
        [gateway, uri]
        {
            nst::network::UriParseResult parsed = nst::network::parse_uri(uri);
            if(!parsed)
                return set_error(gateway, NST_GATEWAY_STATUS_INVALID_ARGUMENT, parsed.message);
#ifndef NST_DISABLE_QUIC
            if(parsed.uri.scheme == "quic")
            {
                std::scoped_lock lock(gateway->mutex);
                if(gateway->lifecycle != Lifecycle::CONFIGURING)
                    return set_error_locked(gateway, NST_GATEWAY_STATUS_INVALID_STATE, "output cannot be changed after start");
                nst::gateway::OutputConfig output = gateway->config.output;
                nst::gateway::apply_quic_output_uri(output, parsed.uri);
                gateway->config.output = std::move(output);
                gateway->output_configured = true;
                return NST_GATEWAY_STATUS_OK;
            }
            if(parsed.uri.scheme != "udp")
                return set_error(gateway, NST_GATEWAY_STATUS_INVALID_ARGUMENT, "output URI scheme must be udp or quic");
#else
            if(parsed.uri.scheme != "udp")
                return set_error(gateway, NST_GATEWAY_STATUS_INVALID_ARGUMENT, "output URI scheme must be udp");
#endif
            // A UDP output only sends, so it neither listens nor takes receive options
            if(parsed.uri.host.empty())
                return set_error(gateway, NST_GATEWAY_STATUS_INVALID_ARGUMENT, "output URI requires a host");
            if(!parsed.uri.query.empty())
                return set_error(gateway, NST_GATEWAY_STATUS_INVALID_ARGUMENT, "UDP output URI does not support query options");

            std::scoped_lock lock(gateway->mutex);
            if(gateway->lifecycle != Lifecycle::CONFIGURING)
                return set_error_locked(gateway, NST_GATEWAY_STATUS_INVALID_STATE, "output cannot be changed after start");
#ifndef NST_DISABLE_QUIC
            if(has_custom_quic_tls_configuration(gateway->config.output.quic_tls))
                return set_error_locked(gateway, NST_GATEWAY_STATUS_INVALID_ARGUMENT, "QUIC TLS configuration cannot be used with a UDP output");
#endif

            gateway->config.output.transport = nst::gateway::OutputTransport::UDP;
            gateway->config.output.role = nst::network::Role::CONNECT;
            gateway->config.output.endpoint = { std::move(parsed.uri.host), parsed.uri.port };
            gateway->output_configured = true;
            return NST_GATEWAY_STATUS_OK;
        },
        NST_GATEWAY_STATUS_INVALID_ARGUMENT);
}

#ifndef NST_DISABLE_QUIC
extern "C" nst_gateway_status_t nst_gateway_set_quic_mode(nst_gateway_t *gateway, nst_gateway_quic_mode_t mode)
{
    if(gateway == nullptr)
        return NST_GATEWAY_STATUS_INVALID_ARGUMENT;
    if(ApiCallGuard api_call(gateway); api_call)
        return translate(gateway, [gateway, mode] { return configure_quic_mode(gateway, mode); });
    return NST_GATEWAY_STATUS_INVALID_STATE;
}
#endif

extern "C" nst_gateway_status_t nst_gateway_set_udp_receive_buffer_size(nst_gateway_t *gateway, uint32_t bytes)
{
    if(gateway == nullptr)
        return NST_GATEWAY_STATUS_INVALID_ARGUMENT;
    if(ApiCallGuard api_call(gateway); api_call)
        return translate(gateway,
            [gateway, bytes]
            {
                std::scoped_lock lock(gateway->mutex);
                if(gateway->lifecycle != Lifecycle::CONFIGURING)
                    return set_error_locked(gateway, NST_GATEWAY_STATUS_INVALID_STATE, "UDP receive buffer size cannot be changed after start");
                if(bytes > std::numeric_limits<int>::max() / 2)
                    return set_error_locked(gateway, NST_GATEWAY_STATUS_INVALID_ARGUMENT, "UDP receive buffer size must not exceed INT_MAX / 2 bytes");
                gateway->config.udp_receive_buffer_size = bytes;
                return NST_GATEWAY_STATUS_OK;
            });
    return NST_GATEWAY_STATUS_INVALID_STATE;
}

extern "C" nst_gateway_status_t nst_gateway_set_system_uuid(nst_gateway_t *gateway, uint8_t const *uuid)
{
    if(gateway == nullptr)
        return NST_GATEWAY_STATUS_INVALID_ARGUMENT;
    if(ApiCallGuard api_call(gateway); api_call)
        return translate(gateway,
            [gateway, uuid]
            {
                std::scoped_lock lock(gateway->mutex);
                if(gateway->lifecycle != Lifecycle::CONFIGURING)
                    return set_error_locked(gateway, NST_GATEWAY_STATUS_INVALID_STATE, "system UUID cannot be changed after start");

                if(uuid == nullptr)
                    gateway->config.system_uuid.reset();
                else
                {
                    std::array<uint8_t, 16> copied{};
                    std::memcpy(copied.data(), uuid, copied.size());
                    gateway->config.system_uuid = copied;
                }
                return NST_GATEWAY_STATUS_OK;
            });
    return NST_GATEWAY_STATUS_INVALID_STATE;
}

#ifndef NST_DISABLE_QUIC
extern "C" nst_gateway_status_t nst_gateway_set_quic_tls(nst_gateway_t *gateway, char const *ca_path, char const *client_certificate_path, char const *client_key_path, char const *server_name)
{
    if(gateway == nullptr)
        return NST_GATEWAY_STATUS_INVALID_ARGUMENT;
    ApiCallGuard api_call(gateway);
    if(!api_call)
        return NST_GATEWAY_STATUS_INVALID_STATE;

    const bool have_certificate = client_certificate_path != nullptr && client_certificate_path[0] != '\0';
    const bool have_key = client_key_path != nullptr && client_key_path[0] != '\0';
    if(have_certificate != have_key)
        return set_error(gateway, NST_GATEWAY_STATUS_INVALID_ARGUMENT, "QUIC client certificate and private key must be provided together");

    return translate(gateway,
        [gateway, ca_path, client_certificate_path, client_key_path, server_name]
        {
            std::scoped_lock lock(gateway->mutex);
            if(gateway->lifecycle != Lifecycle::CONFIGURING)
                return set_error_locked(gateway, NST_GATEWAY_STATUS_INVALID_STATE, "QUIC TLS configuration cannot be changed after start");
            if(!gateway->output_configured)
                return set_error_locked(gateway, NST_GATEWAY_STATUS_INVALID_STATE, "configure the QUIC output URI before its TLS settings");
            if(gateway->config.output.transport != nst::gateway::OutputTransport::QUIC)
                return set_error_locked(gateway, NST_GATEWAY_STATUS_INVALID_ARGUMENT, "QUIC TLS configuration cannot be used with a UDP output");

            nst::gateway::QuicTlsConfig &tls = gateway->config.output.quic_tls;
            tls.ca_path = ca_path == nullptr ? "" : ca_path;
            tls.client_certificate_path = client_certificate_path == nullptr ? "" : client_certificate_path;
            tls.client_key_path = client_key_path == nullptr ? "" : client_key_path;
            tls.server_name = server_name == nullptr ? "" : server_name;
            return NST_GATEWAY_STATUS_OK;
        });
}
#endif


static nst_gateway_status_t add_input_locked(nst_gateway_t *gateway, nst::gateway::InputConfig input)
{
    if(gateway->lifecycle != Lifecycle::CONFIGURING)
        return set_error_locked(gateway, NST_GATEWAY_STATUS_INVALID_STATE, "inputs cannot be changed after start");
    if(const bool duplicate = std::find(gateway->config.inputs.begin(), gateway->config.inputs.end(), input) != gateway->config.inputs.end(); duplicate)
        return set_error_locked(gateway, NST_GATEWAY_STATUS_INVALID_ARGUMENT, "duplicate input endpoint");

    gateway->config.inputs.push_back(std::move(input));
    return NST_GATEWAY_STATUS_OK;
}


extern "C" nst_gateway_status_t nst_gateway_add_input(nst_gateway_t *gateway, char const *host, uint16_t port)
{
    if(gateway == nullptr)
        return NST_GATEWAY_STATUS_INVALID_ARGUMENT;
    ApiCallGuard api_call(gateway);
    if(!api_call)
        return NST_GATEWAY_STATUS_INVALID_STATE;
    if(host == nullptr || port == 0)
        return set_error(gateway, NST_GATEWAY_STATUS_INVALID_ARGUMENT, "input requires a host string and a port between 1 and 65535");

    return translate(gateway,
        [gateway, host, port]
        {
            std::scoped_lock lock(gateway->mutex);
            return add_input_locked(gateway, nst::gateway::InputConfig{
                                                 { host, port },
                                                 nst::gateway::InputTransport::UDP, nst::TcpOptions(), nst::network::Role::LISTEN, nst::UdpOptions()
            });
        });
}


// Every input setting comes from the URI, parsed by its transport; tcp_only keeps nst_gateway_add_tcp_input's contract
static nst_gateway_status_t add_uri_input(nst_gateway_t *gateway, char const *uri, bool tcp_only)
{
    if(gateway == nullptr)
        return NST_GATEWAY_STATUS_INVALID_ARGUMENT;
    ApiCallGuard api_call(gateway);
    if(!api_call)
        return NST_GATEWAY_STATUS_INVALID_STATE;
    if(uri == nullptr)
        return set_error(gateway, NST_GATEWAY_STATUS_INVALID_ARGUMENT, "input requires a nonnull URI");

    return translate(
        gateway,
        [gateway, uri, tcp_only]
        {
            const nst::network::UriParseResult parsed = nst::network::parse_uri(uri);
            if(!parsed)
                return set_error(gateway, NST_GATEWAY_STATUS_INVALID_ARGUMENT, parsed.message);

            nst::gateway::InputConfig input;
            if(parsed.uri.scheme == "tcp")
            {
                nst::TcpEndpoint endpoint = nst::parse_tcp_endpoint(parsed.uri, {});
                input = nst::gateway::InputConfig{ std::move(endpoint.endpoint), nst::gateway::InputTransport::TCP, endpoint.options, endpoint.role, nst::UdpOptions() };
            }
            else if(parsed.uri.scheme == "udp" && !tcp_only)
            {
                nst::UdpEndpoint endpoint = nst::parse_udp_endpoint(parsed.uri);
                // The gateway never sends on an input, so a UDP input that connects would receive nothing
                if(endpoint.role != nst::network::Role::LISTEN)
                    return set_error(gateway, NST_GATEWAY_STATUS_INVALID_ARGUMENT, "gateway UDP inputs support only the listen role; add listen to the URI query");
                input = nst::gateway::InputConfig{ std::move(endpoint.endpoint), nst::gateway::InputTransport::UDP, nst::TcpOptions(), endpoint.role, endpoint.options };
            }
            else
                return set_error(gateway, NST_GATEWAY_STATUS_INVALID_ARGUMENT, tcp_only ? "TCP input URI scheme must be tcp" : "input URI scheme must be udp or tcp");

            std::scoped_lock lock(gateway->mutex);
            return add_input_locked(gateway, std::move(input));
        },
        NST_GATEWAY_STATUS_INVALID_ARGUMENT);
}


extern "C" nst_gateway_status_t nst_gateway_add_input_uri(nst_gateway_t *gateway, char const *uri)
{
    return add_uri_input(gateway, uri, false);
}


extern "C" nst_gateway_status_t nst_gateway_add_tcp_input(nst_gateway_t *gateway, char const *uri)
{
    return add_uri_input(gateway, uri, true);
}

extern "C" nst_gateway_status_t nst_gateway_set_log_callback(nst_gateway_t *gateway, nst_gateway_log_callback_t callback, void *user_data)
{
    if(gateway == nullptr)
        return NST_GATEWAY_STATUS_INVALID_ARGUMENT;
    ApiCallGuard api_call(gateway);
    if(!api_call)
        return NST_GATEWAY_STATUS_INVALID_STATE;

    return translate(gateway,
        [gateway, callback, user_data]
        {
            std::scoped_lock lock(gateway->mutex);
            if(gateway->lifecycle != Lifecycle::CONFIGURING)
                return set_error_locked(gateway, NST_GATEWAY_STATUS_INVALID_STATE, "log callback cannot be changed after start");

            gateway->log_callback = callback;
            gateway->log_user_data = user_data;
            return NST_GATEWAY_STATUS_OK;
        });
}

extern "C" nst_gateway_status_t nst_gateway_start(nst_gateway_t *gateway)
{
    if(gateway == nullptr)
        return NST_GATEWAY_STATUS_INVALID_ARGUMENT;
    ApiCallGuard api_call(gateway);
    if(!api_call)
        return NST_GATEWAY_STATUS_INVALID_STATE;

    nst::gateway::Config config;
    try
    {
        std::scoped_lock lock(gateway->mutex);
        if(gateway->lifecycle != Lifecycle::CONFIGURING)
            return set_error_locked(gateway, NST_GATEWAY_STATUS_INVALID_STATE, "gateway handles may only be started once");
        if(!gateway->output_configured)
            return set_error_locked(gateway, NST_GATEWAY_STATUS_INVALID_STATE, "gateway output has not been configured");
        if(gateway->config.inputs.empty())
            return set_error_locked(gateway, NST_GATEWAY_STATUS_INVALID_STATE, "gateway requires at least one input");

        config = gateway->config;
        if(gateway->log_callback != nullptr)
        {
            const nst_gateway_log_callback_t callback = gateway->log_callback;
            void *const user_data = gateway->log_user_data;
            config.log = [callback, user_data](const std::string &message) { callback(user_data, message.c_str()); };
        }
        gateway->lifecycle = Lifecycle::STARTING;
    }
    catch(...)
    {
        return finish_with_exception(gateway, std::current_exception());
    }

    try
    {
        auto runtime = std::make_unique<nst::gateway::Runtime>(std::move(config));
#ifdef NST_ENABLE_STATISTICS
        runtime->SetStatistics(gateway->statistics);
#endif
        runtime->Start();

        std::scoped_lock lock(gateway->mutex);
        const bool destroying = (gateway->api_call_state.load() & API_CALL_DESTROYING) != 0;
        if(destroying)
            runtime->Stop();
        gateway->runtime = std::move(runtime);
        gateway->lifecycle = destroying ? Lifecycle::STOPPING : Lifecycle::RUNNING;
        return destroying ? NST_GATEWAY_STATUS_INVALID_STATE : NST_GATEWAY_STATUS_OK;
    }
    catch(...)
    {
        return finish_with_exception(gateway, std::current_exception());
    }
}

extern "C" nst_gateway_status_t nst_gateway_stop(nst_gateway_t *gateway)
{
    if(gateway == nullptr)
        return NST_GATEWAY_STATUS_INVALID_ARGUMENT;
    ApiCallGuard api_call(gateway);
    if(!api_call)
        return NST_GATEWAY_STATUS_INVALID_STATE;

    nst::gateway::Runtime *runtime = nullptr;
    const nst_gateway_status_t status = translate(gateway,
        [gateway, &runtime]
        {
            std::scoped_lock lock(gateway->mutex);
            if(gateway->lifecycle == Lifecycle::CONFIGURING || gateway->lifecycle == Lifecycle::STARTING)
                return set_error_locked(gateway, NST_GATEWAY_STATUS_INVALID_STATE, "gateway has not been started");
            if(gateway->lifecycle == Lifecycle::FINISHED)
                return NST_GATEWAY_STATUS_OK;

            gateway->lifecycle = Lifecycle::STOPPING;
            runtime = gateway->runtime.get();
            return NST_GATEWAY_STATUS_OK;
        });
    if(status == NST_GATEWAY_STATUS_OK && runtime != nullptr)
        runtime->Stop();
    return status;
}

extern "C" nst_gateway_status_t nst_gateway_wait(nst_gateway_t *gateway)
{
    if(gateway == nullptr)
        return NST_GATEWAY_STATUS_INVALID_ARGUMENT;
    ApiCallGuard api_call(gateway);
    if(!api_call)
        return NST_GATEWAY_STATUS_INVALID_STATE;

    nst::gateway::Runtime *runtime = nullptr;
    try
    {
        std::scoped_lock lock(gateway->mutex);
        if(gateway->lifecycle == Lifecycle::CONFIGURING || gateway->lifecycle == Lifecycle::STARTING)
            return set_error_locked(gateway, NST_GATEWAY_STATUS_INVALID_STATE, "gateway has not been started");
        if(gateway->lifecycle == Lifecycle::FINISHED)
            return gateway->terminal_status;
        if(gateway->wait_in_progress)
            return set_error_locked(gateway, NST_GATEWAY_STATUS_INVALID_STATE, "another thread is already waiting for the gateway");

        gateway->wait_in_progress = true;
        runtime = gateway->runtime.get();
    }
    catch(...)
    {
        return finish_with_exception(gateway, std::current_exception());
    }

    try
    {
        runtime->Wait();
        std::scoped_lock lock(gateway->mutex);
        gateway->lifecycle = Lifecycle::FINISHED;
        gateway->terminal_status = NST_GATEWAY_STATUS_OK;
        gateway->wait_in_progress = false;
        return NST_GATEWAY_STATUS_OK;
    }
    catch(...)
    {
        return finish_with_exception(gateway, std::current_exception());
    }
}

extern "C" nst_gateway_status_t nst_gateway_dispatch_cached_manifest(nst_gateway_t *gateway)
{
    if(gateway == nullptr)
        return NST_GATEWAY_STATUS_INVALID_ARGUMENT;
    if(ApiCallGuard api_call(gateway); api_call)
    {
        return translate(gateway,
            [gateway]
            {
                nst::gateway::Runtime *runtime = nullptr;
                {
                    std::scoped_lock lock(gateway->mutex);
                    if(gateway->lifecycle != Lifecycle::RUNNING)
                        return set_error_locked(gateway, NST_GATEWAY_STATUS_INVALID_STATE, "cached manifest dispatch requires a running gateway");
                    runtime = gateway->runtime.get();
                }
                runtime->DispatchCachedManifest();
                return NST_GATEWAY_STATUS_OK;
            });
    }
    return NST_GATEWAY_STATUS_INVALID_STATE;
}

extern "C" nst_gateway_status_t nst_gateway_get_last_error(nst_gateway_t const *gateway, char *buffer, size_t buffer_size, size_t *out_required_size)
{
    if(gateway == nullptr)
        return NST_GATEWAY_STATUS_INVALID_ARGUMENT;
    ApiCallGuard api_call(gateway);
    if(!api_call)
        return NST_GATEWAY_STATUS_INVALID_STATE;
    if(out_required_size == nullptr)
        return NST_GATEWAY_STATUS_INVALID_ARGUMENT;

    try
    {
        std::scoped_lock lock(gateway->mutex);
        *out_required_size = gateway->last_error.size() + 1;
        if(buffer == nullptr || buffer_size < *out_required_size)
            return NST_GATEWAY_STATUS_BUFFER_TOO_SMALL;

        std::memcpy(buffer, gateway->last_error.c_str(), *out_required_size);
        return NST_GATEWAY_STATUS_OK;
    }
    catch(const std::bad_alloc &)
    {
        return NST_GATEWAY_STATUS_OUT_OF_MEMORY;
    }
    catch(...)
    {
        return NST_GATEWAY_STATUS_UNKNOWN_ERROR;
    }
}

#ifdef NST_GATEWAY_TESTING
void nst_gateway_test_set_api_entry_hook(std::function<void()> hook)
{
    api_entry_hook() = std::move(hook);
}


extern "C" uint64_t nst_gateway_test_active_api_calls(nst_gateway_t const *gateway)
{
    auto &registry = api_call_registry();
    std::scoped_lock lock(registry.mutex);
    if(registry.live_gateways.count(gateway) == 0)
        return 0;
    return gateway->api_call_state.load() & API_CALL_COUNT_MASK;
}
#endif

#ifdef NST_ENABLE_STATISTICS
extern "C" nst_gateway_status_t nst_gateway_get_statistics_counter(nst_gateway_t const *gateway, StatisticsCounter counter, uint64_t *out_value)
{
    if(gateway == nullptr)
        return NST_GATEWAY_STATUS_INVALID_ARGUMENT;
    if(ApiCallGuard api_call(gateway); api_call)
    {
        if(out_value == nullptr || !nst::Statistics::Valid(counter))
            return NST_GATEWAY_STATUS_INVALID_ARGUMENT;
        *out_value = gateway->statistics.Get(counter);
        return NST_GATEWAY_STATUS_OK;
    }
    return NST_GATEWAY_STATUS_INVALID_STATE;
}

extern "C" nst_gateway_status_t nst_gateway_reset_statistics_counter(nst_gateway_t *gateway, StatisticsCounter counter)
{
    if(gateway == nullptr)
        return NST_GATEWAY_STATUS_INVALID_ARGUMENT;
    if(ApiCallGuard api_call(gateway); api_call)
    {
        if(!nst::Statistics::Valid(counter))
            return set_error(gateway, NST_GATEWAY_STATUS_INVALID_ARGUMENT, "invalid statistics counter");
        gateway->statistics.Reset(counter);
        return NST_GATEWAY_STATUS_OK;
    }
    return NST_GATEWAY_STATUS_INVALID_STATE;
}

extern "C" nst_gateway_status_t nst_gateway_reset_statistics(nst_gateway_t *gateway)
{
    if(gateway == nullptr)
        return NST_GATEWAY_STATUS_INVALID_ARGUMENT;
    if(ApiCallGuard api_call(gateway); api_call)
    {
        gateway->statistics.Reset();
        return NST_GATEWAY_STATUS_OK;
    }
    return NST_GATEWAY_STATUS_INVALID_STATE;
}
#endif
