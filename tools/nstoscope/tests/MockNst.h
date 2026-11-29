// SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include <nst_api.h>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

namespace nstoscope::testing
{

struct MockReading final : nst::Reading
{
    void AddWindowReading(const nst::WindowReading &) override {}
    void AddValue(Precision) override {}
};

struct MockSnapshot final : nst::Snapshot
{
    void AddValue(int32_t, nst::Reading::Precision) override {}
};

struct MockDevice final : nst::Device
{
    bool failAcquireReading = false;
    bool failAcquireSnapshot = false;

    nst::Reading *AcquireReading(int32_t, nst::Nst::Precision, uint16_t = 0) override
    {
        if(failAcquireReading)
        {
            return nullptr;
        }
        return new MockReading();
    }

    void ReleaseReading(nst::Reading *reading) override
    {
        delete reading;
    }

    nst::Snapshot *AcquireSnapshot() override
    {
        if(failAcquireSnapshot)
        {
            return nullptr;
        }
        return new MockSnapshot();
    }

    void ReleaseSnapshot(nst::Snapshot *snapshot) override
    {
        delete snapshot;
    }

    void AddSensor(nst::SensorInfo) override {}

    void RemoveSensor(int32_t) override {}
};

struct MockNst final : nst::Nst
{
    void SetConfig(nst::ConfigKey, nst::ConfigValue) override {}

    nst::ConfigValue GetConfig(nst::ConfigKey) const override
    {
        return false;
    }

    nst::Device *AddDevice(uint32_t, uint32_t, uint64_t) override
    {
        return &device;
    }

    void RemoveDevice(nst::Device *) override {}

    void AddRawPayload(uint32_t, uint32_t, const uint8_t *, uint16_t) override {}

    bool Dispatch() override
    {
        return true;
    }

    void DispatchManifest() override {}

    MockDevice device;
};

} // namespace nstoscope::testing
