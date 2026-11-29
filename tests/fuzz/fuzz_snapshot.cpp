// SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <stdexcept>
#include <string>
#include "nst_api.h"
#include "nst_defs.h"

namespace
{

constexpr uint32_t kDeviceSchemaId = 1;
constexpr uint64_t kDeviceId = 1;

// Consume bytes from the buffer and add one typed value to the snapshot. The precision selects which
// variant alternative (and therefore which on-wire SnapshotValue union) is exercised.
void add_typed_value(nst::Snapshot *snapshot, int32_t sensor_id, nst::Nst::Precision precision, const uint8_t *data, size_t size, size_t &offset)
{
    switch(precision)
    {
    case nst::Nst::Precision::INT16:
    {
        if(offset + sizeof(int16_t) > size)
            return;
        int16_t val;
        memcpy(&val, data + offset, sizeof(val));
        offset += sizeof(val);
        snapshot->AddValue(sensor_id, val);
        break;
    }
    case nst::Nst::Precision::UINT16:
    {
        if(offset + sizeof(uint16_t) > size)
            return;
        uint16_t val;
        memcpy(&val, data + offset, sizeof(val));
        offset += sizeof(val);
        snapshot->AddValue(sensor_id, val);
        break;
    }
    case nst::Nst::Precision::INT32:
    {
        if(offset + sizeof(int32_t) > size)
            return;
        int32_t val;
        memcpy(&val, data + offset, sizeof(val));
        offset += sizeof(val);
        snapshot->AddValue(sensor_id, val);
        break;
    }
    case nst::Nst::Precision::UINT32:
    {
        if(offset + sizeof(uint32_t) > size)
            return;
        uint32_t val;
        memcpy(&val, data + offset, sizeof(val));
        offset += sizeof(val);
        snapshot->AddValue(sensor_id, val);
        break;
    }
    case nst::Nst::Precision::FLOAT32:
    {
        if(offset + sizeof(float) > size)
            return;
        float val;
        memcpy(&val, data + offset, sizeof(val));
        offset += sizeof(val);
        snapshot->AddValue(sensor_id, val);
        break;
    }
    case nst::Nst::Precision::FLOAT64:
    {
        if(offset + sizeof(double) > size)
            return;
        double val;
        memcpy(&val, data + offset, sizeof(val));
        offset += sizeof(val);
        snapshot->AddValue(sensor_id, val);
        break;
    }
    case nst::Nst::Precision::BYTE:
    {
        if(offset + 1 > size)
            return;
        uint8_t val = data[offset++];
        snapshot->AddValue(sensor_id, val);
        break;
    }
    case nst::Nst::Precision::BOOL:
    {
        if(offset + 1 > size)
            return;
        bool val = (data[offset++] & 1) != 0;
        snapshot->AddValue(sensor_id, val);
        break;
    }
    case nst::Nst::Precision::INT64:
    {
        if(offset + sizeof(int64_t) > size)
            return;
        int64_t val;
        memcpy(&val, data + offset, sizeof(val));
        offset += sizeof(val);
        snapshot->AddValue(sensor_id, val);
        break;
    }
    case nst::Nst::Precision::UINT64:
    {
        if(offset + sizeof(uint64_t) > size)
            return;
        uint64_t val;
        memcpy(&val, data + offset, sizeof(val));
        offset += sizeof(val);
        snapshot->AddValue(sensor_id, val);
        break;
    }
    default:
        break;
    }
}

} // namespace

extern "C" int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
    // value_count (1) + at least one (sensor_id, type) tuple header (5)
    if(size < sizeof(int32_t) + 2)
        return 0;

    size_t offset = 0;
    uint8_t value_count = data[offset++];

    auto nst = nst::Nst::Create();
    if(!nst)
        return 0;

    try
    {
        nst->SetConfig(nst::ConfigKey::ENDPOINT_URL, std::string("udp://127.0.0.1:19122"));
        nst->SetConfig(nst::ConfigKey::ACTIVE, true);
        nst::Device *device = nst->AddDevice(nst::IANA_NVIDIA_ID, kDeviceSchemaId, kDeviceId);

        nst::Snapshot *snapshot = device->AcquireSnapshot();
        if(!snapshot)
            return 0;

        for(uint8_t i = 0; i < value_count && offset + sizeof(int32_t) + 1 <= size; ++i)
        {
            int32_t sensor_id;
            memcpy(&sensor_id, data + offset, sizeof(sensor_id));
            offset += sizeof(sensor_id);

            uint8_t precision_byte = data[offset++];
            auto precision = static_cast<nst::Nst::Precision>(precision_byte % static_cast<uint8_t>(nst::Nst::Precision::COUNT));

            add_typed_value(snapshot, sensor_id, precision, data, size, offset);
        }

        nst->Dispatch();

        // Exercise the clear-and-reuse path: any trailing bytes populate the same snapshot again.
        if(offset + sizeof(int32_t) + 1 <= size)
        {
            int32_t sensor_id;
            memcpy(&sensor_id, data + offset, sizeof(sensor_id));
            offset += sizeof(sensor_id);

            uint8_t precision_byte = data[offset++];
            auto precision = static_cast<nst::Nst::Precision>(precision_byte % static_cast<uint8_t>(nst::Nst::Precision::COUNT));

            add_typed_value(snapshot, sensor_id, precision, data, size, offset);
            nst->Dispatch();
        }

        device->ReleaseSnapshot(snapshot);
    }
    catch(const std::exception &)
    {
    }

    return 0;
}
