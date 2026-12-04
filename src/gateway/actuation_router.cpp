// SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include "actuation_router.h"
#include <algorithm>
#include <iterator>
#include <limits>
#include <optional>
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


// Copies a knob, preserving shared tables and vectors; an unknown or empty knob becomes an empty one.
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
        case wire::UKnob_FirmwareVersionKnob:
        {
            const wire::FirmwareVersionKnob &table = *knob.knob_as_FirmwareVersionKnob();
            table_copy->second = wire::CreateFirmwareVersionKnob(builder, table.version() ? builder.CreateString(table.version()) : 0).Union();
            break;
        }
        default:
            copy->second = wire::CreateKnob(builder);
            return copy->second;
        }
    }
    copy->second = wire::CreateKnob(builder, knob.knob_type(), table_copy->second);
    return copy->second;
}


/// What differs between forwarding an ActuationRequest and a QueryRequest
template<typename Root>
struct RequestTraits;


template<>
struct RequestTraits<wire::ActuationRequest>
{
    static constexpr ActuationRouter::Kind KIND = ActuationRouter::Kind::Actuation;
    static constexpr uint32_t REQUEST_TYPE_ID = PAYLOAD_TYPE_ACTUATION_REQUEST_V1;
    static constexpr const char *NAME = "actuation";
    using Item = wire::Knob;

    static flatbuffers::Vector<flatbuffers::Offset<Item>> *Items(wire::ActuationRequest &request)
    {
        return request.mutable_knobs();
    }

    static wire::DeviceLocator *Device(Item &item)
    {
        return mutable_device(item);
    }

    static wire::KnobType Type(const Item &item)
    {
        return static_cast<wire::KnobType>(item.knob_type());
    }

    /// Builds the part of a request holding only the given knobs, preserving shared tables and the manifest version
    static void Part(flatbuffers::FlatBufferBuilder &builder, const wire::ActuationRequest &request, const std::vector<uint32_t> &positions)
    {
        KnobCopies copies;
        std::vector<flatbuffers::Offset<wire::Knob>> knobs;
        for(const uint32_t position : positions)
            knobs.push_back(copy_knob(builder, *request.knobs()->Get(position), copies));
        const auto version = request.knobs_version() ? builder.CreateString(request.knobs_version()) : 0;
        builder.Finish(wire::CreateActuationRequest(builder, request.request_id(), builder.CreateVector(knobs), version));
    }
};


template<>
struct RequestTraits<wire::QueryRequest>
{
    static constexpr ActuationRouter::Kind KIND = ActuationRouter::Kind::Query;
    static constexpr uint32_t REQUEST_TYPE_ID = PAYLOAD_TYPE_QUERY_REQUEST_V1;
    static constexpr const char *NAME = "query";
    using Item = wire::KnobDescriptor;

    static flatbuffers::Vector<flatbuffers::Offset<Item>> *Items(wire::QueryRequest &request)
    {
        return request.mutable_requests();
    }

    static wire::DeviceLocator *Device(Item &item)
    {
        return item.mutable_device();
    }

    static wire::KnobType Type(const Item &item)
    {
        return item.type();
    }

    /// Builds the part of a request holding only the given queries, keeping the manifest version
    static void Part(flatbuffers::FlatBufferBuilder &builder, const wire::QueryRequest &request, const std::vector<uint32_t> &positions)
    {
        std::unordered_map<const Item *, flatbuffers::Offset<Item>> copies;
        std::vector<flatbuffers::Offset<wire::KnobDescriptor>> queries;
        for(const uint32_t position : positions)
        {
            const wire::KnobDescriptor &query = *request.requests()->Get(position);
            auto [copy, inserted] = copies.try_emplace(&query);
            if(inserted)
                copy->second = wire::CreateKnobDescriptor(builder, query.type(), query.device());
            queries.push_back(copy->second);
        }
        const auto version = request.knobs_version() ? builder.CreateString(request.knobs_version()) : 0;
        builder.Finish(wire::CreateQueryRequest(builder, request.request_id(), builder.CreateVector(queries), version));
    }
};


