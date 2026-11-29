// SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include "network_transport_tcp.h"
#include <algorithm>
#include <array>
#include <cerrno>
#include <charconv>
#include <cstring>
#include <fcntl.h>
#include <fmt/format.h>
#include <limits>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <stdexcept>
#include <string_view>
#include <system_error>
#include <unistd.h>
#include <utility>
#include "nst_defs.h"
#include "stream_record_parser.h"
#include "throw_error.h"



namespace nst
{

constexpr size_t MAX_READS_PER_WAKE = 16;
constexpr size_t MAX_ACCEPTS_PER_POLL = 64;
constexpr auto ACCEPT_RETRY_DELAY = std::chrono::milliseconds(20);
constexpr uint64_t MAX_TIMEOUT_MS = std::numeric_limits<int>::max();
// Linux limits for TCP_KEEPIDLE/TCP_KEEPINTVL and TCP_KEEPCNT.
constexpr uint64_t MAX_KEEPALIVE_SECONDS = 32767;
constexpr uint64_t MAX_KEEPALIVE_COUNT = 127;

constexpr std::array<std::string_view, 8> SHARED_KEYS{ "nodelay", "keepalive", "keepalive_idle_s", "keepalive_interval_s", "keepalive_count", "user_timeout_ms", "send_timeout_ms",
    "handshake_timeout_ms" };
constexpr std::array<std::string_view, 3> CONNECT_KEYS{ "connect_timeout_ms", "reconnect_min_ms", "reconnect_max_ms" };
constexpr std::array<std::string_view, 2> LISTEN_KEYS{ "max_clients", "when_full" };

template<size_t N>
static bool contains(const std::array<std::string_view, N> &keys, std::string_view key)
{
    return std::find(keys.begin(), keys.end(), key) != keys.end();
}


static std::invalid_argument option_error(std::string_view key, std::string_view problem)
{
    return std::invalid_argument("invalid TCP URI option '" + std::string(key) + "': " + std::string(problem));
}


static uint64_t parse_number(std::string_view key, std::string_view text, uint64_t minimum, uint64_t maximum)
{
    uint64_t value = 0;
    if(const auto result = std::from_chars(text.data(), text.data() + text.size(), value, 10);
        text.empty() || result.ec != std::errc() || result.ptr != text.data() + text.size() || value < minimum || value > maximum)
        throw option_error(key, "expected a decimal number between " + std::to_string(minimum) + " and " + std::to_string(maximum));
    return value;
}


static std::chrono::milliseconds parse_milliseconds(std::string_view key, std::string_view text)
{
    return std::chrono::milliseconds(parse_number(key, text, 1, MAX_TIMEOUT_MS));
}


static bool parse_flag(std::string_view key, std::string_view text)
{
    if(text == "0")
        return false;
    if(text == "1")
        return true;
    throw option_error(key, "expected 0 or 1");
}


static void apply_option(TcpOptions &options, std::string_view key, std::string_view value)
{
    if(key == "nodelay")
        options.no_delay = parse_flag(key, value);
    else if(key == "keepalive")
        options.keepalive = parse_flag(key, value);
    else if(key == "keepalive_idle_s")
        options.keepalive_idle = std::chrono::seconds(parse_number(key, value, 1, MAX_KEEPALIVE_SECONDS));
    else if(key == "keepalive_interval_s")
        options.keepalive_interval = std::chrono::seconds(parse_number(key, value, 1, MAX_KEEPALIVE_SECONDS));
    else if(key == "keepalive_count")
        options.keepalive_count = static_cast<int>(parse_number(key, value, 1, MAX_KEEPALIVE_COUNT));
    else if(key == "user_timeout_ms")
        options.user_timeout = parse_milliseconds(key, value);
    else if(key == "send_timeout_ms")
        options.send_timeout = parse_milliseconds(key, value);
    else if(key == "handshake_timeout_ms")
        options.handshake_timeout = parse_milliseconds(key, value);
    else if(key == "connect_timeout_ms")
        options.connect_timeout = parse_milliseconds(key, value);
    else if(key == "reconnect_min_ms")
        options.reconnect_min = parse_milliseconds(key, value);
    else if(key == "reconnect_max_ms")
        options.reconnect_max = parse_milliseconds(key, value);
    else if(key == "max_clients")
        options.max_clients = static_cast<size_t>(parse_number(key, value, 1, std::numeric_limits<uint32_t>::max()));
    else if(key == "when_full" && value == "reject")
        options.when_full = TcpWhenFull::REJECT;
    else if(key == "when_full" && value == "replace_oldest")
        options.when_full = TcpWhenFull::REPLACE_OLDEST;
    else
        throw option_error(key, "expected reject or replace_oldest");
}


static int poll_timeout(std::chrono::milliseconds timeout)
{
    return static_cast<int>(std::clamp<int64_t>(timeout.count(), 0, std::numeric_limits<int>::max()));
}


static void set_option(int socket_fd, int level, int option, int value, const char *name)
{
    if(setsockopt(socket_fd, level, option, &value, sizeof(value)) < 0)
        throw std::system_error(errno, std::generic_category(), std::string("failed to set ") + name);
}


static void configure_connection(int socket_fd, const TcpOptions &options)
{
    set_option(socket_fd, IPPROTO_TCP, TCP_NODELAY, options.no_delay ? 1 : 0, "TCP_NODELAY");
    set_option(socket_fd, SOL_SOCKET, SO_KEEPALIVE, options.keepalive ? 1 : 0, "SO_KEEPALIVE");
    if(options.keepalive)
    {
        set_option(socket_fd, IPPROTO_TCP, TCP_KEEPIDLE, static_cast<int>(options.keepalive_idle.count()), "TCP_KEEPIDLE");
        set_option(socket_fd, IPPROTO_TCP, TCP_KEEPINTVL, static_cast<int>(options.keepalive_interval.count()), "TCP_KEEPINTVL");
        set_option(socket_fd, IPPROTO_TCP, TCP_KEEPCNT, options.keepalive_count, "TCP_KEEPCNT");
    }
    set_option(socket_fd, IPPROTO_TCP, TCP_USER_TIMEOUT, static_cast<int>(options.user_timeout.count()), "TCP_USER_TIMEOUT");
}


// Connecting to a free local port in the ephemeral range can pick that port as
// the source and connect the socket to itself instead of a listener.
static bool is_self_connection(int socket_fd)
{
    sockaddr_storage local{};
    sockaddr_storage peer{};
    socklen_t local_length = sizeof(local);
    socklen_t peer_length = sizeof(peer);
    return getsockname(socket_fd, static_cast<sockaddr *>(static_cast<void *>(&local)), &local_length) == 0
        && getpeername(socket_fd, static_cast<sockaddr *>(static_cast<void *>(&peer)), &peer_length) == 0 && local_length == peer_length && std::memcmp(&local, &peer, local_length) == 0;
}


TcpEndpoint parse_tcp_endpoint(const network::Uri &uri, const TcpOptions &defaults)
{
    if(uri.scheme != "tcp")
        throw std::invalid_argument("TCP endpoint URI scheme must be tcp");

    TcpEndpoint result{
        network::Role::CONNECT, network::Endpoint{ uri.host, uri.port },
         defaults
    };
    std::vector<std::string_view> seen;
    for(const std::string_view option : network::split_query(uri.query))
    {
        if(option.empty())
            throw std::invalid_argument("TCP URI query contains an empty option");

        const size_t separator = option.find('=');
        const std::string_view key = option.substr(0, separator);
        if(key != "listen" && !contains(SHARED_KEYS, key) && !contains(CONNECT_KEYS, key) && !contains(LISTEN_KEYS, key))
            throw std::invalid_argument("unknown TCP URI option '" + std::string(key) + "'");
        if(std::find(seen.begin(), seen.end(), key) != seen.end())
            throw option_error(key, "specified more than once");
        seen.push_back(key);

        if(key == "listen")
        {
            if(separator != std::string_view::npos)
                throw option_error(key, "takes no value");
            result.role = network::Role::LISTEN;
        }
        else if(separator == std::string_view::npos)
            throw option_error(key, "requires a value");
        else
            apply_option(result.options, key, option.substr(separator + 1));
    }

    for(const std::string_view key : seen)
    {
        if(result.role == network::Role::LISTEN && contains(CONNECT_KEYS, key))
            throw option_error(key, "applies only to the connect role");
        if(result.role == network::Role::CONNECT && contains(LISTEN_KEYS, key))
            throw option_error(key, "applies only to the listen role; add listen");
    }
    if(result.role == network::Role::CONNECT && result.endpoint.host.empty())
        throw std::invalid_argument("TCP connect URI requires a host; add listen to accept connections on all interfaces");
    if(result.options.reconnect_min > result.options.reconnect_max)
        throw option_error("reconnect_min_ms", "must not exceed reconnect_max_ms");
    return result;
}

static ContainerHeader container_header()
{
    ContainerHeader header{};
    std::memcpy(header.identifier, NST_CONTAINER_ID.data(), NST_CONTAINER_ID.size());
    header.container_version = CONTAINER_VERSION;
    return header;
}


class NetworkTransportTCP::Connection
{
public:
    Connection(uint64_t id, network::FileDescriptor socket, std::string description, std::chrono::steady_clock::time_point handshake_deadline)
        : _id(id)
        , _socket(std::move(socket))
        , _description(std::move(description))
        , _handshakeDeadline(handshake_deadline)
    {
    }

