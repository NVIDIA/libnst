// SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include <cstdint>
#include <stdexcept>
#include <string>
#include <vector>

namespace nstoscope
{

struct GpuInfo
{
    uint32_t index = 0;
    std::string uuid;
    std::string name;
    std::string serial;       // may be empty when NVML_ERROR_NOT_SUPPORTED
    std::string modelVersion; // VBIOS version; may be empty when NVML_ERROR_NOT_SUPPORTED
    std::string hwRevision;   // board part number; may be empty when NVML_ERROR_NOT_SUPPORTED
};

// Why a dedicated exception with an explicit "not supported" predicate: NVML
// returns NVML_ERROR_NOT_SUPPORTED for many per-feature queries on cards that
// don't expose them (e.g., consumer cards with no power telemetry). Callers
// (SensorRegistry capability probing) need to skip those without losing other
// errors, so we surface the distinction here.
class NvmlError : public std::runtime_error
{
public:
    NvmlError(int code, const std::string &what)
        : std::runtime_error(what)
        , mCode(code)
    {
    }

    int Code() const noexcept
    {
        return mCode;
    }

    bool IsNotSupported() const noexcept;

private:
    int mCode;
};

class NvmlInterface
{
public:
    virtual ~NvmlInterface() = default;

    virtual uint32_t DeviceGetCount() = 0;

    virtual GpuInfo GetGpuInfo(uint32_t index) = 0;

    virtual uint32_t DeviceGetUtilizationGpuPct(uint32_t index) = 0;

    virtual uint32_t DeviceGetPowerUsageMilliwatts(uint32_t index) = 0;

    virtual uint32_t DeviceGetTemperatureCelsius(uint32_t index) = 0;
};

} // namespace nstoscope