// Sets each field by name; the generated CreateQueryResponse takes them in declaration order
static flatbuffers::Offset<wire::QueryResponse> create_query_response(flatbuffers::FlatBufferBuilder &builder, uint64_t request_id, wire::StatusCode status,
    const std::vector<flatbuffers::Offset<wire::Knob>> *knobs = nullptr, const std::vector<uint8_t> *statuses = nullptr)
{
    const auto responses = knobs ? builder.CreateVector(*knobs) : 0;
    const auto knob_statuses = statuses ? builder.CreateVector(*statuses) : 0;
    wire::QueryResponseBuilder response(builder);
    response.add_request_id(request_id);
    response.add_responses(responses);
    response.add_status(status);
    response.add_knob_statuses(knob_statuses);
    return response.Finish();
}


static const char *name_of(ActuationRouter::Kind kind)
{
    return kind == ActuationRouter::Kind::Query ? RequestTraits<wire::QueryRequest>::NAME : RequestTraits<wire::ActuationRequest>::NAME;
}


static uint32_t response_type_of(ActuationRouter::Kind kind)
{
    return kind == ActuationRouter::Kind::Query ? PAYLOAD_TYPE_QUERY_RESPONSE_V1 : PAYLOAD_TYPE_ACTUATION_RESPONSE_V1;
}


static bool all_ok(const std::vector<uint8_t> &statuses)
{
    return std::all_of(statuses.begin(), statuses.end(), [](uint8_t status) { return status == wire::StatusCode_Ok; });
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


bool ActuationRouter::Completed(const HostKey &key, uint32_t payload_type_id, const uint8_t *data, uint16_t size)
{
    Kind kind;
    uint64_t request_id;
    const flatbuffers::Vector<uint8_t> *statuses;
    const wire::QueryResponse *query = nullptr;
    flatbuffers::Verifier verifier(data, size);
    if(payload_type_id == PAYLOAD_TYPE_ACTUATION_RESPONSE_V1 && verifier.VerifyBuffer<wire::ActuationResponse>(nullptr))
    {
        const auto *response = flatbuffers::GetRoot<wire::ActuationResponse>(data);
        kind = Kind::Actuation;
        request_id = response->request_id();
        statuses = response->knob_statuses();
    }
    else if(payload_type_id == PAYLOAD_TYPE_QUERY_RESPONSE_V1 && verifier.VerifyBuffer<wire::QueryResponse>(nullptr))
    {
        query = flatbuffers::GetRoot<wire::QueryResponse>(data);
        kind = Kind::Query;
        request_id = query->request_id();
        statuses = query->knob_statuses();
    }
    else
        return false;
    const RequestKey request_key{ kind, request_id };

    std::scoped_lock lock(_mutex);
    const auto host = _hosts.find(key);
    if(host == _hosts.end())
        return false;
    std::vector<Pending> &pending = host->second.pending;
    const auto entry = std::find_if(pending.begin(), pending.end(), [&request_key](const Pending &candidate) { return candidate.request == request_key; });
    if(entry == pending.end())
        return false;
    const std::vector<uint32_t> positions = std::move(entry->positions);
    pending.erase(entry);
    const auto request = _requests.find(request_key);
    if(request == _requests.end())
        return false;
    const bool current = request->second.generation == _upstreamGeneration;
    if(positions.empty())
    {
        _requests.erase(request);
        if(current)
            _send(_upstreamGeneration, payload_type_id, data, size);
        return current;
    }
    // A part's results follow its own knob order; a host that miscounts them failed the whole part
    const bool counted = statuses != nullptr && statuses->size() == positions.size() && (query == nullptr || (query->responses() != nullptr && query->responses()->size() == positions.size()));
    for(size_t index = 0; index < positions.size(); ++index)
        request->second.statuses[positions[index]] = counted ? statuses->Get(static_cast<flatbuffers::uoffset_t>(index)) : static_cast<uint8_t>(wire::StatusCode_InternalError);
    if(counted && query != nullptr)
        MergeQueryPart(request->second, positions, *query);
    Settle(request);
    return current;
}


// Copies a part's knob values into the merged response by position
void ActuationRouter::MergeQueryPart(Request &request, const std::vector<uint32_t> &positions, const wire::QueryResponse &response)
{
    KnobCopies copies;
    for(size_t index = 0; index < positions.size(); ++index)
    {
        uint8_t &status = request.statuses[positions[index]];
        if(status != wire::StatusCode_Ok)
            continue;
        const wire::Knob *knob = response.responses()->Get(static_cast<flatbuffers::uoffset_t>(index));
        if(knob->knob_type() == wire::UKnob_NONE)
            continue;
        if(knob->knob() == nullptr)
            status = wire::StatusCode_InternalError;
        else
            request.knob_values[positions[index]] = copy_knob(*request.values, *knob, copies);
    }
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
        const auto request = _requests.find(pending.request);
        if(request == _requests.end())
            continue;
        if(_debug && request->second.generation == _upstreamGeneration)
            _debug(describe(key) + " disconnected before answering " + name_of(pending.request.kind) + " request " + std::to_string(pending.request.id));
        if(!pending.positions.empty())
        {
            for(const uint32_t position : pending.positions)
                request->second.statuses[position] = wire::StatusCode_NetworkError;
            Settle(request);
            continue;
        }
        if(request->second.generation == _upstreamGeneration)
            Respond(pending.request, wire::StatusCode_NetworkError, request->second.knobs);
        _requests.erase(request);
    }
    _hosts.erase(host);
}