    uint64_t Id() const
    {
        return _id;
    }

    int Socket() const
    {
        return _socket.Get();
    }

    const std::string &Description() const
    {
        return _description;
    }

    /// True once the peer's container header arrived; senders read it from other threads.
    bool Established() const
    {
        return _established.load();
    }

    std::chrono::steady_clock::time_point HandshakeDeadline() const
    {
        return _handshakeDeadline;
    }

    // Reads the peer's container header, then payload records. Returns false when the connection must be closed.
    bool Read(NetworkTransportTCP &transport)
    {
        for(size_t reads = 0; reads < MAX_READS_PER_WAKE; ++reads)
        {
            if(transport._stopRequested.load())
                return true;
            const ssize_t count = recv(_socket.Get(), transport._received.data(), transport._received.size(), 0);
            if(count == 0)
            {
                if(const char *error = _parser.Finish(); error != nullptr && transport._handlers.log)
                    transport._handlers.log("TCP " + _description + " " + error);
                return false;
            }
            if(count < 0)
            {
                const int error_number = errno;
                if(error_number == EINTR)
                    continue;
                if(error_number == EAGAIN || error_number == EWOULDBLOCK)
                    return true;
                if(transport._handlers.log)
                    transport._handlers.log("TCP " + _description + " peer read failed: " + network::error_message(error_number));
                return false;
            }

            const char *error = _parser.Append(
                transport._received.data(), static_cast<size_t>(count),
                [this, &transport]
                {
            // Each accepted connection header starts one TCP container, including reconnects.
#ifdef NST_ENABLE_STATISTICS
                    if(transport._statistics != nullptr)
                        transport._statistics->Add(NST_STATISTICS_TOTAL_DATAGRAMS);
#endif
                    _established.store(true);
                    transport.Establish(_id);
                },
                [this, &transport](uint32_t iana_id, uint32_t payload_type_id, const uint8_t *data, uint16_t size)
                {
                    if(!transport._handlers.receive)
                        return;
                    NetworkPeer peer;
                    peer.connection = _id;
                    transport._handlers.receive(peer, iana_id, payload_type_id, data, size);
                });
            if(error != nullptr)
            {
                if(transport._handlers.log)
                    transport._handlers.log("TCP " + _description + " " + error);
                return false;
            }
        }
        return true;
    }

