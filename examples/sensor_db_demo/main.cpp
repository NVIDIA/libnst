// SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include <cstdint>
#include <exception>
#include <fmt/format.h>
#include <string>
#include <variant>
#include "nst_api.h"

// The HMC device of libnst/schema_db/nvidia-5703.json: its schema ID binds it to root instance HMC_0
static constexpr uint32_t NVIDIA_IANA_ID = 5703;
static constexpr uint32_t HMC_SCHEMA_ID = 393473;
static constexpr uint64_t HMC_DEVICE_ID = 1;


int main(int argc, char *argv[])
{
    // Usage: sensor_db_demo [database.bin] [instance] [sensor name]
    const std::string path = argc > 1 ? argv[1] : "/usr/share/libnst/nvidia-5703.bin";
    const std::string instance = argc > 2 ? argv[2] : "GPU_1";
    const std::string name = argc > 3 ? argv[3] : "temp";

    try
    {
        auto nst = nst::Nst::Create();
        nst->SetSchemaDatabase(nst::SchemaDatabase::Load(path));
        nst->SetConfig(nst::ConfigKey::ENDPOINT_URL, std::string("udp://127.0.0.1:9091"));
        nst->SetConfig(nst::ConfigKey::ACTIVE, true);
        auto *device = nst->AddDevice(NVIDIA_IANA_ID, HMC_SCHEMA_ID, HMC_DEVICE_ID);

        // Resolve once at setup, then stream by sensor ID as usual
        const auto sensor = device->FindSensor(instance, name);
        if(!sensor)
        {
            fmt::print(stderr, "no active sensor '{}' at instance '{}'\n", name, instance);
            return 1;
        }
        fmt::print("instance:  {}\n", instance.empty() ? "(root)" : instance);
        fmt::print("name:      {}\n", name);
        fmt::print("sensor id: {}\n", sensor->sensor_id);
        fmt::print("type:      {}\n", static_cast<int>(sensor->precision));
        if(const auto *pldm = std::get_if<nst::PLDMSensorUnits>(&sensor->unit))
            fmt::print("unit:      pldm {}\n", static_cast<int>(*pldm));
        else
            fmt::print("unit:      gpumgmt {}\n", static_cast<int>(std::get<nst::GPUMgmtUnits>(sensor->unit)));

        if(sensor->precision != nst::Nst::Precision::FLOAT32)
        {
            fmt::print(stderr, "sensor_db_demo requires a float32 sensor\n");
            return 1;
        }
        auto *reading = device->AcquireReading(sensor->sensor_id, sensor->precision);
        reading->AddValue(42.5F);
        const bool dispatched = nst->Dispatch();
        device->ReleaseReading(reading);
        fmt::print("dispatched: {}\n", dispatched);
        if(!dispatched)
            return 1;
    }
    catch(const std::exception &error)
    {
        fmt::print(stderr, "error: {}\n", error.what());
        return 1;
    }
    return 0;
}
