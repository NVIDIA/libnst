// SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <netdb.h>
#include <stdexcept>
#include <string>
#include <string_view>
#include <sys/socket.h>
#include <vector>

namespace nst::network
{

using LogCallback = std::function<void(const std::string &)>;
using AddressInfo = std::unique_ptr<addrinfo, decltype(&freeaddrinfo)>;

class AddressError : public std::runtime_error
{
public:
    using std::runtime_error::runtime_error;
};

class FileDescriptor
{
public:
    FileDescriptor() = default;
    explicit FileDescriptor(int value);
    ~FileDescriptor();

    FileDescriptor(const FileDescriptor &) = delete;
    FileDescriptor &operator=(const FileDescriptor &) = delete;
    FileDescriptor(FileDescriptor &&other) noexcept;
    FileDescriptor &operator=(FileDescriptor &&other) noexcept;

    int Get() const;
    explicit operator bool() const;

private:
    int _value = -1;
};

struct Endpoint
{
    std::string host;
    uint16_t port = 0;

    friend bool operator==(const Endpoint &lhs, const Endpoint &rhs)
    {
        return lhs.host == rhs.host && lhs.port == rhs.port;
    }
};

/// Who establishes a connection-oriented transport, or whether a datagram one binds.
enum class Role
{
    CONNECT,
    LISTEN,
};

struct BoundSocket
{
    FileDescriptor socket;
    Endpoint endpoint;
    int address_family = 0;
};

/// A bound socket's address without the socket, for reporting.
struct BoundAddress
{
    Endpoint endpoint;
    int address_family = 0;
};

std::string error_message(int error_number);
std::string family_name(int family);
Endpoint numeric_endpoint(const sockaddr *address, socklen_t length);
Endpoint socket_endpoint(int socket_fd);

// An empty host resolves wildcard addresses when passive is set. Returns an
// empty AddressInfo and sets error when the name cannot be resolved.
AddressInfo resolve(const Endpoint &endpoint, int socket_type, bool passive, std::string &error);

// Binds every usable resolved address once, skipping unavailable address
// families and retrying a busy port briefly. Stream sockets reuse TIME_WAIT
// addresses so a restarted listener can rebind immediately. `name` prefixes
// diagnostics, for example "input".
std::vector<BoundSocket> bind_endpoint(const Endpoint &endpoint, int socket_type, std::string_view name, const LogCallback &log);

}
