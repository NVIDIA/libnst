// SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include <cstdint>
#include <nst_api.h>
#include <string>
#include <vector>
#include "NvmlInterface.h"

namespace nstoscope
{

enum class SensorKind
{
    Utilization,
    Power,
    Temperature
};

struct SensorEntry
{
    uint16_t sensorId = 0;  // libnst sensor identifier (matches manifest and readings/snapshot)
    std::string sensorName; // Human-readable name, e.g. "GPU-aaaa.utilization"
    nst::SensorUnit unit = nst::PLDMSensorUnits::None;
    SensorKind kind = SensorKind::Utilization;
    uint32_t gpuIndex = 0;
    std::string gpuUuid;
    std::string gpuName;
    std::string gpuSerial;
    std::string gpuModelVersion;
    std::string gpuHwRevision;
};

// Builds the per-GPU sensor list, probing each (GPU, kind) tuple at construction
// time. Sensors that probe with NVML_ERROR_NOT_SUPPORTED are skipped silently
// (logged once at INFO) so the manifest only advertises what we can actually
// publish. Sensor IDs are assigned sequentially starting at 1.
class SensorRegistry
{
public:
    SensorRegistry(NvmlInterface &nvml, const std::vector<GpuInfo> &gpus);

    const std::vector<SensorEntry> &Entries() const noexcept
    {
        return mEntries;
    }

    // Reads the live value for the entry. Throws NvmlError on failure (callers in
    // the poll loop catch and continue).
    float Sample(const SensorEntry &entry);

    // Builds a libnst SensorInfo for the entry, including DeviceDetail.
    nst::SensorInfo BuildSensorInfo(const SensorEntry &entry) const;

    // Stable name format: "<UUID>.<suffix>".
    static std::string MakeSensorName(const std::string &uuid, SensorKind kind);

    // Maps a sensor kind to the libnst unit sent on the wire.
    static nst::SensorUnit UnitFor(SensorKind kind);

private:
    bool Probe(NvmlInterface &nvml, const GpuInfo &gpu, SensorKind kind) const;

    NvmlInterface &mNvml;
    std::vector<SensorEntry> mEntries;
    uint16_t mNextSensorId = 1;
};

} // namespace nstoscope
