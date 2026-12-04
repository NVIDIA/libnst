// SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include "fixtures.h"
#include <array>
#include <chrono>
#include <cstring>
#include <stdexcept>
#include "aggregation.h"

namespace nst::bench
{
namespace
{
namespace protocol = nst::schema::v1;
constexpr uint32_t METADATA_IANA = 0xffffffffU;
constexpr uint32_t METADATA_TYPE = 0x42454e43U;
constexpr std::array<uint8_t, 16> SYSTEM_UUID{ 0, 0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77, 0x88, 0x99, 0xaa, 0xbb, 0xcc, 0xdd, 0xee, 0xff };

void append_payload(std::vector<uint8_t> &packet, uint32_t iana, uint32_t type, const uint8_t *data, size_t size)
{
    if(size > UINT16_MAX)
        throw std::invalid_argument("telemetry payload exceeds 65535 bytes");
    const PayloadHeader header{ iana, type, static_cast<uint16_t>(size) };
    const auto *bytes = reinterpret_cast<const uint8_t *>(&header);
    packet.insert(packet.end(), bytes, bytes + sizeof(header));
    packet.insert(packet.end(), data, data + size);
}
}

uint64_t monotonic_ns()
{
    return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

uint64_t source_device_id(uint32_t source)
{
    const uint64_t device_id = static_cast<uint64_t>(source) + 1;
    return ((device_id >> 6U) << 8U) | 0x80U | (device_id & 0x3FU);
}


Fixture make_fixture(size_t sensors, uint32_t source)
{
    if(sensors == 0 || sensors > UINT16_MAX)
        throw std::invalid_argument("sensor count must be between 1 and 65535");
    Fixture fixture;
    const ContainerHeader header{
        { 'T', 'E', 'L' },
        CONTAINER_VERSION
    };
    const auto *bytes = reinterpret_cast<const uint8_t *>(&header);
    fixture.data.assign(bytes, bytes + sizeof(header));
    flatbuffers::FlatBufferBuilder builder;
    std::vector<flatbuffers::Offset<protocol::Reading>> readings;
    readings.reserve(sensors);
    for(size_t sensor = 0; sensor < sensors; ++sensor)
    {
        const double initial = static_cast<double>(sensor);
        const auto instance = protocol::CreateInstanceReadingsFloat64(builder, 65536, 1, 0, builder.CreateVector(&initial, 1));
        const auto instances = protocol::CreateInstanceReadingsArrayFloat64(builder, builder.CreateVector(&instance, 1));
        readings.push_back(
            protocol::CreateReading(builder, static_cast<int32_t>(sensor), protocol::WindowReadings_NONE, 0, protocol::InstanceReadings_InstanceReadingsArrayFloat64, instances.Union()));
    }
    const protocol::DeviceURN urn(protocol::Namespace(IANA_NVIDIA_ID, 0x00800000), source_device_id(source));
    builder.Finish(protocol::CreateTimeseries(builder, &urn, builder.CreateVector(readings)));
    const size_t payload_start = fixture.data.size() + sizeof(PayloadHeader);
    const auto *timeseries = flatbuffers::GetRoot<protocol::Timeseries>(builder.GetBufferPointer());
    for(const auto *reading : *timeseries->readings())
    {
        const auto *values = reading->instances_as_InstanceReadingsArrayFloat64()->items()->Get(0)->values();
        fixture.value_offsets.push_back(payload_start + reinterpret_cast<const uint8_t *>(values->Data()) - builder.GetBufferPointer());
    }
    append_payload(fixture.data, IANA_OCP_ID, PAYLOAD_TYPE_TIMESERIES_V1, builder.GetBufferPointer(), builder.GetSize());
    fixture.metadata_offset = fixture.data.size() + sizeof(PayloadHeader);
    const Metadata metadata;
    append_payload(fixture.data, METADATA_IANA, METADATA_TYPE, reinterpret_cast<const uint8_t *>(&metadata), sizeof(metadata));
    if(fixture.data.size() > 65507)
        throw std::invalid_argument("telemetry packet exceeds IPv4 UDP datagram limit");
    return fixture;
}

void update_fixture(Fixture &fixture, const Metadata &metadata)
{
    for(size_t sensor = 0; sensor < fixture.value_offsets.size(); ++sensor)
    {
        const double value = static_cast<double>(metadata.sequence) + static_cast<double>(sensor);
        std::memcpy(fixture.data.data() + fixture.value_offsets[sensor], &value, sizeof(value));
    }
    std::memcpy(fixture.data.data() + fixture.metadata_offset, &metadata, sizeof(metadata));
}

bool read_metadata(const uint8_t *data, size_t size, Metadata &metadata)
{
    if(size < sizeof(ContainerHeader) || std::memcmp(data, NST_CONTAINER_ID.data(), NST_CONTAINER_ID.size()) != 0 || data[3] != CONTAINER_VERSION)
        return false;
    size_t cursor = sizeof(ContainerHeader);
    bool found = false;
    while(cursor < size)
    {
        if(size - cursor < sizeof(PayloadHeader))
            return false;
        PayloadHeader header;
        std::memcpy(&header, data + cursor, sizeof(header));
        cursor += sizeof(header);
        if(header.payload_size > size - cursor)
            return false;
        if(header.iana_id == METADATA_IANA && header.payload_type_id == METADATA_TYPE)
        {
            if(found || header.payload_size != sizeof(metadata))
                return false;
            std::memcpy(&metadata, data + cursor, sizeof(metadata));
            found = true;
        }
        cursor += header.payload_size;
    }
    return found && metadata.magic == METADATA_MAGIC;
}

std::vector<uint8_t> expected_output(const Fixture &fixture, bool aggregate)
{
    if(!aggregate)
        return fixture.data;
    // The gateway aggregates each payload on its own; keep them in one container to compare as before
    gateway::Aggregator aggregator(SYSTEM_UUID);
    std::vector<uint8_t> output(fixture.data.begin(), fixture.data.begin() + sizeof(ContainerHeader));
    for(size_t cursor = sizeof(ContainerHeader); cursor < fixture.data.size();)
    {
        PayloadHeader header;
        std::memcpy(&header, fixture.data.data() + cursor, sizeof(header));
        cursor += sizeof(header);
        const auto result = aggregator.Aggregate(header.iana_id, header.payload_type_id, fixture.data.data() + cursor, header.payload_size);
        if(result.data == nullptr)
            throw std::invalid_argument(result.reason);
        const PayloadHeader aggregated{ result.iana_id, result.payload_type_id, result.size };
        const auto *bytes = reinterpret_cast<const uint8_t *>(&aggregated);
        output.insert(output.end(), bytes, bytes + sizeof(aggregated));
        output.insert(output.end(), result.data, result.data + result.size);
        cursor += header.payload_size;
    }
    return output;
}

bool verify_output(size_t sensors, const uint8_t *data, size_t size, bool aggregate)
{
    Metadata metadata;
    if(!read_metadata(data, size, metadata))
        return false;
    auto fixture = make_fixture(sensors, metadata.source);
    update_fixture(fixture, metadata);
    const auto expected = expected_output(fixture, aggregate);
    if(size != expected.size() || std::memcmp(data, expected.data(), size) != 0)
        return false;
    size_t cursor = sizeof(ContainerHeader);
    while(cursor < size)
    {
        PayloadHeader header;
        std::memcpy(&header, data + cursor, sizeof(header));
        cursor += sizeof(header);
        if((header.iana_id == IANA_OCP_ID && header.payload_type_id == PAYLOAD_TYPE_TIMESERIES_V1)
            || (header.iana_id == IANA_NVIDIA_ID && header.payload_type_id == PAYLOAD_TYPE_AGGREGATE_TIMESERIES_V1))
        {
            std::vector<uint64_t> aligned((header.payload_size + 7) / 8);
            std::memcpy(aligned.data(), data + cursor, header.payload_size);
            flatbuffers::Verifier verifier(reinterpret_cast<const uint8_t *>(aligned.data()), header.payload_size);
            const bool valid =
                header.payload_type_id == PAYLOAD_TYPE_TIMESERIES_V1 ? verifier.VerifyBuffer<protocol::Timeseries>(nullptr) : verifier.VerifyBuffer<protocol::AggregateSystemReadings>(nullptr);
            if(!valid)
                return false;
        }
        cursor += header.payload_size;
    }
    return true;
}
}
