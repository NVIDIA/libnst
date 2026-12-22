// SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include "network_transport_udp.h"
#include <array>
#include <cerrno>
#include <charconv>
#include <cstring>
#include <fcntl.h>
#include <fmt/format.h>
#include <limits>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/ip6.h>
#include <netinet/udp.h>
#include <poll.h>
#include <stdexcept>
#include <string_view>
#include <system_error>
#include <unistd.h>
#include <utility>
#include "nst_defs.h"
#include "throw_error.h"



namespace nst
{

// Maximum UDP payload: max UDP datagram - IPv6 header - UDP header
constexpr uint64_t MAX_UDP_PAYLOAD = std::numeric_limits<uint16_t>::max() - sizeof(ip6_hdr) - sizeof(udphdr);
// Receive buffers hold the largest datagram any address family delivers.
constexpr size_t MAX_RECEIVED_DATAGRAM = std::numeric_limits<uint16_t>::max();
constexpr uint32_t MAX_RECEIVE_BUFFER_SIZE = std::numeric_limits<int>::max() / 2;


static void request_receive_buffer(int socket_fd, uint32_t bytes, const std::string &subject)
{
    const auto requested_size = static_cast<int>(bytes);
    const std::string description = subject + " (requested " + std::to_string(requested_size) + " bytes)";
    if(setsockopt(socket_fd, SOL_SOCKET, SO_RCVBUF, &requested_size, sizeof(requested_size)) < 0)
        throw std::system_error(errno, std::generic_category(), "failed to set " + description);

    int reported_size = 0;
    if(socklen_t size = sizeof(reported_size); getsockopt(socket_fd, SOL_SOCKET, SO_RCVBUF, &reported_size, &size) < 0)
        throw std::system_error(errno, std::generic_category(), "failed to query " + description);

    // Linux reports twice the accepted request to include bookkeeping.
    if(reported_size / 2 < requested_size)
        throw std::system_error(ENOBUFS, std::generic_category(),
            description + ": Linux reported " + std::to_string(reported_size) + " bytes, expected at least " + std::to_string(requested_size * 2) + "; check net.core.rmem_max");
}


UdpEndpoint parse_udp_endpoint(const network::Uri &uri)
{
    if(uri.scheme != "udp")
        throw_error("UDP endpoint URI scheme must be udp");

    UdpEndpoint result{
        network::Role::CONNECT, network::Endpoint{ uri.host, uri.port },
         UdpOptions()
    };
    bool have_receive_buffer_size = false;
    for(const std::string_view option : network::split_query(uri.query))
    {
        const size_t separator = option.find('=');
        const std::string_view key = option.substr(0, separator);
        if(key == "listen" && separator == std::string_view::npos && result.role == network::Role::CONNECT)
            result.role = network::Role::LISTEN;
        else if(key == "receive_buffer_size" && separator != std::string_view::npos && !have_receive_buffer_size)
        {
            const std::string_view value = option.substr(separator + 1);
            uint32_t size = 0;
            if(const auto parsed = std::from_chars(value.data(), value.data() + value.size(), size, 10);
                value.empty() || parsed.ec != std::errc() || parsed.ptr != value.data() + value.size() || size == 0 || size > MAX_RECEIVE_BUFFER_SIZE)
                throw_error("invalid UDP URI option 'receive_buffer_size': expected a decimal number between 1 and {}", MAX_RECEIVE_BUFFER_SIZE);
            result.options.receive_buffer_size = size;
            have_receive_buffer_size = true;
        }
        else
            throw_error("invalid UDP URI option '{}'", option);
    }
    if(result.role == network::Role::CONNECT && result.endpoint.host.empty())
        throw_error("udp endpoint URI requires a host; add listen to receive on all interfaces");
    return result;
}


NetworkTransportUDP::NetworkTransportUDP(UdpEndpoint endpoint, NetworkHandlers handlers)
    : _endpoint(std::move(endpoint))
    , _handlers(std::move(handlers))
{
    const network::Endpoint &address = _endpoint.endpoint;
    if(_endpoint.role == network::Role::LISTEN)
    {
        for(network::BoundSocket &bound : network::bind_endpoint(address, SOCK_DGRAM, "UDP", _handlers.log))
        {
            std::string description = network::format_endpoint(bound.endpoint.host, bound.endpoint.port);
            _sockets.push_back(Socket{
                std::move(bound.socket), network::BoundAddress{ std::move(bound.endpoint), bound.address_family },
                 std::move(description), std::vector<uint8_t>()
            });
        }
    }
    else
    {
        if(address.host.empty())
            throw_error("failed to resolve address: UDP connect endpoint requires a host");
        std::string resolve_error;
        const network::AddressInfo addresses = network::resolve(address, SOCK_DGRAM, false, resolve_error);
        if(!addresses)
            throw_error("failed to resolve address: {}", resolve_error);

        for(const addrinfo *candidate = addresses.get(); candidate != nullptr && _sockets.empty(); candidate = candidate->ai_next)
        {
            network::FileDescriptor socket_fd(socket(candidate->ai_family, candidate->ai_socktype | SOCK_CLOEXEC, candidate->ai_protocol));
            if(!socket_fd)
                continue;
            std::memcpy(&_remote, candidate->ai_addr, candidate->ai_addrlen);
            _remoteLength = candidate->ai_addrlen;
            _sockets.push_back(Socket{ std::move(socket_fd), network::BoundAddress(), network::format_endpoint(address.host, address.port), std::vector<uint8_t>() });
        }
        if(_sockets.empty())
            throw_error("failed to create socket (host: {}, port: {})", address.host, address.port);
    }

    if(_endpoint.options.receive_buffer_size != 0)
    {
        for(const Socket &socket : _sockets)
            request_receive_buffer(socket.socket.Get(), _endpoint.options.receive_buffer_size, "UDP receive buffer for " + socket.description);
    }

    // Only transports with I/O threads need a stop pipe; a Stop() before Start() still wakes them.
    if(_endpoint.role == network::Role::LISTEN || _handlers.receive || _handlers.container)
    {
        std::array<int, 2> descriptors{};
        if(pipe2(descriptors.data(), O_CLOEXEC) < 0)
            throw std::system_error(errno, std::generic_category(), "failed to create UDP stop pipe");
        _stopRead = network::FileDescriptor(descriptors[0]);
        _stopWrite = network::FileDescriptor(descriptors[1]);
    }
}


NetworkTransportUDP::~NetworkTransportUDP()
{
    NetworkTransportUDP::Stop();
    NetworkTransportUDP::Join();
}


uint64_t NetworkTransportUDP::GetPacketSize() const
{
    return _packetSize;
}


void NetworkTransportUDP::SetPacketSize(uint64_t packet_size)
{
    if(packet_size > MAX_UDP_PAYLOAD)
        throw_error("packet size {} exceeds maximum UDP payload size {}", packet_size, MAX_UDP_PAYLOAD);

    _packetSize = packet_size;
}


bool NetworkTransportUDP::SendContainer(const NetworkPeer *peer, const uint8_t *data, uint64_t size)
{
    if(peer != nullptr)
    {
        const auto *address = static_cast<const sockaddr *>(static_cast<const void *>(&peer->address));
        return sendto(_sockets.at(peer->socket_index).socket.Get(), data, size, 0, address, peer->address_length) == static_cast<ssize_t>(size);
    }
    if(_endpoint.role == network::Role::LISTEN)
        throw std::system_error(ENOTCONN, std::generic_category(), "UDP listener has no remote; reply with DispatchPayloads(&peer)");

    const auto *remote = static_cast<const sockaddr *>(static_cast<const void *>(&_remote));
    const auto bytes_sent = sendto(_sockets.front().socket.Get(), data, size, 0, remote, _remoteLength);
    if(bytes_sent == -1)
        throw std::system_error(errno, std::generic_category(), "failed to send data");
    if(static_cast<uint64_t>(bytes_sent) != size)
        throw std::system_error(EIO, std::generic_category(), fmt::format("incomplete send (expected: {}, sent: {})", size, bytes_sent));
    return true;
}


void NetworkTransportUDP::Start()
{
    if(!_threads.empty())
        throw std::system_error(EALREADY, std::generic_category(), "UDP transport has already been started");
    if(!_stopRead)
        return;
    for(size_t index = 0; index < _sockets.size(); ++index)
        _threads.emplace_back([this, index] { Run(index); });
}


void NetworkTransportUDP::Stop()
{
    if(_stopRequested.exchange(true) || !_stopWrite)
        return;

    const uint8_t marker = 1;
    ssize_t written = -1;
    do
    {
        written = write(_stopWrite.Get(), &marker, sizeof(marker));
    } while(written < 0 && errno == EINTR);
}


void NetworkTransportUDP::Join()
{
    for(std::thread &thread : _threads)
    {
        if(thread.joinable() && thread.get_id() != std::this_thread::get_id())
            thread.join();
    }
}


std::vector<network::BoundAddress> NetworkTransportUDP::Bound() const
{
    std::vector<network::BoundAddress> bound;
    if(_endpoint.role == network::Role::LISTEN)
    {
        for(const Socket &socket : _sockets)
            bound.push_back(socket.bound);
    }
    return bound;
}


void NetworkTransportUDP::ReceiveOne(size_t socket_index)
{
    Socket &socket = _sockets.at(socket_index);
    if(socket.buffer.empty())
        socket.buffer.resize(MAX_RECEIVED_DATAGRAM);
    uint8_t *data = socket.buffer.data();

    NetworkPeer peer;
    peer.socket_index = socket_index;
    ssize_t received = -1;
    for(;;)
    {
        peer.address_length = sizeof(peer.address);
        received = recvfrom(socket.socket.Get(), data, MAX_RECEIVED_DATAGRAM, 0, static_cast<sockaddr *>(static_cast<void *>(&peer.address)), &peer.address_length);
        if(received >= 0)
            break;

        if(const int error_number = errno; error_number != EINTR)
            throw std::system_error(error_number, std::generic_category(), "receive failed on UDP " + socket.description);
        if(_stopRequested.load())
            return;
        if(_handlers.log)
            _handlers.log("receive interrupted on UDP " + socket.description + "; resuming");
    }

    // Count every received UDP datagram, including zero-length and rejected containers.
#ifdef NST_ENABLE_STATISTICS
    AddStatisticsCounter(NST_STATISTICS_TOTAL_DATAGRAMS);
#endif
    const auto size = static_cast<size_t>(received);
    if(!IsContainer(data, size))
    {
#ifdef NST_ENABLE_STATISTICS
        AddStatisticsCounter(NST_STATISTICS_INVALID_DATAGRAMS);
#endif
        if(_handlers.log)
            _handlers.log("UDP " + socket.description + " dropped a datagram that is not a NST container");
        return;
    }
    if(_handlers.container)
    {
        _handlers.container(peer, data + sizeof(ContainerHeader), size - sizeof(ContainerHeader));
        return;
    }
    if(!_handlers.receive)
        return;
    for(size_t cursor = sizeof(ContainerHeader); cursor < size;)
    {
        PayloadHeader header{};
        std::memcpy(&header, data + cursor, sizeof(header));
        cursor += sizeof(header);
        _handlers.receive(peer, header.iana_id, header.payload_type_id, data + cursor, header.payload_size);
        cursor += header.payload_size;
    }
}


void NetworkTransportUDP::Run(size_t socket_index)
{
    try
    {
        RunLoop(socket_index);
    }
    catch(...) // NOSONAR cpp:S2738: handlers may throw any type; exceptions must not escape the I/O thread.
    {
        const std::exception_ptr failure = std::current_exception();
        try
        {
            if(_handlers.failure)
                _handlers.failure(failure);
        }
        catch(...) // NOSONAR cpp:S2738, cpp:S2486: a failed terminal notification cannot escape the I/O thread.
        {
            // The original receive failure has already been passed to the handler.
        }
    }
}


void NetworkTransportUDP::RunLoop(size_t socket_index)
{
    const Socket &socket = _sockets[socket_index];
    for(;;)
    {
        std::array<pollfd, 2> descriptors{
            pollfd{ socket.socket.Get(), POLLIN, 0 },
            pollfd{ _stopRead.Get(),     POLLIN, 0 },
        };
        if(poll(descriptors.data(), descriptors.size(), -1) < 0)
        {
            if(const int error_number = errno; error_number != EINTR)
                throw std::system_error(error_number, std::generic_category(), "wait failed on UDP " + socket.description);
            if(_handlers.log)
                _handlers.log("UDP " + socket.description + " wait interrupted; resuming");
            continue;
        }

        if(descriptors[1].revents != 0 || _stopRequested.load())
            return;
        if((descriptors[0].revents & POLLIN) != 0)
            ReceiveOne(socket_index);
        else if(descriptors[0].revents != 0)
            throw std::system_error(EIO, std::generic_category(), "UDP socket became unusable on " + socket.description);
    }
}

}
