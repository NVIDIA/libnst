// SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include "aggregation.h"
#include <cstring>

namespace nst::gateway
{
namespace
{

namespace protocol = ::nst::schema::v1;
constexpr size_t FLATBUFFER_ALIGNMENT = alignof(uint64_t);

bool is_telemetry(uint32_t iana_id, uint32_t payload_type_id)
{
    return (iana_id == IANA_OCP_ID && payload_type_id == PAYLOAD_TYPE_TIMESERIES_V1) || (iana_id == IANA_NVIDIA_ID && payload_type_id == PAYLOAD_TYPE_AGGREGATE_TIMESERIES_V1);
}

bool verify_payload(const uint8_t *data, size_t size, uint32_t type)
{
    flatbuffers::Verifier::Options options;
    // Reserve the outer aggregate and union table within the verifier's
    // default depth limit so the resulting payload is verifiable too.
    options.max_depth -= 2;
    flatbuffers::Verifier verifier(data, size, options);
    if(type == PAYLOAD_TYPE_TIMESERIES_V1)
        return verifier.VerifyBuffer<protocol::Timeseries>(nullptr);
    return verifier.VerifyBuffer<protocol::AggregateSystemReadings>(nullptr);
}

}

Aggregator::Aggregator(std::array<uint8_t, 16> uuid, flatbuffers::Allocator *allocator)
    : _uuid(uuid)
    , _builder(STORAGE_SIZE, allocator)
{
    // FlatBuffers allocates lazily. Acquire its backing storage before the
    // receive loop, then retain it through Clear() for every datagram.
    _builder.PushElement<uint64_t>(0);
    _builder.Clear();
}

AggregationResult Aggregator::Aggregate(uint32_t iana_id, uint32_t payload_type_id, const uint8_t *data, uint16_t size)
{
    const AggregationResult unchanged{ iana_id, payload_type_id, data, size, nullptr };
    if(!is_telemetry(iana_id, payload_type_id))
        return unchanged;

    const uint8_t *aligned = data;
    if(reinterpret_cast<uintptr_t>(data) % FLATBUFFER_ALIGNMENT != 0)
    {
        std::memcpy(_scratch.data(), data, size);
        aligned = _scratch.data();
    }
    if(!verify_payload(aligned, size, payload_type_id))
        return { iana_id, payload_type_id, data, size, "invalid telemetry FlatBuffer or excessive nesting" };

    // Copy the complete buffer, including any shared vtables and
    // unknown fields. Internal relative offsets survive relocation.
    _builder.Clear();
    _builder.PreAlign(size, FLATBUFFER_ALIGNMENT);
    _builder.PushBytes(data, size);
    const flatbuffers::Offset<void> root(_builder.GetSize() - flatbuffers::ReadScalar<flatbuffers::uoffset_t>(aligned));
    const auto type = payload_type_id == PAYLOAD_TYPE_TIMESERIES_V1 ? protocol::AggregateReadingValue_Timeseries : protocol::AggregateReadingValue_AggregateSystemReadings;
    const auto reading = protocol::CreateAggregateReading(_builder, type, root);
    const auto uuid = _builder.CreateVector(_uuid.data(), _uuid.size());
    const auto readings = _builder.CreateVector(&reading, 1);
    _builder.Finish(protocol::CreateAggregateSystemReadings(_builder, uuid, readings));
    if(_builder.GetSize() > std::numeric_limits<uint16_t>::max())
        return { iana_id, payload_type_id, nullptr, 0, "type 3 payload exceeds 65535 bytes" };
    return { IANA_NVIDIA_ID, PAYLOAD_TYPE_AGGREGATE_TIMESERIES_V1, _builder.GetBufferPointer(), static_cast<uint16_t>(_builder.GetSize()), nullptr };
}

}
