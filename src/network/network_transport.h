// SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include <cstddef>
#include <cstdint>
#include <exception>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <sys/socket.h>
#include <vector>
#include "socket.h"
#ifdef NST_ENABLE_STATISTICS
#include "statistics.h"
#endif



namespace nst
{

/**
 * @brief Sender of a received message; pass it back to NetworkTransport::Send to reply
 */
struct NetworkPeer
{
    uint64_t connection = 0;    ///< connection id for connection-oriented transports, 0 otherwise
    sockaddr_storage address{}; ///< source address for datagram transports
    socklen_t address_length = 0;
    size_t socket_index = 0;    ///< bound socket that delivered the message; one thread per index, never concurrent
};

/**
 * @brief Callbacks a transport invokes from its I/O threads
 */
struct NetworkHandlers
{
    /// One received payload; data is valid during the call and has no alignment guarantee
    std::function<void(const NetworkPeer &, uint32_t iana_id, uint32_t payload_type_id, const uint8_t *data, uint16_t size)> receive;
    /// Datagram transports only, optional: the payload records of one received container in a single call, in
    /// place of one receive call per payload. The records are well formed; data is valid during the call
    std::function<void(const NetworkPeer &, const uint8_t *records, size_t size)> container;
    std::function<void(const NetworkPeer &, bool connected)> connection; ///< connection-oriented transports only
    std::function<void(std::exception_ptr)> failure;                     ///< an I/O thread stopped on a fatal error
    std::function<void(const std::string &)> log;                        ///< optional diagnostics
};

/**
 * @class NetworkTransport
 * @brief Interface every network protocol implements to send and receive NST payloads
 * @details Implementations connect to a remote or listen on a local endpoint, deliver each
 *          received payload with its sender, and reply to a sender. Callers buffer payloads
 *          with AddPayload() and send them with DispatchPayloads(); each implementation decides
 *          how the buffered container goes on the wire.
 */
class NetworkTransport
{
public:
    /**
     * @brief Factory method to create appropriate NetworkTransport instance
     * @param uri URI string specifying the transport type and connection details
     * @param handlers callbacks for received packets, connections, failures, and diagnostics
     * @return Owning pointer to a concrete, not yet started NetworkTransport implementation
     * @details URI format examples: "udp://hostname:port", "udp://:port?listen",
     *          "tcp://hostname:port", "tcp://:port?listen", "tcp://hostname:port?keepalive_idle_s=10",
     *          "quic://hostname:port", "quic://:port?listen".
     *          Options are documented with parse_tcp_endpoint, parse_quic_endpoint, and NetworkTransportUDP.
     *          QUIC TLS material is carried in the quic:// query (percent-encoded ca, cert, key, server_name).
     *          quic:// exists only when libnst is built with NST_ENABLE_QUIC; otherwise it is an
     *          unsupported protocol.
     */
    static std::unique_ptr<NetworkTransport> Create(const std::string &uri, NetworkHandlers handlers = {});

    /**
     * @brief Virtual destructor for proper cleanup of derived classes
     */
    virtual ~NetworkTransport() = default;

    /**
     * @brief Get current maximum packet size
     * @return Maximum size in bytes of one dispatch, counted as one NST container
     */
    virtual uint64_t GetPacketSize() const = 0;

    /**
     * @brief Sets the maximum packet size
     * @param packet_size Maximum size in bytes of one dispatch, counted as one NST container
     */
    virtual void SetPacketSize(uint64_t packet_size) = 0;

    /**
     * @brief Buffer one payload for the next DispatchPayloads()
     * @details A dispatch counts against GetPacketSize() as one NST container: the container
     *          header plus a payload header and the data for each payload. AddPayload() and
     *          DispatchPayloads() are separate calls; callers that share a transport across
     *          threads serialize their sequences.
     * @return false, buffering nothing, when the payload does not fit next to the buffered ones
     * @throws std::invalid_argument when size is 0, or iana_id is reserved (see ReservedIanaId)
     */
    virtual bool AddPayload(uint32_t iana_id, uint32_t payload_type_id, const uint8_t *data, uint16_t size);

    /**
     * @brief True for IANA ids whose wire bytes begin with the container identifier
     * @details On a stream, four bytes at a record boundary that begin with the identifier are a
     *          repeated container header, so no payload may use such an id on any transport.
     */
    static bool ReservedIanaId(uint32_t iana_id);

    /// Drops every buffered payload. A rejected batch must not leave a partial container.
    void ClearPayloads();

    /**
     * @brief Send and clear every buffered payload
     * @param peer Sender of a received payload to reply to; nullptr sends to the remote of the
     *        connect role, or to every connected TCP peer
     * @return false when peer is no longer connected; true otherwise, including when nothing is buffered
     * @throws std::runtime_error when the send fails or no peer is connected; the buffer is cleared regardless
     */
    virtual bool DispatchPayloads(const NetworkPeer *peer = nullptr);

    /// Starts the transport's I/O threads, if it has any.
    virtual void Start()
    {
        // Transports without I/O threads need no startup.
    }

    /// Asks the I/O threads to stop without waiting for them.
    virtual void Stop()
    {
        // Transports without I/O threads have nothing to stop.
    }

    /// Waits for the I/O threads to finish.
    virtual void Join()
    {
        // Transports without I/O threads have nothing to wait for.
    }

    /// Bound local addresses of a listening transport.
    virtual std::vector<network::BoundAddress> Bound() const
    {
        return {};
    }

#ifdef NST_ENABLE_STATISTICS
    // Bind before starting or dispatching; the owner must outlive this transport.
    void SetStatistics(Statistics &statistics)
    {
        _statistics = &statistics;
    }
#endif

protected:
    /// A container header followed by nonempty, unreserved payload records that end exactly at the datagram end.
    static bool IsContainer(const uint8_t *data, size_t size);

    /// Sends one NST container: the container header followed by at least one payload record.
    /// @return false when peer is no longer connected
    virtual bool SendContainer(const NetworkPeer *peer, const uint8_t *data, uint64_t size) = 0;

#ifdef NST_ENABLE_STATISTICS
    void AddStatisticsCounter(StatisticsCounter counter)
    {
        if(_statistics != nullptr)
            _statistics->Add(counter);
    }
#endif

private:
    std::mutex _payloadMutex;
    std::vector<uint8_t> _container; ///< empty, or the container header followed by buffered payload records

#ifdef NST_ENABLE_STATISTICS
    Statistics *_statistics = nullptr;
#endif
};

}
