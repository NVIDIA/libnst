// SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>
#include "network_transport.h"
#include "socket.h"
#include "uri.h"



namespace nst
{

/// What a listener does with a new peer when it already holds max_clients.
enum class TcpWhenFull
{
    REJECT,
    REPLACE_OLDEST,
};

/// TCP transport settings. Every field maps to a tcp:// URI query key.
struct TcpOptions
{
    size_t max_clients = 256; ///< listen role
    TcpWhenFull when_full = TcpWhenFull::REJECT;
    bool no_delay = true;
    bool keepalive = true;
    std::chrono::seconds keepalive_idle = std::chrono::seconds(10);
    std::chrono::seconds keepalive_interval = std::chrono::seconds(5);
    int keepalive_count = 3;
    std::chrono::milliseconds user_timeout = std::chrono::milliseconds(20000);     ///< TCP_USER_TIMEOUT for unacknowledged data
    std::chrono::milliseconds send_timeout = std::chrono::milliseconds(5000);
    std::chrono::milliseconds handshake_timeout = std::chrono::milliseconds(5000); ///< wait for the peer's container header
    std::chrono::milliseconds connect_timeout = std::chrono::milliseconds(5000);   ///< connect role
    std::chrono::milliseconds reconnect_min = std::chrono::milliseconds(100);      ///< connect role
    std::chrono::milliseconds reconnect_max = std::chrono::milliseconds(10000);    ///< connect role
};

struct TcpEndpoint
{
    network::Role role = network::Role::CONNECT;
    network::Endpoint endpoint;
    TcpOptions options;
};

/**
 * Builds a TCP endpoint from a parsed tcp:// URI.
 * The bare `listen` query flag selects the listen role; other keys override `defaults`.
 * An empty host means all interfaces and is valid only for the listen role.
 * @throws std::invalid_argument naming the offending key or component
 */
TcpEndpoint parse_tcp_endpoint(const network::Uri &uri, const TcpOptions &defaults);

/**
 * @class NetworkTransportTCP
 * @brief Carries one NST container per connection and direction
 * @details Each side first sends a container header, then only payload records. A peer whose
 *          header is wrong or missing after handshake_timeout is closed; the connect role then
 *          reconnects with exponential backoff, as it does for an unreachable peer. Only peers
 *          that completed the handshake are reported connected and receive dispatches; while
 *          none is, DispatchPayloads throws and the dispatch failure policy applies. The listen
 *          role binds at construction and accepts up to max_clients peers. One I/O thread
 *          accepts or connects and reads payloads, which carry their connection as
 *          NetworkPeer::connection. Dispatches may come from any thread.
 */
class NetworkTransportTCP : public NetworkTransport
{
public:
    NetworkTransportTCP(TcpEndpoint endpoint, NetworkHandlers handlers);
    ~NetworkTransportTCP() override;

    NetworkTransportTCP(const NetworkTransportTCP &) = delete;
    NetworkTransportTCP &operator=(const NetworkTransportTCP &) = delete;
    NetworkTransportTCP(NetworkTransportTCP &&) = delete;
    NetworkTransportTCP &operator=(NetworkTransportTCP &&) = delete;

    uint64_t GetPacketSize() const override;
    void SetPacketSize(uint64_t packet_size) override;

    void Start() override;
    /// Requests shutdown and disconnects peers without waiting for a running callback.
    void Stop() override;
    void Join() override;
    std::vector<network::BoundAddress> Bound() const override;

protected:
    /// Writes the payload records to one peer, or to every connected peer; a peer whose send fails is disconnected.
    /// @return false when peer is gone or its send failed
    /// @throws std::system_error when peer is null and no peer received the payloads
    bool SendContainer(const NetworkPeer *peer, const uint8_t *data, uint64_t size) override;

private:
    class Connection;
    using ConnectionPointer = std::shared_ptr<Connection>;

    void Run();
    void RunLoop();
    void ValidateSend();
    bool Connect();
    void Accept(size_t listener_index);
    void AddConnection(network::FileDescriptor socket, std::string description);
    void Establish(uint64_t id);
    int ExpireHandshakes();
    void RemoveConnection(uint64_t id);
    bool Wait(std::chrono::milliseconds timeout) const;

    // same default as UDP, so callers size their dispatches the same way on either transport
    static constexpr uint64_t DEFAULT_PACKET_SIZE = 1472;
    static constexpr size_t RECEIVE_CHUNK_SIZE = 64 * 1024;

    const TcpEndpoint _endpoint;
    const NetworkHandlers _handlers;
    const std::string _description;
    uint64_t _packetSize = DEFAULT_PACKET_SIZE;
    std::vector<network::BoundSocket> _listeners;
    std::vector<std::string> _listenerDescriptions;
    network::FileDescriptor _stopRead;
    network::FileDescriptor _stopWrite;
    std::atomic<bool> _stopRequested = false;
    std::chrono::milliseconds _backoff;
    bool _handshakeFailed = false; ///< connect role: back off before reconnecting
    std::mutex _failureMutex;
    std::exception_ptr _failure;
    mutable std::mutex _connectionsMutex;
    std::map<uint64_t, ConnectionPointer> _connections;
    uint64_t _nextConnectionId = 1;
    std::vector<uint8_t> _received = std::vector<uint8_t>(RECEIVE_CHUNK_SIZE); ///< the I/O thread's read buffer, parsed per connection
    std::thread _thread;
};

}
