// SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include <cstdint>
#include <exception>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <vector>
#include "actuation_protocol.h"
#include "network_transport.h"
#include "nst_api.h"

namespace nst
{

/**
 * @class Actuation
 * @brief TCP actuation control channel of one Nst instance
 * @details Setters are serialized and publish an immutable ActuationState. The transport I/O thread
 *          announces a state with knobs on every connection and applies requests against a copy of it, so
 *          knob callbacks never run under a library mutex.
 */
class Actuation
{
public:
    Actuation();
    ~Actuation();
    Actuation(const Actuation &) = delete;
    Actuation &operator=(const Actuation &) = delete;

    void SetEndpointURL(std::string endpoint_url);
    std::string GetEndpointURL() const;
    void SetPowerKnobs(const DeviceURN &urn, KnobType type, std::vector<DeviceLocator> knob_devices, PowerKnobCallback callback, PowerKnobQueryCallback query);
    /// Withdraws the knobs of a removed device
    void RemoveDevice(const DeviceURN &urn);

private:
    /// The actuation or query request being executed; one at a time
    struct PendingRequest
    {
        NetworkTransport *_transport;
        NetworkPeer _peer;
        uint32_t _responseTypeId;
        std::function<std::optional<std::vector<uint8_t>>(const std::vector<KnobResult> &)> _encode;
        std::vector<KnobResult> _results;
    };

    void RethrowFailure();
    void CompleteRequest(); ///< caller holds _stateMutex
    void Apply(std::string endpoint_url, std::shared_ptr<const ActuationState> state);
    std::unique_ptr<NetworkTransport> CreateTransport(const std::string &endpoint_url);
    void OnConnection(NetworkTransport &transport, const NetworkPeer &peer, bool connected);
    void OnReceive(NetworkTransport &transport, const NetworkPeer &peer, uint32_t iana_id, uint32_t payload_type_id, const uint8_t *data, uint16_t size);
    template<typename Request>
    void Execute(NetworkTransport &transport, const NetworkPeer &peer, std::shared_ptr<const Request> request);
    void OnFailure(const NetworkTransport &transport, std::exception_ptr failure);

    mutable std::mutex _configMutex; ///< serializes setters; held while _state and _transport change
    std::string _endpointURL;
    std::mutex _stateMutex;          ///< guards the members below against the I/O thread
    std::shared_ptr<const ActuationState> _state = make_actuation_state({});
    std::vector<NetworkPeer> _peers;
    std::optional<PendingRequest> _pending;
    std::exception_ptr _failure;
    std::unique_ptr<NetworkTransport> _transport;
};

}
