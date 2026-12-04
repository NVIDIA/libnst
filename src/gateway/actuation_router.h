// SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <v1/actuation_generated.h>
#include <vector>
#include "network_transport.h"

namespace nst::gateway
{

/**
 * @brief Forwards actuation and query requests from the output to the TCP input host that announced
 *        their devices
 * @details Hosts announce their knobs on a TCP input; the router caches which connection serves each
 *          device URN. The router completes each knob's locator from the announcement in place. A
 *          request wholly for one host is forwarded as is and its response relayed; any other is
 *          split into one request per host and their responses merged in request order. Knobs no
 *          host announced, and knobs without a device locator, are answered locally. Actuation and
 *          query requests are tracked separately, so they may reuse each other's request ids.
 *          Every method may be called from any thread.
 */
class ActuationRouter
{
public:
    /// One host connection; connection ids are unique per input transport only
    struct HostKey
    {
        size_t input = 0;
        uint64_t connection = 0;

        friend bool operator==(const HostKey &lhs, const HostKey &rhs)
        {
            return lhs.input == rhs.input && lhs.connection == rhs.connection;
        }
    };

    /// One payload for the upstream output, which adds the container framing
    using SendCallback = std::function<void(uint64_t generation, uint32_t payload_type_id, const uint8_t *data, uint16_t size)>;
    using DebugCallback = std::function<void(const std::string &)>;

    /// The two request and response pairs the router forwards
    enum class Kind : uint8_t
    {
        Actuation, ///< ActuationRequest and ActuationResponse
        Query      ///< QueryRequest and QueryResponse
    };

    /// @param send delivers one NVIDIA payload upstream; @param debug is empty when logging is off
    ActuationRouter(SendCallback send, DebugCallback debug);

    /// Replaces the host's devices with an ActuationAnnouncement payload; data must be aligned.
    void Announce(const HostKey &host, NetworkTransport &transport, const NetworkPeer &peer, const uint8_t *data, uint16_t size);

    /// Relays or merges a pending ActuationResponse or QueryResponse for its original upstream session
    /// only; returns whether the response belonged to that session. Data must be aligned.
    bool Completed(const HostKey &host, uint32_t payload_type_id, const uint8_t *data, uint16_t size);

    /// Forgets a disconnected host and answers its pending knobs with NetworkError.
    void RemoveHost(const HostKey &host);

    /// Completes the locators of an aligned ActuationRequest or QueryRequest payload in place and
    /// forwards it, whole or split by host. Other payload types are ignored.
    void Forward(uint32_t payload_type_id, uint8_t *data, uint16_t size);

    /// Starts a new upstream session and replays only announcements for devices the host still owns.
    /// Passing false invalidates pending replies before the replacement connection starts.
    void ReplayAnnouncements(uint64_t generation, bool ready);

private:
    struct UrnKey
    {
        uint64_t high = 0;
        uint64_t low = 0;

        friend bool operator==(const UrnKey &lhs, const UrnKey &rhs)
        {
            return lhs.high == rhs.high && lhs.low == rhs.low;
        }
    };

    struct UrnHash
    {
        size_t operator()(const UrnKey &key) const
        {
            return std::hash<uint64_t>()(key.high ^ (key.low * 0x9E3779B97F4A7C15ULL));
        }
    };

    struct HostHash
    {
        size_t operator()(const HostKey &key) const
        {
            return std::hash<uint64_t>()(key.connection ^ (static_cast<uint64_t>(key.input) << 48U));
        }
    };

    struct KnobEntry
    {
        nst::actuation::v1::KnobType type;
        nst::actuation::v1::UUID uuid;
        uint32_t index;
    };

    struct DeviceRoute
    {
        HostKey host;
        std::vector<KnobEntry> knobs; ///< few per device, so scanned linearly
    };

    /// A controller request's identity; actuation and query ids are independent
    struct RequestKey
    {
        Kind kind = Kind::Actuation;
        uint64_t id = 0;

        friend bool operator==(const RequestKey &lhs, const RequestKey &rhs)
        {
            return lhs.kind == rhs.kind && lhs.id == rhs.id;
        }
    };

    struct RequestHash
    {
        size_t operator()(const RequestKey &key) const
        {
            return std::hash<uint64_t>()(key.id ^ static_cast<uint64_t>(key.kind));
        }
    };

    /// A controller request awaiting its hosts
    struct Request
    {
        uint64_t generation;           ///< upstream session that sent it
        uint32_t knobs;                ///< knob count of the controller's request
        uint32_t hosts;                ///< hosts yet to answer
        std::vector<uint8_t> statuses; ///< merged knob statuses; empty when forwarded whole
        /// Split query only: holds the knob values read so far, by position; a null offset has none
        std::unique_ptr<flatbuffers::FlatBufferBuilder> values;
        std::vector<flatbuffers::Offset<nst::actuation::v1::Knob>> knob_values;
    };

    /// A request, or the part of one, sent to a host
    struct Pending
    {
        RequestKey request;
        std::vector<uint32_t> positions; ///< the part's knobs in the controller's request; empty when whole
    };

    using Requests = std::unordered_map<RequestKey, Request, RequestHash>;

    struct Host
    {
        NetworkTransport *transport = nullptr;
        NetworkPeer peer;
        std::vector<UrnKey> urns;
        std::vector<uint8_t> announcement; ///< cached payload, filtered by current ownership on replay
        std::vector<Pending> pending;      ///< forwarded requests awaiting a response
    };

    static void CompleteLocator(const std::vector<KnobEntry> &knobs, nst::actuation::v1::KnobType type, nst::actuation::v1::DeviceLocator &device);
    void ForgetDevices(const HostKey &key, Host &host);
    template<typename Root>
    void ForwardRequest(uint8_t *data, uint16_t size);
    template<typename Root>
    void ForwardParts(const Root &request, const std::vector<const HostKey *> &targets, const std::vector<const HostKey *> &hosts);
    static void MergeQueryPart(Request &request, const std::vector<uint32_t> &positions, const nst::actuation::v1::QueryResponse &response);
    void Settle(Requests::iterator request);
    void Respond(const RequestKey &request, nst::actuation::v1::StatusCode status, uint32_t knobs);
    void Respond(const RequestKey &request, const std::vector<uint8_t> &statuses);
    void RespondQuery(uint64_t request_id, Request &merged);

    const SendCallback _send;
    const DebugCallback _debug;
    std::mutex _mutex; ///< guards everything below, and serializes sends on input transports
    std::unordered_map<UrnKey, DeviceRoute, UrnHash> _devices;
    std::unordered_map<HostKey, Host, HostHash> _hosts;
    Requests _requests; ///< in flight, by request_id; ids are unique across hosts
    uint64_t _upstreamGeneration = 0;
    static constexpr size_t MAX_PENDING_PER_HOST = 1024;
    flatbuffers::FlatBufferBuilder _builder;
};

}
