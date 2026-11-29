// SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include <array>
#include <cstring>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <utility>
#include "network_transport_quic.h"
#include "nst_defs.h"
#include "output.h"

namespace nst::gateway
{

namespace
{

// A stream takes any payload; datagrams are bounded by MaxSendLength
constexpr uint64_t STREAM_PACKET_SIZE = std::numeric_limits<uint32_t>::max();
constexpr uint64_t DATAGRAM_PACKET_SIZE = std::numeric_limits<uint16_t>::max();
constexpr size_t FRAMING_SIZE = sizeof(ContainerHeader) + sizeof(PayloadHeader);

QuicEndpoint quic_endpoint(const OutputConfig &config)
{
    return QuicEndpoint{
        network::Role::CONNECT, config.endpoint, nst::QuicTlsConfig{ config.quic_tls.ca_path, config.quic_tls.client_certificate_path, config.quic_tls.client_key_path, config.quic_tls.server_name },
        config.quic_mode == QuicMode::STREAM
    };
}

// Forwards each payload through the QUIC transport, which owns the connection and framing
class QuicOutput final : public Output
{
public:
    QuicOutput(const OutputConfig &config, OutputDebugCallback debug, OutputFailureCallback failure, OutputRequestCallback request, OutputReadyCallback ready)
        : _stream(config.quic_mode == QuicMode::STREAM)
        , _debug(std::move(debug))
        , _onRequest(std::move(request))
        , _onReady(std::move(ready))
        , _transport(quic_endpoint(config), Handlers(std::move(failure)))
    {
        _transport.SetPacketSize(_stream ? STREAM_PACKET_SIZE : DATAGRAM_PACKET_SIZE);
    }

    void Start() override
    {
        _transport.Start();
    }

    SendResult Send(uint32_t iana_id, uint32_t payload_type_id, const uint8_t *data, uint16_t size, const std::string &input_description) override
    {
        // One add-and-dispatch sequence at a time on the shared transport buffer
        std::scoped_lock lock(_mutex);
        if(!_peer)
        {
#ifdef NST_ENABLE_STATISTICS
            RecordRejected(size);
#endif
            Debug("dropped " + std::to_string(size) + "-byte payload from input " + input_description + " because QUIC output is unavailable");
            return SendResult::FAILED;
        }
        if(!_transport.AddPayload(iana_id, payload_type_id, data, size))
        {
#ifdef NST_ENABLE_STATISTICS
            RecordRejected(size);
#endif
            Debug("dropped " + std::to_string(size) + "-byte payload from input " + input_description + " because QUIC MaxSendLength is " + std::to_string(_transport.GetPacketSize()));
            return SendResult::TOO_LARGE;
        }
        if(_transport.DispatchPayloads(&*_peer))
            return SendResult::SENT;
        Debug("dropped " + std::to_string(size) + "-byte payload from input " + input_description + " because the QUIC send failed");
        return SendResult::FAILED;
    }

#ifdef NST_ENABLE_STATISTICS
    void SetStatistics(Statistics &statistics) override
    {
        Output::SetStatistics(statistics);
        _transport.SetStatistics(statistics);
    }
#endif

    size_t MaxPayloadSize() override
    {
        std::scoped_lock lock(_mutex);
        if(!_peer)
            return 0;
        if(_stream)
            return std::numeric_limits<uint16_t>::max();
        const uint64_t packet_size = _transport.GetPacketSize();
        return packet_size > FRAMING_SIZE ? packet_size - FRAMING_SIZE : 0;
    }

    void Stop() noexcept override
    {
        _transport.Stop();
    }

    void Wait() override
    {
        _transport.Join();
    }

private:
    NetworkHandlers Handlers(OutputFailureCallback failure)
    {
        NetworkHandlers handlers;
        handlers.receive = [this](const NetworkPeer &, uint32_t iana_id, uint32_t payload_type_id, const uint8_t *data, uint16_t size) { Receive(iana_id, payload_type_id, data, size); };
        handlers.connection = [this](const NetworkPeer &peer, bool connected) { Connection(peer, connected); };
        handlers.failure = std::move(failure);
        handlers.log = _debug;
        return handlers;
    }

    void Connection(const NetworkPeer &peer, bool connected)
    {
        {
            std::scoped_lock lock(_mutex);
            if(connected)
                _peer = peer;
            else if(_peer && _peer->connection == peer.connection)
                _peer.reset();
        }
        // Outside the mutex: a ready peer gets the cached announcements through Send
        if(_onReady)
            _onReady(connected);
    }

    // The peer's direction of the stream carries actuation requests; stream events are serialized,
    // so one aligned buffer serves every request
    void Receive(uint32_t iana_id, uint32_t payload_type_id, const uint8_t *data, uint16_t size)
    {
        if(!_stream || iana_id != IANA_NVIDIA_ID || payload_type_id != PAYLOAD_TYPE_ACTUATION_REQUEST_V1 || !_onRequest)
        {
            Debug("QUIC output ignored a received payload of type " + std::to_string(iana_id) + "/" + std::to_string(payload_type_id));
            return;
        }
        std::memcpy(_request.data(), data, size);
        _onRequest(_request.data(), size);
    }

    void Debug(const std::string &message) const
    {
        if(_debug)
            _debug(message);
    }

    const bool _stream;
    const OutputDebugCallback _debug;
    const OutputRequestCallback _onRequest;
    const OutputReadyCallback _onReady;
    std::mutex _mutex;                ///< guards _peer and serializes dispatches
    std::optional<NetworkPeer> _peer; ///< the ready connection, if any
    alignas(uint64_t) std::array<uint8_t, std::numeric_limits<uint16_t>::max()> _request;
    // Last, so it stops and joins its callbacks before the members they use are destroyed
    NetworkTransportQUIC _transport;
};

}

std::unique_ptr<Output> create_quic_output(const OutputConfig &config, OutputDebugCallback debug, OutputFailureCallback failure, OutputRequestCallback request, OutputReadyCallback ready)
{
    if(config.quic_mode != QuicMode::STREAM && config.quic_mode != QuicMode::DATAGRAM)
        throw std::invalid_argument("unsupported gateway QUIC mode");
    return std::make_unique<QuicOutput>(config, std::move(debug), std::move(failure), std::move(request), std::move(ready));
}

}