    bool Send(const uint8_t *data, size_t size, std::chrono::milliseconds timeout, int &error)
    {
        const auto deadline = std::chrono::steady_clock::now() + timeout;
        std::scoped_lock lock(_sendMutex);
        if(SendAll(data, size, deadline, error))
            return true;
        // A partially written payload would desynchronize the stream; the I/O thread reaps it.
        Shutdown();
        return false;
    }

    void Shutdown() const
    {
        shutdown(_socket.Get(), SHUT_RDWR);
    }

private:
    bool SendAll(const uint8_t *data, size_t size, std::chrono::steady_clock::time_point deadline, int &error) const
    {
        while(size > 0)
        {
            const ssize_t sent = send(_socket.Get(), data, size, MSG_NOSIGNAL);
            if(sent > 0)
            {
                data += sent;
                size -= static_cast<size_t>(sent);
                continue;
            }
            if(sent < 0 && errno == EINTR)
                continue;
            if(sent < 0 && errno != EAGAIN && errno != EWOULDBLOCK)
            {
                error = errno;
                return false;
            }

            const auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - std::chrono::steady_clock::now());
            if(remaining.count() <= 0)
            {
                error = ETIMEDOUT;
                return false;
            }
            pollfd descriptor{ _socket.Get(), POLLOUT, 0 };
            if(poll(&descriptor, 1, poll_timeout(remaining)) < 0 && errno != EINTR)
            {
                error = errno;
                return false;
            }
        }
        return true;
    }

