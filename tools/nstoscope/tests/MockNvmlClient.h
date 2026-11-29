// SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include <cstdint>
#include <stdexcept>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>
#include "NvmlInterface.h"

namespace nstoscope::testing
{

// Scriptable in-memory NvmlInterface used by tests. Each method consults a
// per-(gpu, kind) override map; missing entries return the default canned value.
class MockNvmlClient final : public NvmlInterface
{
public:
    enum class Kind
    {
        Utilization,
        Power,
        Temperature
    };

    void AddGpu(GpuInfo info)
    {
        mGpus.push_back(std::move(info));
    }

    void SetUtilization(uint32_t index, uint32_t pct)
    {
        mUtil[index] = pct;
    }

    void SetPowerMilliwatts(uint32_t index, uint32_t mw)
    {
        mPower[index] = mw;
    }

    void SetTemperatureCelsius(uint32_t index, uint32_t c)
    {
        mTemp[index] = c;
    }

    // Configure a method to throw NvmlError(code) for a given GPU. Used to
    // simulate NVML_ERROR_NOT_SUPPORTED (use code = 3) and other errors.
    void SetThrow(uint32_t index, Kind kind, int code)
    {
        mThrows[std::make_pair(index, kind)] = code;
    }

    // Configure Sample-time failures that are not NvmlError (exercises generic catch paths).
    void SetSampleRuntimeError(uint32_t index, Kind kind, bool enabled = true)
    {
        if(enabled)
        {
            mRuntimeErrors.insert(std::make_pair(index, kind));
        }
        else
        {
            mRuntimeErrors.erase(std::make_pair(index, kind));
        }
    }

    uint32_t DeviceGetCount() override
    {
        return static_cast<uint32_t>(mGpus.size());
    }

    GpuInfo GetGpuInfo(uint32_t index) override
    {
        if(index >= mGpus.size())
        {
            throw std::out_of_range("MockNvmlClient: bad index");
        }
        auto info = mGpus[index];
        info.index = index;
        return info;
    }

    uint32_t DeviceGetUtilizationGpuPct(uint32_t index) override
    {
        ThrowIfConfigured(index, Kind::Utilization);
        auto it = mUtil.find(index);
        return it == mUtil.end() ? 42u : it->second;
    }

    uint32_t DeviceGetPowerUsageMilliwatts(uint32_t index) override
    {
        ThrowIfConfigured(index, Kind::Power);
        auto it = mPower.find(index);
        return it == mPower.end() ? 123456u : it->second;
    }

    uint32_t DeviceGetTemperatureCelsius(uint32_t index) override
    {
        ThrowIfConfigured(index, Kind::Temperature);
        auto it = mTemp.find(index);
        return it == mTemp.end() ? 60u : it->second;
    }

private:
    void ThrowIfConfigured(uint32_t index, Kind kind)
    {
        if(mRuntimeErrors.count(std::make_pair(index, kind)) > 0)
        {
            throw std::runtime_error("MockNvmlClient configured runtime error");
        }
        auto it = mThrows.find(std::make_pair(index, kind));
        if(it != mThrows.end())
        {
            throw NvmlError(it->second, "MockNvmlClient configured to throw");
        }
    }

    struct PairHash
    {
        std::size_t operator()(const std::pair<uint32_t, Kind> &p) const noexcept
        {
            return std::hash<uint64_t>{}((static_cast<uint64_t>(p.first) << 8) | static_cast<uint8_t>(p.second));
        }
    };

    std::vector<GpuInfo> mGpus;
    std::unordered_map<uint32_t, uint32_t> mUtil;
    std::unordered_map<uint32_t, uint32_t> mPower;
    std::unordered_map<uint32_t, uint32_t> mTemp;
    std::unordered_map<std::pair<uint32_t, Kind>, int, PairHash> mThrows;
    std::unordered_set<std::pair<uint32_t, Kind>, PairHash> mRuntimeErrors;
};

} // namespace nstoscope::testing
