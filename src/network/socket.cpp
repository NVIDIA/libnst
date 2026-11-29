// SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include "socket.h"
#include <algorithm>
#include <array>
#include <cerrno>
#include <charconv>
#include <chrono>
#include <limits>
#include <netinet/in.h>
#include <system_error>
#include <thread>
#include <unistd.h>
#include <utility>
#include "uri.h"

namespace nst::network
{

constexpr size_t BIND_ATTEMPTS = 51;
constexpr auto BIND_RETRY_DELAY = std::chrono::milliseconds(20);

static bool is_unsupported_family_error(int error_number)
{
    return error_number == EAFNOSUPPORT || error_number == EPROTONOSUPPORT || error_number == ESOCKTNOSUPPORT;
}


FileDescriptor::FileDescriptor(int value)
    : _value(value)
{
}


FileDescriptor::~FileDescriptor()
{
    if(_value >= 0)
        close(_value);
}


FileDescriptor::FileDescriptor(FileDescriptor &&other) noexcept
    : _value(std::exchange(other._value, -1))
{
}


FileDescriptor &FileDescriptor::operator=(FileDescriptor &&other) noexcept
{
    if(this == &other)
        return *this;

    if(_value >= 0)
        close(_value);
    _value = std::exchange(other._value, -1);
    return *this;
}


int FileDescriptor::Get() const
{
    return _value;
}


FileDescriptor::operator bool() const
{
    return _value >= 0;
}


std::string error_message(int error_number)
{
    return std::error_code(error_number, std::generic_category()).message();
}


std::string family_name(int family)
{
    switch(family)
    {
    case AF_INET:
        return "IPv4";
    case AF_INET6:
        return "IPv6";
    default:
        return "address family " + std::to_string(family);
    }
}


Endpoint numeric_endpoint(const sockaddr *address, socklen_t length)
{
    std::array<char, NI_MAXHOST> host{};
    std::array<char, NI_MAXSERV> service{};
    if(const int status = getnameinfo(address, length, host.data(), host.size(), service.data(), service.size(), NI_NUMERICHOST | NI_NUMERICSERV); status != 0)
        throw AddressError("failed to format socket endpoint: " + std::string(gai_strerror(status)));

    const std::string_view text(service.data());
    uint16_t port = 0;
    if(const auto result = std::from_chars(text.data(), text.data() + text.size(), port, 10); result.ec != std::errc() || result.ptr != text.data() + text.size())
        throw AddressError("failed to parse resolved socket port");

    return Endpoint{ host.data(), port };
}


Endpoint socket_endpoint(int socket_fd)
{
    sockaddr_storage address{};
    socklen_t length = sizeof(address);
    auto *socket_address = static_cast<sockaddr *>(static_cast<void *>(&address));
    if(getsockname(socket_fd, socket_address, &length) < 0)
        throw std::system_error(errno, std::generic_category(), "getsockname failed");
    return numeric_endpoint(socket_address, length);
}


AddressInfo resolve(const Endpoint &endpoint, int socket_type, bool passive, std::string &error)
{
    addrinfo hints{};
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = socket_type;
    hints.ai_flags = passive ? AI_PASSIVE : 0;

    addrinfo *raw = nullptr;
    const char *host = endpoint.host.empty() ? nullptr : endpoint.host.c_str();
    const std::string service = std::to_string(endpoint.port);
    if(const int status = getaddrinfo(host, service.c_str(), &hints, &raw); status != 0)
    {
        error = "failed to resolve " + format_endpoint(endpoint.host, endpoint.port) + ": " + gai_strerror(status);
        return AddressInfo(nullptr, &freeaddrinfo);
    }

    return AddressInfo(raw, &freeaddrinfo);
}


std::vector<BoundSocket> bind_endpoint(const Endpoint &endpoint, int socket_type, std::string_view name, const LogCallback &log)
{
    const std::string description = format_endpoint(endpoint.host, endpoint.port);
    const std::string kind(name);
    std::string resolve_error;
    const AddressInfo addresses = resolve(endpoint, socket_type, true, resolve_error);
    if(!addresses)
        throw AddressError(resolve_error);
    std::vector<BoundSocket> bound;
    std::vector<Endpoint> seen;

    for(const addrinfo *candidate = addresses.get(); candidate != nullptr; candidate = candidate->ai_next)
    {
        Endpoint resolved = numeric_endpoint(candidate->ai_addr, candidate->ai_addrlen);
        if(std::find(seen.begin(), seen.end(), resolved) != seen.end())
            continue;
        seen.push_back(std::move(resolved));

        FileDescriptor candidate_socket(socket(candidate->ai_family, candidate->ai_socktype | SOCK_CLOEXEC, candidate->ai_protocol));
        if(!candidate_socket)
        {
            const int error_number = errno;
            if(is_unsupported_family_error(error_number))
            {
                if(log)
                    log("skipping unavailable " + family_name(candidate->ai_family) + " " + kind + " for " + description + ": " + error_message(error_number));
                continue;
            }
            throw std::system_error(error_number, std::generic_category(), "failed to create " + kind + " socket for " + description);
        }

        if(candidate->ai_family == AF_INET6)
        {
            const int enabled = 1;
            if(setsockopt(candidate_socket.Get(), IPPROTO_IPV6, IPV6_V6ONLY, &enabled, sizeof(enabled)) < 0)
            {
                const int error_number = errno;
                if(is_unsupported_family_error(error_number))
                {
                    if(log)
                        log("skipping unavailable IPv6 " + kind + " for " + description + ": " + error_message(error_number));
                    continue;
                }
                throw std::system_error(error_number, std::generic_category(), "failed to configure IPv6 " + kind + " " + description);
            }
        }

        if(socket_type == SOCK_STREAM)
        {
            const int enabled = 1;
            if(setsockopt(candidate_socket.Get(), SOL_SOCKET, SO_REUSEADDR, &enabled, sizeof(enabled)) < 0)
                throw std::system_error(errno, std::generic_category(), "failed to configure " + kind + " " + description);
        }

        for(size_t attempt = 0; attempt < BIND_ATTEMPTS; ++attempt)
        {
            if(bind(candidate_socket.Get(), candidate->ai_addr, candidate->ai_addrlen) == 0)
                break;

            if(const int bind_error = errno; bind_error != EADDRINUSE || attempt + 1 == BIND_ATTEMPTS)
                throw std::system_error(bind_error, std::generic_category(), "failed to bind " + kind + " " + description);
            if(attempt == 0 && log)
                log(kind + " " + description + " bind is busy; retrying");
            std::this_thread::sleep_for(BIND_RETRY_DELAY);
        }

        Endpoint bound_endpoint = socket_endpoint(candidate_socket.Get());
        bound.push_back(BoundSocket{ std::move(candidate_socket), std::move(bound_endpoint), candidate->ai_family });
    }

    if(bound.empty())
        throw std::system_error(EAFNOSUPPORT, std::generic_category(), "no usable address family for " + kind + " " + description);
    return bound;
}

}