void ActuationRouter::Forward(uint32_t payload_type_id, uint8_t *data, uint16_t size)
{
    if(payload_type_id == PAYLOAD_TYPE_ACTUATION_REQUEST_V1)
        ForwardRequest<wire::ActuationRequest>(data, size);
    else if(payload_type_id == PAYLOAD_TYPE_QUERY_REQUEST_V1)
        ForwardRequest<wire::QueryRequest>(data, size);
    else if(_debug)
        _debug("ignored a request of payload type " + std::to_string(payload_type_id));
}


template<typename Root>
void ActuationRouter::ForwardRequest(uint8_t *data, uint16_t size)
{
    using Traits = RequestTraits<Root>;
    flatbuffers::Verifier verifier(data, size);
    if(!verifier.VerifyBuffer<Root>(nullptr))
    {
        // Spec: a payload that fails verification gets no response
        if(_debug)
            _debug(std::string("dropped a ") + Traits::NAME + " request that failed verification");
        return;
    }
    Root *request = flatbuffers::GetMutableRoot<Root>(data);
    const RequestKey key{ Traits::KIND, request->request_id() };
    const std::string label = std::string(Traits::NAME) + " request " + std::to_string(key.id);
    auto *items = Traits::Items(*request);
    const uint32_t knob_count = items ? items->size() : 0;

    std::scoped_lock lock(_mutex);
    // Each knob's host; null for a knob the gateway answers itself: one without a device locator,
    // which addresses the gateway host, or one whose device no host announced
    std::vector<const HostKey *> targets(knob_count, nullptr);
    std::vector<const HostKey *> hosts;
    for(uint32_t index = 0; index < knob_count; ++index)
    {
        typename Traits::Item &item = *items->GetMutableObject(index);
        wire::DeviceLocator *device = Traits::Device(item);
        if(device == nullptr)
            continue;
        const auto route = _devices.find(UrnKey{ device->device_urn().high(), device->device_urn().low() });
        if(route == _devices.end())
            continue;
        CompleteLocator(route->second.knobs, Traits::Type(item), *device);
        const HostKey &host = route->second.host;
        targets[index] = &host;
        if(std::none_of(hosts.begin(), hosts.end(), [&host](const HostKey *candidate) { return *candidate == host; }))
            hosts.push_back(&host);
    }
    if(hosts.empty())
    {
        if(_debug)
            _debug("answered " + label + " locally because no host announced its devices");
        Respond(key, wire::StatusCode_InvalidKnob, knob_count);
        return;
    }
    // Old-session entries stay until answered so a reused id cannot match a late response
    if(_requests.count(key) != 0 || std::any_of(hosts.begin(), hosts.end(), [this](const HostKey *host) { return _hosts.at(*host).pending.size() >= MAX_PENDING_PER_HOST; }))
    {
        if(_debug)
            _debug("rejected " + label + " because its id is in flight or a host has too many pending");
        Respond(key, wire::StatusCode_NetworkError, knob_count);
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
    if(!host.transport->AddPayload(IANA_NVIDIA_ID, Traits::REQUEST_TYPE_ID, data, size) || !host.transport->DispatchPayloads(&host.peer))
    {
        if(_debug)
            _debug("failed to forward " + label + " to " + describe(*hosts.front()));
        Respond(key, wire::StatusCode_NetworkError, knob_count);
        return;
    }
    host.pending.push_back(Pending{ key, {} });
    _requests.try_emplace(key, Request{ _upstreamGeneration, knob_count, 1, {}, nullptr, {} });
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


// Exact locators win. Index 4294967295 (-1) is not set: the UUID alone selects the knob if it names one;
// any other index is supplied and never replaced.
void ActuationRouter::CompleteLocator(const std::vector<KnobEntry> &knobs, wire::KnobType type, wire::DeviceLocator &device)
{
    const bool by_index = same_uuid(device.uuid(), wire::UUID());
    auto match =
        std::find_if(knobs.begin(), knobs.end(), [&](const KnobEntry &entry) { return entry.type == type && entry.index == device.index() && (by_index || same_uuid(entry.uuid, device.uuid())); });
    if(match == knobs.end() && !by_index && device.index() == std::numeric_limits<uint32_t>::max())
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


// Sends each host only its knobs under the controller's request_id, then merges the parts' results
template<typename Root>
void ActuationRouter::ForwardParts(const Root &request, const std::vector<const HostKey *> &targets, const std::vector<const HostKey *> &hosts)
{
    using Traits = RequestTraits<Root>;
    const RequestKey key{ Traits::KIND, request.request_id() };
    const auto knob_count = static_cast<uint32_t>(targets.size());
    // Positions no host takes keep InvalidKnob; the others are overwritten by their host's part
    Request merged{ _upstreamGeneration, knob_count, 0, std::vector<uint8_t>(knob_count, wire::StatusCode_InvalidKnob), nullptr, {} };
    if(Traits::KIND == Kind::Query)
    {
        merged.values = std::make_unique<flatbuffers::FlatBufferBuilder>();
        merged.knob_values.resize(knob_count);
    }
    std::vector<uint32_t> positions;
    for(const HostKey *host_key : hosts)
    {
        positions.clear();
        for(uint32_t index = 0; index < knob_count; ++index)
        {
            if(targets[index] != nullptr && *targets[index] == *host_key)
                positions.push_back(index);
        }
        _builder.Clear();
        Traits::Part(_builder, request, positions);

        Host &host = _hosts.at(*host_key);
        if(_builder.GetSize() > std::numeric_limits<uint16_t>::max()
            || !host.transport->AddPayload(IANA_NVIDIA_ID, Traits::REQUEST_TYPE_ID, _builder.GetBufferPointer(), static_cast<uint16_t>(_builder.GetSize()))
            || !host.transport->DispatchPayloads(&host.peer))
        {
            if(_debug)
                _debug(std::string("failed to forward part of ") + Traits::NAME + " request " + std::to_string(key.id) + " to " + describe(*host_key));
            for(const uint32_t position : positions)
                merged.statuses[position] = wire::StatusCode_NetworkError;
            continue;
        }
        host.pending.push_back(Pending{ key, positions });
        ++merged.hosts;
    }
    if(_debug)
        _debug(std::string("split ") + Traits::NAME + " request " + std::to_string(key.id) + " across " + std::to_string(merged.hosts) + " hosts");
    if(merged.hosts != 0)
        _requests.try_emplace(key, std::move(merged));
    else if(Traits::KIND == Kind::Query)
        RespondQuery(key.id, merged);
    else
        Respond(key, merged.statuses);
}


// Answers a split request once its last host has
void ActuationRouter::Settle(Requests::iterator request)
{
    if(--request->second.hosts != 0)
        return;
    const RequestKey key = request->first;
    Request done = std::move(request->second);
    _requests.erase(request);
    if(done.generation != _upstreamGeneration)
        return;
    if(key.kind == Kind::Query)
        RespondQuery(key.id, done);
    else
        Respond(key, done.statuses);
}


void ActuationRouter::Respond(const RequestKey &request, wire::StatusCode status, uint32_t knobs)
{
    Respond(request, std::vector<uint8_t>(knobs, status));
}


// A response without values: every query position gets an empty knob
void ActuationRouter::Respond(const RequestKey &request, const std::vector<uint8_t> &statuses)
{
    const bool ok = (request.kind == Kind::Query || !statuses.empty()) && all_ok(statuses);
    const wire::StatusCode status = ok ? wire::StatusCode_Ok : wire::StatusCode_Failed;
    _builder.Clear();
    if(request.kind == Kind::Query)
    {
        std::vector<flatbuffers::Offset<wire::Knob>> knobs;
        if(!statuses.empty())
            knobs.assign(statuses.size(), wire::CreateKnob(_builder));
        _builder.Finish(create_query_response(_builder, request.id, status, &knobs, &statuses));
        if(_builder.GetSize() > std::numeric_limits<uint16_t>::max())
        {
            _builder.Clear();
            _builder.Finish(create_query_response(_builder, request.id, wire::StatusCode_Failed));
        }
    }
    else
        _builder.Finish(wire::CreateActuationResponseDirect(_builder, request.id, status, &statuses));
    _send(_upstreamGeneration, response_type_of(request.kind), _builder.GetBufferPointer(), static_cast<uint16_t>(_builder.GetSize()));
}


// Finishes a split query's merged values; a knob whose status is not Ok is sent empty
void ActuationRouter::RespondQuery(uint64_t request_id, Request &merged)
{
    flatbuffers::FlatBufferBuilder &builder = *merged.values;
    std::optional<flatbuffers::Offset<wire::Knob>> empty;
    for(size_t index = 0; index < merged.knob_values.size(); ++index)
    {
        if(merged.statuses[index] == wire::StatusCode_Ok && !merged.knob_values[index].IsNull())
            continue;
        if(!empty)
            empty = wire::CreateKnob(builder);
        merged.knob_values[index] = *empty;
    }
    const wire::StatusCode status = all_ok(merged.statuses) ? wire::StatusCode_Ok : wire::StatusCode_Failed;
    builder.Finish(create_query_response(builder, request_id, status, &merged.knob_values, &merged.statuses));
    // The parts' values together can outgrow one payload; report those knobs as failed without values
    if(builder.GetSize() > std::numeric_limits<uint16_t>::max())
    {
        if(_debug)
            _debug("query response " + std::to_string(request_id) + " exceeds one payload; dropping its values");
        std::replace(merged.statuses.begin(), merged.statuses.end(), static_cast<uint8_t>(wire::StatusCode_Ok), static_cast<uint8_t>(wire::StatusCode_InternalError));
        Respond(RequestKey{ Kind::Query, request_id }, merged.statuses);
        return;
    }
    _send(_upstreamGeneration, PAYLOAD_TYPE_QUERY_RESPONSE_V1, builder.GetBufferPointer(), static_cast<uint16_t>(builder.GetSize()));
}

}