    const uint64_t _id;
    const network::FileDescriptor _socket;
    const std::string _description;
    const std::chrono::steady_clock::time_point _handshakeDeadline;
    std::mutex _sendMutex;
    std::atomic<bool> _established = false;
    StreamRecordParser _parser; ///< the peer's direction; only the I/O thread reads it
};

NetworkTransportTCP::NetworkTransportTCP(TcpEndpoint endpoint, NetworkHandlers handlers)
    : _endpoint(std::move(endpoint))
    , _handlers(std::move(handlers))
    , _description(network::format_endpoint(_endpoint.endpoint.host, _endpoint.endpoint.port))
    , _backoff(_endpoint.options.reconnect_min)
{
    std::array<int, 2> descriptors{};
    if(pipe2(descriptors.data(), O_CLOEXEC) < 0)
        throw std::system_error(errno, std::generic_category(), "failed to create TCP stop pipe");
    _stopRead = network::FileDescriptor(descriptors[0]);
    _stopWrite = network::FileDescriptor(descriptors[1]);

    if(_endpoint.role != network::Role::LISTEN)
        return;

    _listeners = network::bind_endpoint(_endpoint.endpoint, SOCK_STREAM, "TCP", _handlers.log);
    for(const network::BoundSocket &listener : _listeners)
    {
        std::string description = network::format_endpoint(listener.endpoint.host, listener.endpoint.port);
        if(listen(listener.socket.Get(), SOMAXCONN) < 0)
            throw std::system_error(errno, std::generic_category(), "failed to listen on TCP " + description);
        if(fcntl(listener.socket.Get(), F_SETFL, O_NONBLOCK) < 0)
            throw std::system_error(errno, std::generic_category(), "failed to configure TCP " + description);
        _listenerDescriptions.push_back(std::move(description));
    }
}


NetworkTransportTCP::~NetworkTransportTCP()
{
    NetworkTransportTCP::Stop();
    NetworkTransportTCP::Join();
}


void NetworkTransportTCP::Start()
{
    if(_thread.joinable())
        throw std::system_error(EALREADY, std::generic_category(), "TCP transport has already been started");
    _thread = std::thread([this] { Run(); });
}


void NetworkTransportTCP::Stop()
{
    if(_stopRequested.exchange(true))
        return;

    const uint8_t marker = 1;
    ssize_t written = -1;
    do
    {
        written = write(_stopWrite.Get(), &marker, sizeof(marker));
    } while(written < 0 && errno == EINTR);

    std::scoped_lock lock(_connectionsMutex);
    for(const auto &[id, connection] : _connections)
        connection->Shutdown();
}


void NetworkTransportTCP::Join()
{
    if(_thread.joinable() && _thread.get_id() != std::this_thread::get_id())
        _thread.join();
}


uint64_t NetworkTransportTCP::GetPacketSize() const
{
    return _packetSize;
}


void NetworkTransportTCP::SetPacketSize(uint64_t packet_size)
{
    _packetSize = packet_size;
}


