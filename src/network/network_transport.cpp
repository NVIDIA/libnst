// SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include <array>
#include <cstring>
#include <fmt/format.h>
#include <memory>
#include <stdexcept>
#include <string>
#include <utility>
#ifndef NST_DISABLE_QUIC
#include "network_transport_quic.h"
#endif
#include "network_transport_tcp.h"
#include "network_transport_udp.h"
#include "nst_defs.h"
#include "throw_error.h"
#include "uri.h"



namespace nst
{

static TcpEndpoint parse_tcp(const network::Uri &uri)
{
    // libnst listens for a single collector; a reconnecting one replaces a stale peer
    TcpOptions defaults;
    defaults.max_clients = 1;
    defaults.when_full = TcpWhenFull::REPLACE_OLDEST;
    return parse_tcp_endpoint(uri, defaults);
}


std::unique_ptr<NetworkTransport> NetworkTransport::Create(const std::string &uri, NetworkHandlers handlers)
{
    network::UriParseResult parsed = network::parse_uri(uri);
    if(!parsed)
        throw_error("{}", parsed.message);

    std::unique_ptr<NetworkTransport> transport;
    if(parsed.uri.scheme == "udp")
        transport = std::make_unique<NetworkTransportUDP>(parse_udp_endpoint(parsed.uri), std::move(handlers));
    else if(parsed.uri.scheme == "tcp")
        transport = std::make_unique<NetworkTransportTCP>(parse_tcp(parsed.uri), std::move(handlers));
#ifndef NST_DISABLE_QUIC
    else if(parsed.uri.scheme == "quic")
        transport = std::make_unique<NetworkTransportQUIC>(parse_quic_endpoint(parsed.uri), std::move(handlers));
#endif
    else if(parsed.uri.scheme == "grpc")
        throw_error("unimplemented");
    else if(parsed.uri.scheme == "mqtt")
        throw_error("unimplemented");
    else
        throw_error("unsupported protocol: {}", parsed.uri.scheme);

    return transport;
}



bool NetworkTransport::ReservedIanaId(uint32_t iana_id)
{
    std::array<uint8_t, sizeof(iana_id)> bytes{};
    std::memcpy(bytes.data(), &iana_id, sizeof(iana_id));
    return std::memcmp(bytes.data(), NST_CONTAINER_ID.data(), NST_CONTAINER_ID.size()) == 0;
}


bool NetworkTransport::IsContainer(const uint8_t *data, size_t size)
{
    if(size < sizeof(ContainerHeader) || std::memcmp(data, NST_CONTAINER_ID.data(), NST_CONTAINER_ID.size()) != 0 || data[NST_CONTAINER_ID.size()] != CONTAINER_VERSION)
        return false;
    for(size_t cursor = sizeof(ContainerHeader); cursor < size;)
    {
        if(size - cursor < sizeof(PayloadHeader))
            return false;
        PayloadHeader header{};
        std::memcpy(&header, data + cursor, sizeof(header));
        cursor += sizeof(header);
        if(header.payload_size == 0 || header.payload_size > size - cursor || ReservedIanaId(header.iana_id))
            return false;
        cursor += header.payload_size;
    }
    return true;
}

bool NetworkTransport::AddPayload(uint32_t iana_id, uint32_t payload_type_id, const uint8_t *data, uint16_t size)
{
    if(size == 0)
        throw std::invalid_argument("NST payloads must not be empty");
    if(ReservedIanaId(iana_id))
        throw std::invalid_argument("IANA ids beginning with the NST container identifier are reserved");

    std::scoped_lock lock(_payloadMutex);
    const size_t start = _container.empty() ? sizeof(ContainerHeader) : _container.size();
    if(start + sizeof(PayloadHeader) + size > GetPacketSize())
        return false;

    if(_container.empty())
    {
        ContainerHeader container_header{};
        std::memcpy(container_header.identifier, NST_CONTAINER_ID.data(), NST_CONTAINER_ID.size());
        container_header.container_version = CONTAINER_VERSION;
        _container.resize(sizeof(container_header));
        std::memcpy(_container.data(), &container_header, sizeof(container_header));
    }
    const PayloadHeader payload_header{ iana_id, payload_type_id, size };
    _container.resize(start + sizeof(payload_header) + size);
    std::memcpy(_container.data() + start, &payload_header, sizeof(payload_header));
    std::memcpy(_container.data() + start + sizeof(payload_header), data, size);
    return true;
}


void NetworkTransport::ClearPayloads()
{
    std::scoped_lock lock(_payloadMutex);
    _container.clear();
}


bool NetworkTransport::DispatchPayloads(const NetworkPeer *peer)
{
    std::scoped_lock lock(_payloadMutex);
    if(_container.empty())
        return true;

    // Emptied on every way out, so a failed send leaves nothing behind; the storage stays for the next container
    struct Empty
    {
        std::vector<uint8_t> &container;
        Empty(const Empty &) = delete;
        Empty &operator=(const Empty &) = delete;
        ~Empty()
        {
            container.clear();
        }
    };
    const Empty empty{ _container };
#ifdef NST_ENABLE_STATISTICS
    Statistics::SendAttempt attempt(_statistics, _container.size());
    const bool sent = SendContainer(peer, _container.data(), _container.size());
    attempt.SetAccepted(sent);
    return sent;
#else
    return SendContainer(peer, _container.data(), _container.size());
#endif
}

}
