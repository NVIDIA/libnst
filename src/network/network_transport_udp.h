// SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <string>
#include <sys/socket.h>
#include <thread>
#include <vector>
#include "network_transport.h"
#include "socket.h"
#include "uri.h"



namespace nst
{

struct UdpOptions
{
    uint32_t receive_buffer_size = 0; ///< SO_RCVBUF request per listening socket; 0 keeps the system default
};

struct UdpEndpoint
{
    network::Role role = network::Role::CONNECT;
    network::Endpoint endpoint;
    UdpOptions options;
};

/**
 * @brief Builds a UDP endpoint from a parsed udp:// URI
 * @details udp://host:port sends to a remote; udp://[host]:port?listen binds every resolved
 *          local address (an empty host means all interfaces). The only option key is
 *          receive_buffer_size (1..INT_MAX/2 bytes).
 */
UdpEndpoint parse_udp_endpoint(const network::Uri &uri);

/**
 * @class NetworkTransportUDP
 * @brief Sends and receives one NST container per datagram
 * @details The connect role sends to its remote and, once started with a receive handler,
 *          delivers payloads of datagrams that arrive on its socket. The listen role runs one
 *          blocking worker per bound socket; replies go back through DispatchPayloads(&peer).
 *          A malformed datagram is dropped whole.
 */
class NetworkTransportUDP : public NetworkTransport
{
public:
    NetworkTransportUDP(UdpEndpoint endpoint, NetworkHandlers handlers);
    ~NetworkTransportUDP() override;

    NetworkTransportUDP(const NetworkTransportUDP &) = delete;
    NetworkTransportUDP &operator=(const NetworkTransportUDP &) = delete;
    NetworkTransportUDP(NetworkTransportUDP &&) = delete;
    NetworkTransportUDP &operator=(NetworkTransportUDP &&) = delete;

    uint64_t GetPacketSize() const override;
    void SetPacketSize(uint64_t packet_size) override;
    void Start() override;
    void Stop() override;
    void Join() override;
    std::vector<network::BoundAddress> Bound() const override;

    /// Blocks for one datagram on a socket and delivers its payloads to the receive handler.
    void ReceiveOne(size_t socket_index);

protected:
    bool SendContainer(const NetworkPeer *peer, const uint8_t *data, uint64_t size) override;

private:
    struct Socket
    {
        network::FileDescriptor socket;
        network::BoundAddress bound;
        std::string description;
        std::vector<uint8_t> buffer;
    };

    void Run(size_t socket_index);
    void RunLoop(size_t socket_index);

    // theoretical maximum packet size is 65535 - 20 (IP header) - 8 (UDP header): 65507
    // ethernet MTU optimized value is 1500 (common MTU) - 20 (IP header) - 8 (UDP header): 1472
    // conservative cross-network size: 576 (PPP/VPN MTU) - 40 (PPPoE/VPN/tunneling encapsulation) - 20 (IP header) - 8 (UDP header): 508
    // IPv6 is similar except IP header is 40 bytes vs IPv4's 20 bytes
    static constexpr uint64_t DEFAULT_PACKET_SIZE = 1472;

    const UdpEndpoint _endpoint;
    const NetworkHandlers _handlers;
    uint64_t _packetSize = DEFAULT_PACKET_SIZE;
    std::vector<Socket> _sockets; ///< listen role: bound sockets; connect role: the sending socket
    sockaddr_storage _remote{};
    socklen_t _remoteLength = 0;
    network::FileDescriptor _stopRead;
    network::FileDescriptor _stopWrite;
    std::atomic<bool> _stopRequested = false;
    std::vector<std::thread> _threads;
};

}