bool NetworkTransportTCP::SendContainer(const NetworkPeer *peer, const uint8_t *data, uint64_t size)
{
    ValidateSend();
    // Every connection started with its container header, so only the payload records follow.
    const uint8_t *records = data + sizeof(ContainerHeader);
    const uint64_t records_size = size - sizeof(ContainerHeader);
    std::vector<ConnectionPointer> targets;
    {
        std::scoped_lock lock(_connectionsMutex);
        for(const auto &[id, connection] : _connections)
        {
            if(connection->Established() && (peer == nullptr || peer->connection == id))
                targets.push_back(connection);
        }
    }

    int error = 0;
    if(peer != nullptr)
        return !targets.empty() && targets.front()->Send(records, records_size, _endpoint.options.send_timeout, error);
    if(targets.empty())
        throw std::system_error(ENOTCONN, std::generic_category(), "TCP " + _description + " has no connected peer");

    size_t delivered = 0;
    for(const ConnectionPointer &target : targets)
        delivered += target->Send(records, records_size, _endpoint.options.send_timeout, error) ? 1 : 0;
    if(delivered == 0)
        throw std::system_error(error, std::generic_category(), "TCP " + _description + " send failed");
    return true;
}


void NetworkTransportTCP::ValidateSend()
{
    std::scoped_lock lock(_failureMutex);
    if(_failure)
        std::rethrow_exception(_failure);
}


std::vector<network::BoundAddress> NetworkTransportTCP::Bound() const
{
    std::vector<network::BoundAddress> bound;
    for(const network::BoundSocket &listener : _listeners)
        bound.push_back(network::BoundAddress{ listener.endpoint, listener.address_family });
    return bound;
}


void NetworkTransportTCP::Run()
{
    std::exception_ptr failure;
    try
    {
        RunLoop();
    }
    catch(...) // NOSONAR cpp:S2738: caller callbacks may throw any type; exceptions must not escape the I/O thread.
    {
        failure = std::current_exception();
        std::scoped_lock lock(_failureMutex);
        _failure = failure;
    }

    // Close peers when the I/O thread ends so they observe the shutdown promptly.
    std::map<uint64_t, ConnectionPointer> closed;
    {
        std::scoped_lock lock(_connectionsMutex);
        closed.swap(_connections);
    }
    for(const auto &[id, connection] : closed)
        connection->Shutdown();
    if(_handlers.connection)
    {
        for(const auto &[id, connection] : closed)
        {
            if(!connection->Established())
                continue;
            NetworkPeer peer;
            peer.connection = id;
            try
            {
                _handlers.connection(peer, false);
            }
            catch(...) // NOSONAR cpp:S2738: disconnect callback failures must not prevent remaining peer notifications.
            {
                if(!failure)
                    failure = std::current_exception();
            }
        }
    }
    if(failure)
    {
        {
            std::scoped_lock lock(_failureMutex);
            _failure = failure;
        }
        try
        {
            if(_handlers.failure)
                _handlers.failure(failure);
        }
        catch(...) // NOSONAR cpp:S2738, cpp:S2486: a failed terminal notification cannot escape the I/O thread.
        {
            // The original failure remains available to Send after all sockets have been shut down.
        }
    }
}


void NetworkTransportTCP::RunLoop()
{
    // Only this thread mutates _connections, so it reads the map without the lock;
    // senders on other threads copy entries under the lock.
    std::vector<pollfd> descriptors;
    std::vector<Connection *> polled;
    for(;;)
    {
        if(_stopRequested.load())
            return;
        // A peer that failed the handshake is retried after a backoff, like an unreachable one.
        if(_endpoint.role == network::Role::CONNECT && _connections.empty() && (std::exchange(_handshakeFailed, false) || !Connect()))
        {
            if(Wait(_backoff))
                return;
            _backoff = std::min(_backoff * 2, _endpoint.options.reconnect_max);
            continue;
        }
        const int timeout = ExpireHandshakes();
        if(_endpoint.role == network::Role::CONNECT && _connections.empty())
            continue;

        descriptors.clear();
        polled.clear();
        descriptors.push_back({ _stopRead.Get(), POLLIN, 0 });
        for(const network::BoundSocket &listener : _listeners)
            descriptors.push_back({ listener.socket.Get(), POLLIN, 0 });
        for(const auto &[id, peer] : _connections)
        {
            polled.push_back(peer.get());
            descriptors.push_back({ peer->Socket(), POLLIN, 0 });
        }

        if(poll(descriptors.data(), descriptors.size(), timeout) < 0)
        {
            if(errno == EINTR)
                continue;
            throw std::system_error(errno, std::generic_category(), "wait failed on TCP " + _description);
        }
        if(descriptors[0].revents != 0 || _stopRequested.load())
            return;

        const size_t first_connection = 1 + _listeners.size();
        for(size_t index = 0; index < polled.size(); ++index)
        {
            const short events = descriptors[first_connection + index].revents;
            if(events == 0)
                continue;
            if((events & POLLIN) == 0 || !polled[index]->Read(*this))
                RemoveConnection(polled[index]->Id());
        }

        for(size_t index = 0; index < _listeners.size(); ++index)
        {
            const short events = descriptors[1 + index].revents;
            if((events & POLLIN) != 0)
                Accept(index);
            else if(events != 0)
                throw std::system_error(EIO, std::generic_category(), "TCP socket became unusable on " + _listenerDescriptions[index]);
        }
    }
}


