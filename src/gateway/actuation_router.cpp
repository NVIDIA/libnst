// SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include "actuation_router.h"
#include <algorithm>
#include <iterator>
#include <limits>
#include <utility>
#include "nst_defs.h"

namespace nst::gateway
{

namespace wire = nst::actuation::v1;


static std::string describe(const ActuationRouter::HostKey &key)
{
    return "TCP input " + std::to_string(key.input) + " connection " + std::to_string(key.connection);
}


static bool same_uuid(const wire::UUID &lhs, const wire::UUID &rhs)
{
    return lhs.high() == rhs.high() && lhs.low() == rhs.low();
}


static wire::DeviceLocator *mutable_device(wire::Knob &knob)
{
    void *table = knob.mutable_knob();
    if(table == nullptr)
        return nullptr;
    switch(knob.knob_type())
    {
    case wire::UKnob_CPUPowerKnob:
        return static_cast<wire::CPUPowerKnob *>(table)->mutable_device();
    case wire::UKnob_GPUBasePowerWatts:
        return static_cast<wire::GPUBasePowerWatts *>(table)->mutable_device();
    case wire::UKnob_GPUWPSKnob:
        return static_cast<wire::GPUWPSKnob *>(table)->mutable_device();
    default:
        return nullptr;
    }
}


struct KnobCopies
{
    std::unordered_map<const wire::Knob *, flatbuffers::Offset<wire::Knob>> knobs;
    std::unordered_map<wire::UKnob, std::unordered_map<const void *, flatbuffers::Offset<void>>> tables;
    std::unordered_map<const flatbuffers::Vector<uint16_t> *, flatbuffers::Offset<flatbuffers::Vector<uint16_t>>> profiles;
};


// Copies a knob that has a device locator, preserving shared tables and vectors.
static flatbuffers::Offset<wire::Knob> copy_knob(flatbuffers::FlatBufferBuilder &builder, const wire::Knob &knob, KnobCopies &copies)
{
    auto [copy, inserted] = copies.knobs.try_emplace(&knob);
    if(!inserted)
        return copy->second;
    auto [table_copy, table_inserted] = copies.tables[knob.knob_type()].try_emplace(knob.knob());
    if(table_inserted)
    {
        switch(knob.knob_type())
        {
        case wire::UKnob_CPUPowerKnob:
        {
            const wire::CPUPowerKnob &table = *knob.knob_as_CPUPowerKnob();
            table_copy->second = wire::CreateCPUPowerKnob(builder, table.device(), table.value()).Union();
            break;
        }
        case wire::UKnob_GPUBasePowerWatts:
        {
            const wire::GPUBasePowerWatts &table = *knob.knob_as_GPUBasePowerWatts();
            table_copy->second = wire::CreateGPUBasePowerWatts(builder, table.device(), table.value()).Union();
            break;
        }
        case wire::UKnob_GPUWPSKnob:
        {
            const wire::GPUWPSKnob &table = *knob.knob_as_GPUWPSKnob();
            flatbuffers::Offset<flatbuffers::Vector<uint16_t>> profiles;
            if(table.profiles() != nullptr)
            {
                auto [profile_copy, profile_inserted] = copies.profiles.try_emplace(table.profiles());
                if(profile_inserted)
                    profile_copy->second = builder.CreateVector(table.profiles()->data(), table.profiles()->size());
                profiles = profile_copy->second;
            }
            table_copy->second = wire::CreateGPUWPSKnob(builder, table.device(), profiles).Union();
            break;
        }
        default:
            return wire::CreateKnob(builder);
        }
    }
    copy->second = wire::CreateKnob(builder, knob.knob_type(), table_copy->second);
    return copy->second;
}


ActuationRouter::ActuationRouter(SendCallback send, DebugCallback debug)
    : _send(std::move(send))
    , _debug(std::move(debug))
{
}


void ActuationRouter::Announce(const HostKey &key, NetworkTransport &transport, const NetworkPeer &peer, const uint8_t *data, uint16_t size)
{
    flatbuffers::Verifier verifier(data, size);
    if(!verifier.VerifyBuffer<wire::ActuationAnnouncement>(nullptr))
    {
        if(_debug)
            _debug(describe(key) + " sent an actuation announcement that failed verification");
        return;
    }
    const auto *announcement = flatbuffers::GetRoot<wire::ActuationAnnouncement>(data);

    std::scoped_lock lock(_mutex);
    Host &host = _hosts[key];
    // Each announcement is the host's complete set of knobs
    ForgetDevices(key, host);
    host.transport = &transport;
    host.peer = peer;
    host.announcement.assign(data, data + size);
    if(!announcement->knobs())
        return;
    for(const wire::KnobDescriptor *knob : *announcement->knobs())
    {
        const wire::DeviceLocator *device = knob->device();
        if(device == nullptr)
            continue;
        const UrnKey urn{ device->device_urn().high(), device->device_urn().low() };
        DeviceRoute &route = _devices[urn];
        if(route.knobs.empty() || !(route.host == key))
        {
            if(!route.knobs.empty() && _debug)
                _debug(describe(key) + " took over an actuation device from " + describe(route.host));
            route.host = key;
            route.knobs.clear();
            host.urns.push_back(urn);
        }
        route.knobs.push_back(KnobEntry{ knob->type(), device->uuid(), device->index() });
    }
}


bool ActuationRouter::Completed(const HostKey &key, const uint8_t *data, uint16_t size)
{
    flatbuffers::Verifier verifier(data, size);
    if(!verifier.VerifyBuffer<wire::ActuationResponse>(nullptr))
        return false;
    const auto *response = flatbuffers::GetRoot<wire::ActuationResponse>(data);
    const uint64_t request_id = response->request_id();

    std::scoped_lock lock(_mutex);
    const auto host = _hosts.find(key);
    if(host == _hosts.end())
        return false;
    std::vector<Pending> &pending = host->second.pending;
    const auto entry = std::find_if(pending.begin(), pending.end(), [request_id](const Pending &candidate) { return candidate.request_id == request_id; });
    if(entry == pending.end())
        return false;
    const std::vector<uint32_t> positions = std::move(entry->positions);
    pending.erase(entry);
    const auto request = _requests.find(request_id);
    if(request == _requests.end())
        return false;
    const bool current = request->second.generation == _upstreamGeneration;
    if(positions.empty())
    {
        _requests.erase(request);
        if(current)
            _send(_upstreamGeneration, PAYLOAD_TYPE_ACTUATION_RESPONSE_V1, data, size);
        return current;
    }
    // A part's statuses follow its own knob order; a host that miscounts them failed the whole part
    const auto *statuses = response->knob_statuses();
    const bool counted = statuses != nullptr && statuses->size() == positions.size();
    for(size_t index = 0; index < positions.size(); ++index)
        request->second.statuses[positions[index]] = counted ? statuses->Get(static_cast<flatbuffers::uoffset_t>(index)) : static_cast<uint8_t>(wire::ActuationStatusCode_InternalError);
    Settle(request);
    return current;
}


void ActuationRouter::RemoveHost(const HostKey &key)
{
    std::scoped_lock lock(_mutex);
    const auto host = _hosts.find(key);
    if(host == _hosts.end())
        return;
    ForgetDevices(key, host->second);
    for(const Pending &pending : host->second.pending)
    {
        const auto request = _requests.find(pending.request_id);
        if(request == _requests.end())
            continue;
        if(_debug && request->second.generation == _upstreamGeneration)
            _debug(describe(key) + " disconnected before answering actuation request " + std::to_string(pending.request_id));
        if(!pending.positions.empty())
        {
            for(const uint32_t position : pending.positions)
                request->second.statuses[position] = wire::ActuationStatusCode_NetworkError;
            Settle(request);
            continue;
        }
        if(request->second.generation == _upstreamGeneration)
            Respond(pending.request_id, wire::ActuationStatusCode_NetworkError, request->second.knobs);
        _requests.erase(request);
    }
    _hosts.erase(host);
}


void ActuationRouter::Forward(uint8_t *data, uint16_t size)
{
    flatbuffers::Verifier verifier(data, size);
    if(!verifier.VerifyBuffer<wire::ActuationRequest>(nullptr))
    {
        // Spec: a payload that fails verification gets no response
        if(_debug)
            _debug("dropped an actuation request that failed verification");
        return;
    }
    wire::ActuationRequest *request = flatbuffers::GetMutableRoot<wire::ActuationRequest>(data);
    const uint64_t request_id = request->request_id();
    auto *knobs = request->mutable_knobs();
    const uint32_t knob_count = knobs ? knobs->size() : 0;

    std::scoped_lock lock(_mutex);
    // Each knob's host; null for a knob the gateway answers itself: one without a device locator,
    // which addresses the gateway host, or one whose device no host announced
    std::vector<const HostKey *> targets(knob_count, nullptr);
    std::vector<const HostKey *> hosts;
    for(uint32_t index = 0; index < knob_count; ++index)
    {
        wire::Knob &knob = *knobs->GetMutableObject(index);
        wire::DeviceLocator *device = mutable_device(knob);
        if(device == nullptr)
            continue;
        const auto route = _devices.find(UrnKey{ device->device_urn().high(), device->device_urn().low() });
        if(route == _devices.end())
            continue;
        CompleteLocator(route->second.knobs, static_cast<wire::KnobType>(knob.knob_type()), *device);
        const HostKey &host = route->second.host;
        targets[index] = &host;
        if(std::none_of(hosts.begin(), hosts.end(), [&host](const HostKey *candidate) { return *candidate == host; }))
            hosts.push_back(&host);
    }
    if(hosts.empty())
    {
        if(_debug)
            _debug("answered actuation request " + std::to_string(request_id) + " locally because no host announced its devices");
        Respond(request_id, wire::ActuationStatusCode_InvalidKnob, knob_count);
        return;
    }
    // Old-session entries stay until answered so a reused id cannot match a late response
    if(_requests.count(request_id) != 0 || std::any_of(hosts.begin(), hosts.end(), [this](const HostKey *host) { return _hosts.at(*host).pending.size() >= MAX_PENDING_PER_HOST; }))
    {
        if(_debug)
            _debug("rejected actuation request " + std::to_string(request_id) + " because its id is in flight or a host has too many pending");
        Respond(request_id, wire::ActuationStatusCode_NetworkError, knob_count);
        return;
    }
    if(hosts.size() > 1 || std::find(targets.begin(), targets.end(), nullptr) != targets.end())
    {
        ForwardParts(*request, targets, hosts);
        return;
    }

    // Sent under the mutex: the host's response must find the request pending, and the router is the
    // only writer to input transports
    Host &host = _hosts.at(*hosts.front());
    if(!host.transport->AddPayload(IANA_NVIDIA_ID, PAYLOAD_TYPE_ACTUATION_REQUEST_V1, data, size) || !host.transport->DispatchPayloads(&host.peer))
    {
        if(_debug)
            _debug("failed to forward actuation request " + std::to_string(request_id) + " to " + describe(*hosts.front()));
        Respond(request_id, wire::ActuationStatusCode_NetworkError, knob_count);
        return;
    }
    host.pending.push_back(Pending{ request_id, {} });
    _requests.try_emplace(request_id, Request{ _upstreamGeneration, knob_count, 1, {} });
}


void ActuationRouter::ReplayAnnouncements(uint64_t generation, bool ready)
{
    std::scoped_lock lock(_mutex);
    _upstreamGeneration = generation;
    if(!ready)
        return;
    for(const auto &[key, host] : _hosts)
    {
        _builder.Clear();
        std::vector<flatbuffers::Offset<wire::KnobDescriptor>> knobs;
        std::unordered_map<const wire::KnobDescriptor *, flatbuffers::Offset<wire::KnobDescriptor>> descriptors;
        const auto *announcement = flatbuffers::GetRoot<wire::ActuationAnnouncement>(host.announcement.data());
        if(announcement->knobs())
        {
            for(const wire::KnobDescriptor *knob : *announcement->knobs())
            {
                const wire::DeviceLocator *device = knob->device();
                if(device == nullptr)
                    continue;
                const auto route = _devices.find(UrnKey{ device->device_urn().high(), device->device_urn().low() });
                if(route != _devices.end() && route->second.host == key)
                {
                    // Preserve shared tables so filtering cannot inflate the replayed payload.
                    auto [descriptor, inserted] = descriptors.try_emplace(knob);
                    if(inserted)
                        descriptor->second = wire::CreateKnobDescriptor(_builder, knob->type(), device);
                    knobs.push_back(descriptor->second);
                }
            }
        }
        // An empty set would tell the controller the host has no knobs at all
        if(knobs.empty())
            continue;
        _builder.Finish(wire::CreateActuationAnnouncementDirect(_builder, &knobs));
        // Fits a payload: the replay is a subset of an announcement that arrived as one
        _send(_upstreamGeneration, PAYLOAD_TYPE_ACTUATION_ANNOUNCEMENT_V1, _builder.GetBufferPointer(), static_cast<uint16_t>(_builder.GetSize()));
    }
}


// Exact locators win; UUID-only completion is safe only when that UUID names one knob.
void ActuationRouter::CompleteLocator(const std::vector<KnobEntry> &knobs, wire::KnobType type, wire::DeviceLocator &device)
{
    const bool by_index = same_uuid(device.uuid(), wire::UUID());
    auto match =
        std::find_if(knobs.begin(), knobs.end(), [&](const KnobEntry &entry) { return entry.type == type && entry.index == device.index() && (by_index || same_uuid(entry.uuid, device.uuid())); });
    if(match == knobs.end() && !by_index)
    {
        const auto same_knob = [&](const KnobEntry &entry) { return entry.type == type && same_uuid(entry.uuid, device.uuid()); };
        match = std::find_if(knobs.begin(), knobs.end(), same_knob);
        if(match != knobs.end() && std::find_if(std::next(match), knobs.end(), same_knob) != knobs.end())
            return;
    }
    if(match != knobs.end())
    {
        device.mutable_uuid() = match->uuid;
        device.mutate_index(match->index);
    }
}


void ActuationRouter::ForgetDevices(const HostKey &key, Host &host)
{
    for(const UrnKey &urn : host.urns)
    {
        const auto route = _devices.find(urn);
        if(route != _devices.end() && route->second.host == key)
            _devices.erase(route);
    }
    host.urns.clear();
}


// Sends each host only its knobs under the controller's request_id, then merges the parts' statuses
void ActuationRouter::ForwardParts(const wire::ActuationRequest &request, const std::vector<const HostKey *> &targets, const std::vector<const HostKey *> &hosts)
{
    const uint64_t request_id = request.request_id();
    const auto knob_count = static_cast<uint32_t>(targets.size());
    // Positions no host takes keep InvalidKnob; the others are overwritten by their host's part
    Request merged{ _upstreamGeneration, knob_count, 0, std::vector<uint8_t>(knob_count, wire::ActuationStatusCode_InvalidKnob) };
    std::vector<uint32_t> positions;
    std::vector<flatbuffers::Offset<wire::Knob>> knobs;
    KnobCopies copies;
    for(const HostKey *key : hosts)
    {
        positions.clear();
        knobs.clear();
        copies.knobs.clear();
        copies.tables.clear();
        copies.profiles.clear();
        _builder.Clear();
        for(uint32_t index = 0; index < knob_count; ++index)
        {
            if(targets[index] == nullptr || !(*targets[index] == *key))
                continue;
            // Preserve shared tables so a part cannot outgrow the request
            const wire::Knob *knob = request.knobs()->Get(index);
            knobs.push_back(copy_knob(_builder, *knob, copies));
            positions.push_back(index);
        }
        _builder.Finish(wire::CreateActuationRequestDirect(_builder, request_id, &knobs));

        Host &host = _hosts.at(*key);
        if(_builder.GetSize() > std::numeric_limits<uint16_t>::max()
            || !host.transport->AddPayload(IANA_NVIDIA_ID, PAYLOAD_TYPE_ACTUATION_REQUEST_V1, _builder.GetBufferPointer(), static_cast<uint16_t>(_builder.GetSize()))
            || !host.transport->DispatchPayloads(&host.peer))
        {
            if(_debug)
                _debug("failed to forward part of actuation request " + std::to_string(request_id) + " to " + describe(*key));
            for(const uint32_t position : positions)
                merged.statuses[position] = wire::ActuationStatusCode_NetworkError;
            continue;
        }
        host.pending.push_back(Pending{ request_id, positions });
        ++merged.hosts;
    }
    if(_debug)
        _debug("split actuation request " + std::to_string(request_id) + " across " + std::to_string(merged.hosts) + " hosts");
    if(merged.hosts == 0)
        Respond(request_id, merged.statuses);
    else
        _requests.try_emplace(request_id, std::move(merged));
}


// Answers a split request once its last host has
void ActuationRouter::Settle(Requests::iterator request)
{
    if(--request->second.hosts != 0)
        return;
    const uint64_t request_id = request->first;
    const Request done = std::move(request->second);
    _requests.erase(request);
    if(done.generation == _upstreamGeneration)
        Respond(request_id, done.statuses);
}


void ActuationRouter::Respond(uint64_t request_id, wire::ActuationStatusCode status, uint32_t knobs)
{
    Respond(request_id, std::vector<uint8_t>(knobs, status));
}


void ActuationRouter::Respond(uint64_t request_id, const std::vector<uint8_t> &statuses)
{
    const bool ok = !statuses.empty() && std::all_of(statuses.begin(), statuses.end(), [](uint8_t status) { return status == wire::ActuationStatusCode_Ok; });
    _builder.Clear();
    _builder.Finish(wire::CreateActuationResponseDirect(_builder, request_id, ok ? wire::ActuationStatusCode_Ok : wire::ActuationStatusCode_Failed, &statuses));
    // Fits a payload: one status byte per knob of a request that arrived as one
    _send(_upstreamGeneration, PAYLOAD_TYPE_ACTUATION_RESPONSE_V1, _builder.GetBufferPointer(), static_cast<uint16_t>(_builder.GetSize()));
}

}
