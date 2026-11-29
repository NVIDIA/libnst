// SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include <memory>
#include "NvmlInterface.h"

namespace nstoscope
{

// Production NvmlInterface backed by libnvidia-ml. RAII-owns nvmlInit_v2 /
// nvmlShutdown and caches nvmlDevice_t handles by index on construction.
class NvmlClient final : public NvmlInterface
{
public:
    NvmlClient();
    ~NvmlClient() override;

    NvmlClient(const NvmlClient &) = delete;
    NvmlClient &operator=(const NvmlClient &) = delete;

    uint32_t DeviceGetCount() override;
    GpuInfo GetGpuInfo(uint32_t index) override;
    uint32_t DeviceGetUtilizationGpuPct(uint32_t index) override;
    uint32_t DeviceGetPowerUsageMilliwatts(uint32_t index) override;
    uint32_t DeviceGetTemperatureCelsius(uint32_t index) override;

    // Convenience: enumerate all GPUs into GpuInfo records (used by main.cpp).
    std::vector<GpuInfo> Enumerate();

private:
    struct Impl;
    std::unique_ptr<Impl> mImpl;
};

} // namespace nstoscope