bool NetworkTransportTCP::Connect()
{
    const TcpOptions &options = _endpoint.options;
    std::string resolve_error;
    const network::AddressInfo addresses = network::resolve(_endpoint.endpoint, SOCK_STREAM, false, resolve_error);
    if(!addresses)
    {
        // The peer's name may become resolvable later; retry like any unreachable peer.
        if(_handlers.log)
            _handlers.log("TCP " + resolve_error + "; retrying in " + std::to_string(_backoff.count()) + " ms");
        return false;
    }

    int last_error = EHOSTUNREACH;
    for(const addrinfo *candidate = addresses.get(); candidate != nullptr; candidate = candidate->ai_next)
    {
        network::FileDescriptor socket_fd(socket(candidate->ai_family, candidate->ai_socktype | SOCK_NONBLOCK | SOCK_CLOEXEC, candidate->ai_protocol));
        if(!socket_fd)
        {
            last_error = errno;
            continue;
        }

        if(connect(socket_fd.Get(), candidate->ai_addr, candidate->ai_addrlen) < 0)
        {
            if(errno != EINPROGRESS && errno != EINTR)
            {
                last_error = errno;
                continue;
            }

            const auto deadline = std::chrono::steady_clock::now() + options.connect_timeout;
            std::array<pollfd, 2> descriptors{
                pollfd{ socket_fd.Get(), POLLOUT, 0 },
                pollfd{ _stopRead.Get(), POLLIN,  0 },
            };
            int status = 0;
            do
            {
                const auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - std::chrono::steady_clock::now());
                status = poll(descriptors.data(), descriptors.size(), poll_timeout(remaining));
            } while(status < 0 && errno == EINTR);
            if(status < 0)
                throw std::system_error(errno, std::generic_category(), "wait failed on TCP " + _description);
            if(descriptors[1].revents != 0)
                return false;
            if(status == 0)
            {
                last_error = ETIMEDOUT;
                continue;
            }

            int socket_error = 0;
            if(socklen_t length = sizeof(socket_error); getsockopt(socket_fd.Get(), SOL_SOCKET, SO_ERROR, &socket_error, &length) < 0)
                socket_error = errno;
            if(socket_error != 0)
            {
                last_error = socket_error;
                continue;
            }
        }
        if(is_self_connection(socket_fd.Get()))
        {
            last_error = ECONNREFUSED;
            continue;
        }

        configure_connection(socket_fd.Get(), options);
        AddConnection(std::move(socket_fd), _description);
        if(_handlers.log)
            _handlers.log("TCP " + _description + " connected");
        return true;
    }

    if(_handlers.log)
        _handlers.log("TCP " + _description + " connect failed: " + network::error_message(last_error) + "; retrying in " + std::to_string(_backoff.count()) + " ms");
    return false;
}


