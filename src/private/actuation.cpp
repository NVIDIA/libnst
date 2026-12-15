// SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include "actuation.h"
#include <algorithm>
#include <utility>
#include "nst_defs.h"
#include "throw_error.h"
#include "uri.h"

namespace nst
{

static void validate_endpoint_url(const std::string &endpoint_url)
{
    const network::UriParseResult parsed = network::parse_uri(endpoint_url);
    if(!parsed)
        throw_error("{}", parsed.message);
    if(parsed.uri.scheme != "tcp")
        throw_error("actuation requires a tcp:// endpoint, got {}://", parsed.uri.scheme);
}


// The caller holds _stateMutex, so announcements and replies never share the transport's payload buffer.
static void send_payload(NetworkTransport &transport, const NetworkPeer &peer, uint32_t payload_type_id, const std::vector<uint8_t> &payload)
{
    if(transport.AddPayload(IANA_NVIDIA_ID, payload_type_id, payload.data(), static_cast<uint16_t>(payload.size())))
        transport.DispatchPayloads(&peer);
}


Actuation::Actuation() = default;


Actuation::~Actuation()
{
    std::unique_ptr<NetworkTransport> retired;
    {
        std::scoped_lock lock(_stateMutex);
        retired = std::move(_transport);
    }
    // Joins the I/O thread, which may still be running a callback, while the members it uses exist
    retired.reset();
}


void Actuation::SetEndpointURL(std::string endpoint_url)
{
    if(!endpoint_url.empty())
        validate_endpoint_url(endpoint_url);
    std::scoped_lock lock(_configMutex);
    RethrowFailure();
    auto state = endpoint_url.empty() ? make_actuation_state({}) : _state;
    Apply(std::move(endpoint_url), std::move(state));
}


std::string Actuation::GetEndpointURL() const
{
    std::scoped_lock lock(_configMutex);
    return _endpointURL;
}


void Actuation::SetPowerKnobs(const DeviceURN &urn, KnobType type, std::vector<DeviceLocator> knob_devices, PowerKnobCallback callback, PowerKnobQueryCallback query)
{
    if(type != KnobType::CPU_POWER && type != KnobType::GPU_POWER)
        throw_error("unsupported knob type: {}", static_cast<int>(type));
    std::sort(knob_devices.begin(), knob_devices.end());
    if(std::adjacent_find(knob_devices.begin(), knob_devices.end()) != knob_devices.end())
        throw_error("duplicate knob device");
    if(!knob_devices.empty() && !callback && !query)
        throw_error("knob callback is required");

    std::scoped_lock lock(_configMutex);
    RethrowFailure();
    auto devices = _state->devices;
    if(!knob_devices.empty())
        devices[urn][type] = PowerKnobs{ std::move(knob_devices), std::move(callback), std::move(query) };
    else if(const auto device = devices.find(urn); device != devices.end())
    {
        device->second.erase(type);
        if(device->second.empty())
            devices.erase(device);
    }
    Apply(_endpointURL, make_actuation_state(std::move(devices)));
}


void Actuation::RemoveDevice(const DeviceURN &urn)
{
    std::scoped_lock lock(_configMutex);
    if(_state->devices.count(urn) == 0)
        return;
    RethrowFailure();
    auto devices = _state->devices;
    devices.erase(urn);
    Apply(_endpointURL, make_actuation_state(std::move(devices)));
}


void Actuation::RethrowFailure()
{
    std::exception_ptr failure;
    std::unique_ptr<NetworkTransport> failed;
    {
        std::scoped_lock lock(_stateMutex);
        if(!_failure)
            return;
        failure = std::exchange(_failure, nullptr);
        failed = std::move(_transport);
        _peers.clear();
        _pending.reset();
    }
    // The next setter reconnects
    failed.reset();
    std::rethrow_exception(failure);
}


void Actuation::Apply(std::string endpoint_url, std::shared_ptr<const ActuationState> state)
{
    const bool enabled = !endpoint_url.empty();
    const bool replace = !enabled || !_transport || endpoint_url != _endpointURL;
    std::unique_ptr<NetworkTransport> created;
    if(enabled && replace)
        created = CreateTransport(endpoint_url);

    std::unique_ptr<NetworkTransport> retired;
    {
        std::scoped_lock lock(_stateMutex);
        if(replace)
        {
            retired = std::move(_transport);
            _peers.clear();
            if(_pending)
                CompleteRequest();
            if(retired)
                retired->Stop();
            _transport = std::move(created);
        }
        // Connected peers know the current state, so an empty set is sent only to withdraw announced knobs
        const bool announced = !_state->devices.empty();
        _state = std::move(state);
        if(!replace && (announced || !_state->devices.empty()))
        {
            for(const NetworkPeer &peer : _peers)
                send_payload(*_transport, peer, PAYLOAD_TYPE_ACTUATION_ANNOUNCEMENT_V1, _state->announcement);
        }
    }
    _endpointURL = std::move(endpoint_url);

    // Joins the old I/O thread, which may still be running a callback, so it happens outside _stateMutex
    retired.reset();
    if(replace && _transport)
        _transport->Start();
}


std::unique_ptr<NetworkTransport> Actuation::CreateTransport(const std::string &endpoint_url)
{
    // Handlers exist before the transport; the slot is filled before Start() runs them
    auto self = std::make_shared<NetworkTransport *>(nullptr);
    NetworkHandlers handlers;
    handlers.receive = [this, self](const NetworkPeer &peer, uint32_t iana_id, uint32_t payload_type_id, const uint8_t *data, uint16_t size)
    { OnReceive(**self, peer, iana_id, payload_type_id, data, size); };
    handlers.connection = [this, self](const NetworkPeer &peer, bool connected) { OnConnection(**self, peer, connected); };
    handlers.failure = [this, self](std::exception_ptr failure) { OnFailure(**self, failure); };
    std::unique_ptr<NetworkTransport> transport = NetworkTransport::Create(endpoint_url, std::move(handlers));
    transport->SetPacketSize(sizeof(ContainerHeader) + sizeof(PayloadHeader) + ACTUATION_MAX_PAYLOAD_SIZE);
    *self = transport.get();
    return transport;
}


void Actuation::OnConnection(NetworkTransport &transport, const NetworkPeer &peer, bool connected)
{
    std::scoped_lock lock(_stateMutex);
    // A retired transport reports its peers while it shuts down
    if(&transport != _transport.get())
        return;

    if(!connected)
    {
        _peers.erase(std::remove_if(_peers.begin(), _peers.end(), [&peer](const NetworkPeer &known) { return known.connection == peer.connection; }), _peers.end());
        return;
    }
    _peers.push_back(peer);
    // A new connection has no knobs yet, so an empty set would tell the peer nothing
    if(!_state->devices.empty())
        send_payload(transport, peer, PAYLOAD_TYPE_ACTUATION_ANNOUNCEMENT_V1, _state->announcement);
}


void Actuation::OnReceive(NetworkTransport &transport, const NetworkPeer &peer, uint32_t iana_id, uint32_t payload_type_id, const uint8_t *data, uint16_t size)
{
    if(auto request = ActuationRequest::Parse(iana_id, payload_type_id, data, size))
        Execute(transport, peer, std::make_shared<const ActuationRequest>(std::move(*request)));
    else if(auto query = QueryRequest::Parse(iana_id, payload_type_id, data, size))
        Execute(transport, peer, std::make_shared<const QueryRequest>(std::move(*query)));
}


// Runs each knob's callback outside the lock; a closure between knobs completes the request early.
template<typename Request>
void Actuation::Execute(NetworkTransport &transport, const NetworkPeer &peer, std::shared_ptr<const Request> request)
{
    std::shared_ptr<const ActuationState> state;
    {
        std::scoped_lock lock(_stateMutex);
        // A retired transport no longer actuates
        if(&transport != _transport.get())
            return;
        state = _state;
        _pending = PendingRequest{ &transport, peer, Request::RESPONSE_TYPE_ID, [request](const std::vector<KnobResult> &results) { return request->Response(results); },
            std::vector<KnobResult>(request->KnobCount()) };
    }
    for(size_t index = 0; index < request->KnobCount(); ++index)
    {
        {
            std::scoped_lock lock(_stateMutex);
            if(!_pending || &transport != _transport.get())
                return;
            // Passing this check commits the callback; it may enter application code after closure.
        }
        const KnobResult result = request->Execute(*state, index);
        std::scoped_lock lock(_stateMutex);
        if(!_pending || &transport != _transport.get())
            return;
        _pending->_results[index] = result;
    }
    std::scoped_lock lock(_stateMutex);
    if(_pending && &transport == _transport.get())
        CompleteRequest();
}


void Actuation::CompleteRequest()
{
    const PendingRequest pending = std::move(*_pending);
    _pending.reset();
    const auto response = pending._encode(pending._results);
    if(response)
        send_payload(*pending._transport, pending._peer, pending._responseTypeId, *response);
}


void Actuation::OnFailure(const NetworkTransport &transport, std::exception_ptr failure)
{
    std::scoped_lock lock(_stateMutex);
    if(&transport == _transport.get())
        _failure = failure;
}

}
