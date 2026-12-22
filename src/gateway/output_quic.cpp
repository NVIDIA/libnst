// SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include <algorithm>
#include <array>
#include <cstring>
#include <limits>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>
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
        config.role, config.endpoint, nst::QuicTlsConfig{ config.quic_tls.ca_path, config.quic_tls.client_certificate_path, config.quic_tls.client_key_path, config.quic_tls.server_name },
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

    SendResult Send(uint32_t iana_id, uint32_t payload_type_id, const uint8_t *data, uint16_t size, const std::string &input_description, std::optional<uint64_t> upstream_generation) override
    {
        // One add-and-dispatch sequence at a time on the shared transport buffer
        std::scoped_lock lock(_mutex);
        if(_peers.empty() || (upstream_generation && *upstream_generation != _upstreamGeneration))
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
        if(_transport.DispatchPayloads(&_peers.back()))
            return SendResult::SENT;
        Debug("dropped " + std::to_string(size) + "-byte payload from input " + input_description + " because the QUIC send failed");
        return SendResult::FAILED;
    }

    // A stream carries payload records without container boundaries, so the records of one received
    // container leave in one dispatch: the bytes on the stream are those of single dispatches.
    size_t SendBatch(const Payload *payloads, size_t count, const std::string &input_description) override
    {
        if(!_stream || count < 2)
            return Output::SendBatch(payloads, count, input_description);

        std::unique_lock lock(_mutex);
        if(_peers.empty())
        {
            lock.unlock();
            return Output::SendBatch(payloads, count, input_description);
        }
        for(size_t index = 0; index < count; ++index)
        {
            if(!_transport.AddPayload(payloads[index].iana_id, payloads[index].payload_type_id, payloads[index].data, payloads[index].size))
            {
                // More than one dispatch may hold: send them one by one
                _transport.ClearPayloads();
                lock.unlock();
                return Output::SendBatch(payloads, count, input_description);
            }
        }
        const bool sent = _transport.DispatchPayloads(&_peers.back());
#ifdef NST_ENABLE_STATISTICS
        RecordBatched(sent, count - 1);
#endif
        if(sent)
            return count;
        // Without a debug callback no message is built: a failed batch may hold many payloads
        if(_debug)
        {
            for(size_t index = 0; index < count; ++index)
                Debug("dropped " + std::to_string(payloads[index].size) + "-byte payload from input " + input_description + " because the QUIC send failed");
        }
        return 0;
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
        if(_peers.empty())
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
        handlers.receive = [this](const NetworkPeer &peer, uint32_t iana_id, uint32_t payload_type_id, const uint8_t *data, uint16_t size) { Receive(peer, iana_id, payload_type_id, data, size); };
        handlers.connection = [this](const NetworkPeer &peer, bool connected) { Connection(peer, connected); };
        handlers.failure = std::move(failure);
        handlers.log = _debug;
        return handlers;
    }

    // The newest ready peer is the upstream; a listener falls back to the previous one when it leaves.
    // The connect role has at most one peer.
    void Connection(const NetworkPeer &peer, bool connected)
    {
        std::scoped_lock callbacks(_callbackMutex);
        bool ready = connected;
        uint64_t generation;
        {
            std::scoped_lock lock(_mutex);
            if(connected)
                _peers.push_back(peer);
            else
            {
                const auto found = std::find_if(_peers.begin(), _peers.end(), [&peer](const NetworkPeer &known) { return known.connection == peer.connection; });
                if(found == _peers.end())
                    return;
                const bool upstream = found + 1 == _peers.end();
                _peers.erase(found);
                // A peer that was not the upstream leaves no session behind
                if(!upstream)
                    return;
                ready = !_peers.empty();
            }
            generation = ++_upstreamGeneration;
        }
        // Outside the mutex: a ready peer gets the cached announcements through Send
        if(_onReady)
            _onReady(generation, ready);
    }

    bool Upstream(const NetworkPeer &peer)
    {
        std::scoped_lock lock(_mutex);
        return !_peers.empty() && _peers.back().connection == peer.connection;
    }

    // Keep the buffer and upstream stable for the entire request callback, across all peer streams.
    void Receive(const NetworkPeer &peer, uint32_t iana_id, uint32_t payload_type_id, const uint8_t *data, uint16_t size)
    {
        const bool request = payload_type_id == PAYLOAD_TYPE_ACTUATION_REQUEST_V1 || payload_type_id == PAYLOAD_TYPE_QUERY_REQUEST_V1;
        if(!_stream || iana_id != IANA_NVIDIA_ID || !request || !_onRequest)
        {
            Debug("QUIC output ignored a received payload of type " + std::to_string(iana_id) + "/" + std::to_string(payload_type_id));
            return;
        }
        std::scoped_lock callbacks(_callbackMutex);
        if(!Upstream(peer))
        {
            Debug(std::string("QUIC output ignored ") + (payload_type_id == PAYLOAD_TYPE_QUERY_REQUEST_V1 ? "a query" : "an actuation") + " request from a peer that is not the upstream");
            return;
        }
        std::memcpy(_request.data(), data, size);
        _onRequest(payload_type_id, _request.data(), size);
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
    std::mutex _callbackMutex;       ///< serializes upstream changes and use of the request buffer
    std::mutex _mutex;               ///< guards peers and generation, and serializes dispatches
    uint64_t _upstreamGeneration = 0;
    std::vector<NetworkPeer> _peers; ///< ready connections in arrival order; the last is the upstream
    alignas(uint64_t) std::array<uint8_t, std::numeric_limits<uint16_t>::max()> _request;
    // Last, so it stops and joins its callbacks before the members they use are destroyed
    NetworkTransportQUIC _transport;
};

}

void apply_quic_output_uri(OutputConfig &config, const network::Uri &uri)
{
    QuicEndpoint endpoint = parse_quic_endpoint(uri);
    QuicTlsConfig tls = config.quic_tls;
    bool have_mode = false;
    for(const std::string_view option : network::split_query(uri.query))
    {
        const std::string_view key = option.substr(0, option.find('='));
        if(key == "mode")
            have_mode = true;
        else if(key == "ca")
            tls.ca_path = std::move(endpoint.tls.ca_path);
        else if(key == "cert")
            tls.client_certificate_path = std::move(endpoint.tls.certificate_path);
        else if(key == "key")
            tls.client_key_path = std::move(endpoint.tls.private_key_path);
        else if(key == "server_name")
            tls.server_name = std::move(endpoint.tls.server_name);
    }
    if(tls.client_certificate_path.empty() != tls.client_key_path.empty())
        throw std::invalid_argument("QUIC URI cert and key must be provided together");
    config.transport = OutputTransport::QUIC;
    config.role = endpoint.role;
    config.endpoint = std::move(endpoint.endpoint);
    if(have_mode)
        config.quic_mode = endpoint.stream ? QuicMode::STREAM : QuicMode::DATAGRAM;
    config.quic_tls = std::move(tls);
}


std::unique_ptr<Output> create_quic_output(const OutputConfig &config, OutputDebugCallback debug, OutputFailureCallback failure, OutputRequestCallback request, OutputReadyCallback ready)
{
    if(config.quic_mode != QuicMode::STREAM && config.quic_mode != QuicMode::DATAGRAM)
        throw std::invalid_argument("unsupported gateway QUIC mode");
    return std::make_unique<QuicOutput>(config, std::move(debug), std::move(failure), std::move(request), std::move(ready));
}

}
