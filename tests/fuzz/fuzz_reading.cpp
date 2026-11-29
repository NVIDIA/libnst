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

}

extern "C" int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
    if(size < sizeof(int32_t) + 2)
        return 0;

    size_t offset = 0;

    uint8_t precision_byte = data[offset++];
    int32_t sensor_id;
    memcpy(&sensor_id, data + offset, sizeof(sensor_id));
    offset += sizeof(sensor_id);
    uint8_t value_count = data[offset++];

    auto precision = static_cast<nst::Nst::Precision>(precision_byte % static_cast<uint8_t>(nst::Nst::Precision::COUNT));

    auto nst = nst::Nst::Create();
    if(!nst)
        return 0;

    try
    {
        nst->SetConfig(nst::ConfigKey::ENDPOINT_URL, std::string("udp://127.0.0.1:19121"));
        nst->SetConfig(nst::ConfigKey::ACTIVE, true);
        nst::Device *device = nst->AddDevice(nst::IANA_NVIDIA_ID, kDeviceSchemaId, kDeviceId);

        nst::Reading *reading = device->AcquireReading(sensor_id, precision);
        if(!reading)
            return 0;

        for(uint8_t i = 0; i < value_count && offset < size; ++i)
        {
            switch(precision)
            {
            case nst::Nst::Precision::INT16:
            {
                if(offset + sizeof(int16_t) > size)
                    break;
                int16_t val;
                memcpy(&val, data + offset, sizeof(val));
                offset += sizeof(val);
                reading->AddValue(val);
                break;
            }
            case nst::Nst::Precision::UINT16:
            {
                if(offset + sizeof(uint16_t) > size)
                    break;
                uint16_t val;
                memcpy(&val, data + offset, sizeof(val));
                offset += sizeof(val);
                reading->AddValue(val);
                break;
            }
            case nst::Nst::Precision::INT32:
            {
                if(offset + sizeof(int32_t) > size)
                    break;
                int32_t val;
                memcpy(&val, data + offset, sizeof(val));
                offset += sizeof(val);
                reading->AddValue(val);
                break;
            }
            case nst::Nst::Precision::UINT32:
            {
                if(offset + sizeof(uint32_t) > size)
                    break;
                uint32_t val;
                memcpy(&val, data + offset, sizeof(val));
                offset += sizeof(val);
                reading->AddValue(val);
                break;
            }
            case nst::Nst::Precision::FLOAT32:
            {
                if(offset + sizeof(float) > size)
                    break;
                float val;
                memcpy(&val, data + offset, sizeof(val));
                offset += sizeof(val);
                reading->AddValue(val);
                break;
            }
            case nst::Nst::Precision::FLOAT64:
            {
                if(offset + sizeof(double) > size)
                    break;
                double val;
                memcpy(&val, data + offset, sizeof(val));
                offset += sizeof(val);
                reading->AddValue(val);
                break;
            }
            case nst::Nst::Precision::BYTE:
            {
                if(offset + sizeof(uint8_t) > size)
                    break;
                uint8_t val = data[offset++];
                reading->AddValue(val);
                break;
            }
            case nst::Nst::Precision::BOOL:
            {
                if(offset + sizeof(uint8_t) > size)
                    break;
                bool val = (data[offset++] & 1) != 0;
                reading->AddValue(val);
                break;
            }
            case nst::Nst::Precision::INT64:
            {
                if(offset + sizeof(int64_t) > size)
                    break;
                int64_t val;
                memcpy(&val, data + offset, sizeof(val));
                offset += sizeof(val);
                reading->AddValue(val);
                break;
            }
            case nst::Nst::Precision::UINT64:
            {
                if(offset + sizeof(uint64_t) > size)
                    break;
                uint64_t val;
                memcpy(&val, data + offset, sizeof(val));
                offset += sizeof(val);
                reading->AddValue(val);
                break;
            }
            default:
                break;
            }
        }

        if(offset + sizeof(nst::WindowReading) <= size)
        {
            nst::WindowReading window;
            memcpy(&window, data + offset, sizeof(window));
            reading->AddWindowReading(window);
        }

        nst->Dispatch();
        device->ReleaseReading(reading);
    }
    catch(const std::exception &)
    {
    }

    return 0;
}
