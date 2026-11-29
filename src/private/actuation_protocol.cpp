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
CHECK_SCHEMA_MATCH(KnobType::GPU_POWER, wire::KnobType_GPUPower);
CHECK_SCHEMA_MATCH(wire::KnobType_CPUPower, wire::UKnob_CPUPowerKnob);
CHECK_SCHEMA_MATCH(wire::KnobType_GPUPower, wire::UKnob_GPUBasePowerWatts);
CHECK_SCHEMA_MATCH(wire::KnobType_GPUWPS, wire::UKnob_GPUWPSKnob);
CHECK_SCHEMA_MATCH(wire::KnobType_FirmwareVersion, wire::UKnob_FirmwareVersionKnob);
CHECK_SCHEMA_MATCH(ActuationStatus::OK, wire::ActuationStatusCode_Ok);
CHECK_SCHEMA_MATCH(ActuationStatus::FAILED, wire::ActuationStatusCode_Failed);
CHECK_SCHEMA_MATCH(ActuationStatus::INVALID_VALUE, wire::ActuationStatusCode_InvalidValue);
CHECK_SCHEMA_MATCH(ActuationStatus::AUTH_ERROR, wire::ActuationStatusCode_AuthError);
CHECK_SCHEMA_MATCH(ActuationStatus::NETWORK_ERROR, wire::ActuationStatusCode_NetworkError);
CHECK_SCHEMA_MATCH(ActuationStatus::KNOB_MANIFEST_CHANGED, wire::ActuationStatusCode_KnobManifestChanged);
CHECK_SCHEMA_MATCH(ActuationStatus::UNSUPPORTED, wire::ActuationStatusCode_Unsupported);
CHECK_SCHEMA_MATCH(ActuationStatus::INVALID_KNOB, wire::ActuationStatusCode_InvalidKnob);
CHECK_SCHEMA_MATCH(ActuationStatus::INTERNAL_ERROR, wire::ActuationStatusCode_InternalError);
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


template<typename PowerKnob>
static wire::ActuationStatusCode apply_power_knob(const ActuationState &state, KnobType type, const PowerKnob *knob)
{
    if(!knob || !knob->device())
        return wire::ActuationStatusCode_InvalidKnob;
    const wire::DeviceLocator &wire_device = *knob->device();
    const auto knobs = state.devices.find(from_wire(wire_device.device_urn()));
    if(knobs == state.devices.end())
        return wire::ActuationStatusCode_InvalidKnob;
    const auto registered = knobs->second.find(type);
    if(registered == knobs->second.end())
        return wire::ActuationStatusCode_Unsupported;

    const DeviceLocator device = from_wire(wire_device);
    const auto &devices = registered->second.devices;
    if(!std::binary_search(devices.begin(), devices.end(), device))
        return wire::ActuationStatusCode_InvalidKnob;
    return static_cast<wire::ActuationStatusCode>(registered->second.callback(device, knob->value()));
}


static wire::ActuationStatusCode apply_knob(const ActuationState &state, const wire::Knob &knob)
{
    switch(knob.knob_type())
    {
    case wire::UKnob_CPUPowerKnob:
        return apply_power_knob(state, KnobType::CPU_POWER, knob.knob_as_CPUPowerKnob());
    case wire::UKnob_GPUBasePowerWatts:
        return apply_power_knob(state, KnobType::GPU_POWER, knob.knob_as_GPUBasePowerWatts());
    default:
        return wire::ActuationStatusCode_Unsupported;
    }
}


std::optional<std::vector<uint8_t>> encode_actuation_response(uint64_t request_id, const std::vector<uint8_t> &knob_statuses)
{
    const bool all_ok = std::all_of(knob_statuses.begin(), knob_statuses.end(), [](uint8_t status) { return status == wire::ActuationStatusCode_Ok; });
    const wire::ActuationStatusCode status = all_ok ? wire::ActuationStatusCode_Ok : wire::ActuationStatusCode_Failed;
    flatbuffers::FlatBufferBuilder builder;
    builder.Finish(wire::CreateActuationResponseDirect(builder, request_id, status, &knob_statuses));
    // Defensive: one status byte per knob keeps a response smaller than its request
    if(builder.GetSize() > ACTUATION_MAX_PAYLOAD_SIZE)
        return std::nullopt;
    return std::vector<uint8_t>(builder.GetBufferPointer(), builder.GetBufferPointer() + builder.GetSize());
}


std::optional<ActuationRequest> ActuationRequest::Parse(uint32_t iana_id, uint32_t payload_type_id, const uint8_t *data, size_t size)
{
    if(iana_id != IANA_NVIDIA_ID || payload_type_id != PAYLOAD_TYPE_ACTUATION_REQUEST_V1)
        return std::nullopt;

    // Transports deliver payloads without alignment; FlatBuffers reads scalars in place
    ActuationRequest request;
    request._payload.assign(data, data + size);
    flatbuffers::Verifier verifier(request._payload.data(), request._payload.size());
    if(!verifier.VerifyBuffer<wire::ActuationRequest>(nullptr))
        return std::nullopt;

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


ActuationStatus ActuationRequest::ApplyKnob(const ActuationState &state, size_t index) const
{
    const auto *knobs = flatbuffers::GetRoot<wire::ActuationRequest>(_payload.data())->knobs();
    return static_cast<ActuationStatus>(apply_knob(state, *knobs->Get(static_cast<flatbuffers::uoffset_t>(index))));
}


std::optional<std::vector<uint8_t>> handle_actuation_payload(const ActuationState &state, uint32_t iana_id, uint32_t payload_type_id, const uint8_t *data, size_t size)
{
    const auto request = ActuationRequest::Parse(iana_id, payload_type_id, data, size);
    if(!request)
        return std::nullopt;
    std::vector<uint8_t> statuses;
    for(size_t index = 0; index < request->KnobCount(); ++index)
        statuses.push_back(static_cast<uint8_t>(request->ApplyKnob(state, index)));
    return encode_actuation_response(request->RequestID(), statuses);
}

}