void NetworkTransportTCP::Accept(size_t listener_index)
{
    const TcpOptions &options = _endpoint.options;
    const int listener = _listeners[listener_index].socket.Get();
    const std::string &description = _listenerDescriptions[listener_index];
    for(size_t accepted_count = 0; accepted_count < MAX_ACCEPTS_PER_POLL && !_stopRequested.load(); ++accepted_count)
    {
        network::FileDescriptor accepted(accept4(listener, nullptr, nullptr, SOCK_NONBLOCK | SOCK_CLOEXEC));
        if(!accepted)
        {
            const int error_number = errno;
            if(error_number == EINTR || error_number == ECONNABORTED)
                continue;
            if(error_number == EMFILE || error_number == ENFILE || error_number == ENOBUFS || error_number == ENOMEM)
            {
                if(_handlers.log)
                    _handlers.log("TCP " + description + " could not accept client: " + network::error_message(error_number));
                std::this_thread::sleep_for(ACCEPT_RETRY_DELAY);
            }
            else if(error_number != EAGAIN && error_number != EWOULDBLOCK)
                throw std::system_error(error_number, std::generic_category(), "accept failed on TCP " + description);
            return;
        }

        if(_connections.size() >= options.max_clients)
        {
            if(options.when_full == TcpWhenFull::REJECT)
                continue;
            RemoveConnection(_connections.begin()->first);
        }

        configure_connection(accepted.Get(), options);
        AddConnection(std::move(accepted), description);
    }
}


void NetworkTransportTCP::AddConnection(network::FileDescriptor socket, std::string description)
{
    auto connection = std::make_shared<Connection>(_nextConnectionId++, std::move(socket), std::move(description), std::chrono::steady_clock::now() + _endpoint.options.handshake_timeout);
    const ContainerHeader header = container_header();
    if(int error = 0; !connection->Send(static_cast<const uint8_t *>(static_cast<const void *>(&header)), sizeof(header), _endpoint.options.send_timeout, error))
    {
        if(_handlers.log)
            _handlers.log("TCP " + connection->Description() + " could not send the NST container header: " + network::error_message(error));
        _handshakeFailed = _endpoint.role == network::Role::CONNECT;
        return;
    }
    std::scoped_lock lock(_connectionsMutex);
    if(!_stopRequested.load())
        _connections.try_emplace(connection->Id(), std::move(connection));
}


void NetworkTransportTCP::Establish(uint64_t id)
{
    if(_endpoint.role == network::Role::CONNECT)
        _backoff = _endpoint.options.reconnect_min;
    if(_handlers.connection)
    {
        NetworkPeer peer;
        peer.connection = id;
        _handlers.connection(peer, true);
    }
}


// Closes connections whose peer sent no container header in time; returns the poll timeout until the next deadline.
int NetworkTransportTCP::ExpireHandshakes()
{
    const auto now = std::chrono::steady_clock::now();
    auto next = std::chrono::steady_clock::time_point::max();
    std::vector<uint64_t> expired;
    for(const auto &[id, connection] : _connections)
    {
        if(connection->Established())
            continue;
        if(connection->HandshakeDeadline() <= now)
            expired.push_back(id);
        else
            next = std::min(next, connection->HandshakeDeadline());
    }
    for(const uint64_t id : expired)
    {
        if(_handlers.log)
            _handlers.log("TCP " + _connections.at(id)->Description() + " peer sent no NST container header within " + std::to_string(_endpoint.options.handshake_timeout.count()) + " ms");
        RemoveConnection(id);
    }
    if(next == std::chrono::steady_clock::time_point::max())
        return -1;
    return poll_timeout(std::chrono::ceil<std::chrono::milliseconds>(next - now));
}


void NetworkTransportTCP::RemoveConnection(uint64_t id)
{
    ConnectionPointer removed;
    {
        std::scoped_lock lock(_connectionsMutex);
        const auto found = _connections.find(id);
        if(found == _connections.end())
            return;
        removed = std::move(found->second);
        _connections.erase(found);
    }
    // A concurrent sender may still hold the connection; make its peer see the close now.
    removed->Shutdown();
    if(!removed->Established())
    {
        _handshakeFailed = _endpoint.role == network::Role::CONNECT;
        return;
    }
    if(_handlers.connection)
    {
        NetworkPeer peer;
        peer.connection = id;
        _handlers.connection(peer, false);
    }
}


bool NetworkTransportTCP::Wait(std::chrono::milliseconds timeout) const
{
    pollfd descriptor{ _stopRead.Get(), POLLIN, 0 };
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    for(;;)
    {
        const auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - std::chrono::steady_clock::now());
        if(const int status = poll(&descriptor, 1, poll_timeout(remaining)); status >= 0)
            return status > 0;
        if(errno != EINTR)
            throw std::system_error(errno, std::generic_category(), "wait failed on TCP " + _description);
    }
}

}
