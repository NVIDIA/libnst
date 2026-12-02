// SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include "output.h"
#include <cstdint>
#include <limits>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string>
#include <system_error>
#include <utility>
#include "network_transport_udp.h"

namespace nst::gateway
{
namespace
{

// The largest UDP payload the transport sends on either IP family
constexpr uint64_t UDP_PACKET_SIZE = std::numeric_limits<uint16_t>::max() - 40 - 8;

// Forwards each payload as one datagram through the UDP transport, which owns the socket and framing
class UdpOutput final : public Output
{
public:
    UdpOutput(const Endpoint &endpoint, OutputDebugCallback debug)
        : _debug(std::move(debug))
        , _description("UDP output " + network::format_endpoint(endpoint.host, endpoint.port))
        , _transport(UdpEndpoint{ network::Role::CONNECT, endpoint, {} }, Handlers())
    {
        // Forward whatever the sender built; it already validated its packet size
        _transport.SetPacketSize(UDP_PACKET_SIZE);
    }

    void Start() override
    {
        // The UDP transport sends without I/O threads.
    }

    SendResult Send(uint32_t iana_id, uint32_t payload_type_id, const uint8_t *data, uint16_t size, const std::string &input_description, std::optional<uint64_t>) override
    {
        std::scoped_lock lock(_mutex);
        if(!_transport.AddPayload(iana_id, payload_type_id, data, size))
        {
#ifdef NST_ENABLE_STATISTICS
            RecordRejected(size);
#endif
            Debug("dropped " + std::to_string(size) + "-byte payload from input " + input_description + " to " + _description + " because it exceeds a UDP datagram");
            return SendResult::TOO_LARGE;
        }
        // A send error drops this datagram only; the transport throws it and counts the failed dispatch
        try
        {
            _transport.DispatchPayloads();
        }
        catch(const std::system_error &error)
        {
            Debug("dropped " + std::to_string(size) + "-byte payload from input " + input_description + " to " + _description + ": " + error.what());
            return SendResult::FAILED;
        }
        return SendResult::SENT;
    }

    size_t MaxPayloadSize() override
    {
        return _transport.GetPacketSize() - sizeof(ContainerHeader) - sizeof(PayloadHeader);
    }

    void Stop() noexcept override
    {
        // The UDP transport has no background work to stop.
    }

    void Wait() override
    {
        // The UDP transport has no background work to wait for.
    }

#ifdef NST_ENABLE_STATISTICS
    void SetStatistics(Statistics &statistics) override
    {
        Output::SetStatistics(statistics);
        _transport.SetStatistics(statistics);
    }
#endif

private:
    NetworkHandlers Handlers() const
    {
        NetworkHandlers handlers;
        handlers.log = _debug;
        return handlers;
    }

    void Debug(const std::string &message) const
    {
        if(_debug)
            _debug(message);
    }

    const OutputDebugCallback _debug;
    const std::string _description;
    std::mutex _mutex; ///< serializes add-and-dispatch sequences on the shared transport buffer
    NetworkTransportUDP _transport;
};

}


// Without QUIC only the UDP output exists, so the QUIC-only callbacks go unused.
std::unique_ptr<Output> create_output(const OutputConfig &config, OutputDebugCallback debug, [[maybe_unused]] OutputFailureCallback failure, [[maybe_unused]] OutputRequestCallback request,
    [[maybe_unused]] OutputReadyCallback ready)
{
#ifndef NST_DISABLE_QUIC
    if(config.transport == OutputTransport::QUIC)
        return create_quic_output(config, std::move(debug), std::move(failure), std::move(request), std::move(ready));
#endif
    if(config.transport == OutputTransport::UDP)
        return std::make_unique<UdpOutput>(config.endpoint, std::move(debug));
    throw std::invalid_argument("unsupported gateway output transport");
}

}
