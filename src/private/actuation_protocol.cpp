// SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include "actuation_protocol.h"
#include <algorithm>
#include <cstring>
#include <utility>
#include <v1/actuation_generated.h>
#include "nst_defs.h"
#include "throw_error.h"

namespace nst
{

namespace wire = nst::actuation::v1;

#define CHECK_SCHEMA_MATCH(cpp_enum, wire_enum) static_assert(static_cast<int>(cpp_enum) == static_cast<int>(wire_enum), #cpp_enum " must match " #wire_enum)
CHECK_SCHEMA_MATCH(KnobType::CPU_POWER, wire::KnobType_CPUPower);
CHECK_SCHEMA_MATCH(KnobType::GPU_POWER, wire::KnobType_GPUBasePower);
CHECK_SCHEMA_MATCH(wire::KnobType_CPUPower, wire::UKnob_CPUPowerKnob);
CHECK_SCHEMA_MATCH(wire::KnobType_GPUBasePower, wire::UKnob_GPUBasePowerWatts);
CHECK_SCHEMA_MATCH(wire::KnobType_GPUWPS, wire::UKnob_GPUWPSKnob);
CHECK_SCHEMA_MATCH(wire::KnobType_FirmwareVersion, wire::UKnob_FirmwareVersionKnob);
CHECK_SCHEMA_MATCH(ActuationStatus::OK, wire::StatusCode_Ok);
CHECK_SCHEMA_MATCH(ActuationStatus::FAILED, wire::StatusCode_Failed);
CHECK_SCHEMA_MATCH(ActuationStatus::INVALID_VALUE, wire::StatusCode_InvalidValue);
CHECK_SCHEMA_MATCH(ActuationStatus::AUTH_ERROR, wire::StatusCode_AuthError);
CHECK_SCHEMA_MATCH(ActuationStatus::NETWORK_ERROR, wire::StatusCode_NetworkError);
CHECK_SCHEMA_MATCH(ActuationStatus::KNOB_MANIFEST_CHANGED, wire::StatusCode_KnobManifestChanged);
CHECK_SCHEMA_MATCH(ActuationStatus::UNSUPPORTED, wire::StatusCode_Unsupported);
CHECK_SCHEMA_MATCH(ActuationStatus::INVALID_KNOB, wire::StatusCode_InvalidKnob);
CHECK_SCHEMA_MATCH(ActuationStatus::INTERNAL_ERROR, wire::StatusCode_InternalError);
#undef CHECK_SCHEMA_MATCH


// Packs the same 16 bytes as the telemetry DeviceURN struct: iana_id, schema_id, device_id
static wire::UUID to_wire(const DeviceURN &urn)
{
    return wire::UUID((static_cast<uint64_t>(urn.schema_id) << 32U) | urn.iana_id, urn.device_id);
}


static DeviceURN from_wire(const wire::UUID &uuid)
{
    return DeviceURN{ static_cast<uint32_t>(uuid.high()), static_cast<uint32_t>(uuid.high() >> 32U), uuid.low() };
}


static wire::DeviceLocator to_wire(const DeviceURN &urn, const DeviceLocator &device)
{
    wire::UUID uuid;
    static_assert(sizeof(uuid) == sizeof(device.uuid));
    memcpy(&uuid, device.uuid.data(), sizeof(uuid));
    return wire::DeviceLocator(to_wire(urn), uuid, device.index);
}


static DeviceLocator from_wire(const wire::DeviceLocator &device)
{
    DeviceLocator result{ {}, device.index() };
    memcpy(result.uuid.data(), &device.uuid(), result.uuid.size());
    return result;
}


std::shared_ptr<const ActuationState> make_actuation_state(std::map<DeviceURN, DeviceKnobs> devices)
{
    auto state = std::make_shared<ActuationState>();
    state->devices = std::move(devices);

    flatbuffers::FlatBufferBuilder builder;
    std::vector<flatbuffers::Offset<wire::KnobDescriptor>> descriptors;
    for(const auto &[urn, knobs] : state->devices)
    {
        for(const auto &[type, power_knobs] : knobs)
        {
            for(const DeviceLocator &device : power_knobs.devices)
            {
                const wire::DeviceLocator wire_device = to_wire(urn, device);
                descriptors.push_back(wire::CreateKnobDescriptor(builder, static_cast<wire::KnobType>(type), &wire_device));
            }
        }
    }
    builder.Finish(wire::CreateActuationAnnouncementDirect(builder, &descriptors));
    if(builder.GetSize() > ACTUATION_MAX_PAYLOAD_SIZE)
        throw_error("actuation announcement of {} bytes exceeds the {} byte payload limit", builder.GetSize(), ACTUATION_MAX_PAYLOAD_SIZE);
    state->announcement.assign(builder.GetBufferPointer(), builder.GetBufferPointer() + builder.GetSize());
    return state;
}


/// A requested knob resolved against the registered knobs
struct RegisteredKnob
{
    const PowerKnobs *knobs = nullptr; ///< null when status says why it is not registered
    DeviceLocator device{};
    wire::StatusCode status = wire::StatusCode_Ok;
};


static RegisteredKnob find_knob(const ActuationState &state, KnobType type, const wire::DeviceLocator *wire_device)
{
    if(!wire_device)
        return { nullptr, {}, wire::StatusCode_InvalidKnob };
    const auto knobs = state.devices.find(from_wire(wire_device->device_urn()));
    if(knobs == state.devices.end())
        return { nullptr, {}, wire::StatusCode_InvalidKnob };
    const auto registered = knobs->second.find(type);
    if(registered == knobs->second.end())
        return { nullptr, {}, wire::StatusCode_Unsupported };

    const DeviceLocator device = from_wire(*wire_device);
    const auto &devices = registered->second.devices;
    if(!std::binary_search(devices.begin(), devices.end(), device))
        return { nullptr, {}, wire::StatusCode_InvalidKnob };
    return { &registered->second, device, wire::StatusCode_Ok };
}


static KnobResult from_status(wire::StatusCode status)
{
    return KnobResult{ static_cast<ActuationStatus>(status), 0 };
}


template<typename PowerKnob>
static KnobResult apply_power_knob(const ActuationState &state, KnobType type, const PowerKnob *knob)
{
    if(!knob)
        return from_status(wire::StatusCode_InvalidKnob);
    const RegisteredKnob registered = find_knob(state, type, knob->device());
    if(!registered.knobs)
        return from_status(registered.status);
    if(!registered.knobs->callback)
        return from_status(wire::StatusCode_Unsupported);
    return KnobResult{ registered.knobs->callback(registered.device, knob->value()), 0 };
}


static KnobResult apply_knob(const ActuationState &state, const wire::Knob &knob)
{
    switch(knob.knob_type())
    {
    case wire::UKnob_CPUPowerKnob:
        return apply_power_knob(state, KnobType::CPU_POWER, knob.knob_as_CPUPowerKnob());
    case wire::UKnob_GPUBasePowerWatts:
        return apply_power_knob(state, KnobType::GPU_POWER, knob.knob_as_GPUBasePowerWatts());
    default:
        return from_status(wire::StatusCode_Unsupported);
    }
}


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


static KnobResult query_knob(const ActuationState &state, const wire::KnobDescriptor &query)
{
    KnobType type;
    switch(query.type())
    {
    case wire::KnobType_CPUPower:
        type = KnobType::CPU_POWER;
        break;
    case wire::KnobType_GPUBasePower:
        type = KnobType::GPU_POWER;
        break;
    default:
        return from_status(wire::StatusCode_Unsupported);
    }
    const RegisteredKnob registered = find_knob(state, type, query.device());
    if(!registered.knobs)
        return from_status(registered.status);
    if(!registered.knobs->query)
        return from_status(wire::StatusCode_Unsupported);
    KnobResult result;
    result.status = registered.knobs->query(registered.device, result.watts);
    if(result.status != ActuationStatus::OK)
        result.watts = 0;
    return result;
}


static wire::StatusCode overall_status(const std::vector<uint8_t> &knob_statuses)
{
    const bool all_ok = std::all_of(knob_statuses.begin(), knob_statuses.end(), [](uint8_t status) { return status == wire::StatusCode_Ok; });
    return all_ok ? wire::StatusCode_Ok : wire::StatusCode_Failed;
}


static std::vector<uint8_t> statuses_of(const std::vector<KnobResult> &results)
{
    std::vector<uint8_t> statuses;
    statuses.reserve(results.size());
    for(const KnobResult &result : results)
        statuses.push_back(static_cast<uint8_t>(result.status));
    return statuses;
}


static std::optional<std::vector<uint8_t>> finish(const flatbuffers::FlatBufferBuilder &builder)
{
    if(builder.GetSize() > ACTUATION_MAX_PAYLOAD_SIZE)
        return std::nullopt;
    return std::vector<uint8_t>(builder.GetBufferPointer(), builder.GetBufferPointer() + builder.GetSize());
}


// Transports deliver payloads without alignment; FlatBuffers reads scalars in place
template<typename Root>
static std::optional<std::vector<uint8_t>> verified_copy(const uint8_t *data, size_t size)
{
    std::vector<uint8_t> payload(data, data + size);
    flatbuffers::Verifier verifier(payload.data(), payload.size());
    if(!verifier.VerifyBuffer<Root>(nullptr))
        return std::nullopt;
    return payload;
}


std::optional<std::vector<uint8_t>> encode_actuation_response(uint64_t request_id, const std::vector<uint8_t> &knob_statuses)
{
    flatbuffers::FlatBufferBuilder builder;
    builder.Finish(wire::CreateActuationResponseDirect(builder, request_id, overall_status(knob_statuses), &knob_statuses));
    // Defensive: one status byte per knob keeps a response smaller than its request
    return finish(builder);
}


std::optional<ActuationRequest> ActuationRequest::Parse(uint32_t iana_id, uint32_t payload_type_id, const uint8_t *data, size_t size)
{
    if(iana_id != IANA_NVIDIA_ID || payload_type_id != PAYLOAD_TYPE_ACTUATION_REQUEST_V1)
        return std::nullopt;
    auto payload = verified_copy<wire::ActuationRequest>(data, size);
    if(!payload)
        return std::nullopt;
    ActuationRequest request;
    request._payload = std::move(*payload);
    return request;
}


uint64_t ActuationRequest::RequestID() const
{
    return flatbuffers::GetRoot<wire::ActuationRequest>(_payload.data())->request_id();
}


size_t ActuationRequest::KnobCount() const
{
    const auto *knobs = flatbuffers::GetRoot<wire::ActuationRequest>(_payload.data())->knobs();
    return knobs ? knobs->size() : 0;
}


KnobResult ActuationRequest::Execute(const ActuationState &state, size_t index) const
{
    const auto *knobs = flatbuffers::GetRoot<wire::ActuationRequest>(_payload.data())->knobs();
    return apply_knob(state, *knobs->Get(static_cast<flatbuffers::uoffset_t>(index)));
}


std::optional<std::vector<uint8_t>> ActuationRequest::Response(const std::vector<KnobResult> &results) const
{
    return encode_actuation_response(RequestID(), statuses_of(results));
}


std::optional<QueryRequest> QueryRequest::Parse(uint32_t iana_id, uint32_t payload_type_id, const uint8_t *data, size_t size)
{
    if(iana_id != IANA_NVIDIA_ID || payload_type_id != PAYLOAD_TYPE_QUERY_REQUEST_V1)
        return std::nullopt;
    auto payload = verified_copy<wire::QueryRequest>(data, size);
    if(!payload)
        return std::nullopt;
    QueryRequest request;
    request._payload = std::move(*payload);
    return request;
}


uint64_t QueryRequest::RequestID() const
{
    return flatbuffers::GetRoot<wire::QueryRequest>(_payload.data())->request_id();
}


size_t QueryRequest::KnobCount() const
{
    const auto *requests = flatbuffers::GetRoot<wire::QueryRequest>(_payload.data())->requests();
    return requests ? requests->size() : 0;
}


KnobResult QueryRequest::Execute(const ActuationState &state, size_t index) const
{
    const auto *requests = flatbuffers::GetRoot<wire::QueryRequest>(_payload.data())->requests();
    return query_knob(state, *requests->Get(static_cast<flatbuffers::uoffset_t>(index)));
}


std::optional<std::vector<uint8_t>> QueryRequest::Response(const std::vector<KnobResult> &results) const
{
    const auto *requests = flatbuffers::GetRoot<wire::QueryRequest>(_payload.data())->requests();
    const uint64_t request_id = RequestID();
    flatbuffers::FlatBufferBuilder builder;
    std::vector<flatbuffers::Offset<wire::Knob>> knobs;
    knobs.reserve(results.size());
    for(size_t index = 0; index < results.size(); ++index)
    {
        const KnobResult &result = results[index];
        const wire::KnobDescriptor *query = requests->Get(static_cast<flatbuffers::uoffset_t>(index));
        if(result.status != ActuationStatus::OK)
            knobs.push_back(wire::CreateKnob(builder));
        else if(query->type() == wire::KnobType_CPUPower)
            knobs.push_back(wire::CreateKnob(builder, wire::UKnob_CPUPowerKnob, wire::CreateCPUPowerKnob(builder, query->device(), result.watts).Union()));
        else
            knobs.push_back(wire::CreateKnob(builder, wire::UKnob_GPUBasePowerWatts, wire::CreateGPUBasePowerWatts(builder, query->device(), result.watts).Union()));
    }
    std::vector<uint8_t> statuses = statuses_of(results);
    builder.Finish(create_query_response(builder, request_id, overall_status(statuses), &knobs, &statuses));
    if(builder.GetSize() > ACTUATION_MAX_PAYLOAD_SIZE)
    {
        builder.Clear();
        std::fill(knobs.begin(), knobs.end(), wire::CreateKnob(builder));
        std::replace(statuses.begin(), statuses.end(), static_cast<uint8_t>(wire::StatusCode_Ok), static_cast<uint8_t>(wire::StatusCode_InternalError));
        builder.Finish(create_query_response(builder, request_id, wire::StatusCode_Failed, &knobs, &statuses));
        if(builder.GetSize() > ACTUATION_MAX_PAYLOAD_SIZE)
        {
            builder.Clear();
            builder.Finish(create_query_response(builder, request_id, wire::StatusCode_Failed));
        }
    }
    return finish(builder);
}


template<typename Request>
static std::optional<std::vector<uint8_t>> handle_payload(const ActuationState &state, uint32_t iana_id, uint32_t payload_type_id, const uint8_t *data, size_t size)
{
    const auto request = Request::Parse(iana_id, payload_type_id, data, size);
    if(!request)
        return std::nullopt;
    std::vector<KnobResult> results;
    for(size_t index = 0; index < request->KnobCount(); ++index)
        results.push_back(request->Execute(state, index));
    return request->Response(results);
}


std::optional<std::vector<uint8_t>> handle_actuation_payload(const ActuationState &state, uint32_t iana_id, uint32_t payload_type_id, const uint8_t *data, size_t size)
{
    return handle_payload<ActuationRequest>(state, iana_id, payload_type_id, data, size);
}


std::optional<std::vector<uint8_t>> handle_query_payload(const ActuationState &state, uint32_t iana_id, uint32_t payload_type_id, const uint8_t *data, size_t size)
{
    return handle_payload<QueryRequest>(state, iana_id, payload_type_id, data, size);
}

}
