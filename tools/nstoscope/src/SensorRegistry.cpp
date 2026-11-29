// SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include "SensorRegistry.h"
#include <array>
#include <sstream>
#include "Logging.h"

namespace nstoscope
{

namespace
{

constexpr std::string_view SuffixFor(SensorKind kind)
{
    switch(kind)
    {
    case SensorKind::Utilization:
        return "utilization";
    case SensorKind::Power:
        return "power";
    case SensorKind::Temperature:
        return "temperature";
    }
    return "unknown";
}

} // namespace

nst::SensorUnit SensorRegistry::UnitFor(SensorKind kind)
{
    switch(kind)
    {
    case SensorKind::Utilization:
        return nst::PLDMSensorUnits::Percentage;
    case SensorKind::Power:
        return nst::PLDMSensorUnits::Watts;
    case SensorKind::Temperature:
        return nst::PLDMSensorUnits::DegreesC;
    }
    return nst::PLDMSensorUnits::None;
}

std::string SensorRegistry::MakeSensorName(const std::string &uuid, SensorKind kind)
{
    std::ostringstream os;
    os << uuid << '.' << SuffixFor(kind);
    return os.str();
}

SensorRegistry::SensorRegistry(NvmlInterface &nvml, const std::vector<GpuInfo> &gpus)
    : mNvml(nvml)
{
    constexpr std::array<SensorKind, 3> kinds{ SensorKind::Utilization, SensorKind::Power, SensorKind::Temperature };
    for(const auto &gpu : gpus)
    {
        for(auto kind : kinds)
        {
            if(!Probe(nvml, gpu, kind))
            {
                continue;
            }
            SensorEntry entry;
            entry.sensorId = mNextSensorId++;
            entry.sensorName = MakeSensorName(gpu.uuid, kind);
            entry.unit = SensorRegistry::UnitFor(kind);
            entry.kind = kind;
            entry.gpuIndex = gpu.index;
            entry.gpuUuid = gpu.uuid;
            entry.gpuName = gpu.name;
            entry.gpuSerial = gpu.serial;
            entry.gpuModelVersion = gpu.modelVersion;
            entry.gpuHwRevision = gpu.hwRevision;
            mEntries.push_back(std::move(entry));
        }
    }
}

bool SensorRegistry::Probe(NvmlInterface &nvml, const GpuInfo &gpu, SensorKind kind) const
{
    try
    {
        switch(kind)
        {
        case SensorKind::Utilization:
            (void)nvml.DeviceGetUtilizationGpuPct(gpu.index);
            break;
        case SensorKind::Power:
            (void)nvml.DeviceGetPowerUsageMilliwatts(gpu.index);
            break;
        case SensorKind::Temperature:
            (void)nvml.DeviceGetTemperatureCelsius(gpu.index);
            break;
        }
        return true;
    }
    catch(const NvmlError &e)
    {
        if(e.IsNotSupported())
        {
            std::ostringstream os;
            os << "Skipping unsupported sensor: gpu=" << gpu.index << " uuid=" << gpu.uuid << " kind=" << SuffixFor(kind);
            LogInfo(os.str());
            return false;
        }
        throw;
    }
}

float SensorRegistry::Sample(const SensorEntry &entry)
{
    switch(entry.kind)
    {
    case SensorKind::Utilization:
        return static_cast<float>(mNvml.DeviceGetUtilizationGpuPct(entry.gpuIndex));
    case SensorKind::Power:
        return static_cast<float>(mNvml.DeviceGetPowerUsageMilliwatts(entry.gpuIndex)) / 1000.0f;
    case SensorKind::Temperature:
        return static_cast<float>(mNvml.DeviceGetTemperatureCelsius(entry.gpuIndex));
    }
    return 0.0f;
}

nst::SensorInfo SensorRegistry::BuildSensorInfo(const SensorEntry &entry) const
{
    nst::SensorInfo info;
    info.sensor_id = entry.sensorId;
    info.unit = entry.unit;

    nst::DeviceDetail detail;
    detail.type = "GPU";
    detail.id = entry.gpuUuid;
    detail.manufacturer = "NVIDIA";
    // libnst requires model_name to be non-empty. NVML always returns a
    // device name on supported hardware; fall back to "NVIDIA GPU" defensively.
    detail.model_name = entry.gpuName.empty() ? "NVIDIA GPU" : entry.gpuName;
    detail.serial_number = entry.gpuSerial;
    detail.model_version = entry.gpuModelVersion;
    detail.hw_revision = entry.gpuHwRevision;
    info.device_detail = std::move(detail);
    return info;
}

} // namespace nstoscope
