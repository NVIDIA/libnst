// SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <string_view>
#include <vector>
#include "device_urn.h"
#include "nst_api.h"
#include "reading.h"
#include "snapshot.h"

namespace nst
{

class NstP;

class DeviceP final : public Device
{
public:
    DeviceP(NstP *nst, DeviceURN urn);

    void AddSensor(SensorInfo sensor) override;
    void RemoveSensor(int32_t sensor_id) override;
    void DispatchSensorManifest(const int32_t *sensor_ids, size_t count) override;
    std::optional<SchemaSensor> FindSensor(std::string_view instance, std::string_view name) const override;
    Reading *AcquireReading(int32_t sensor_id, Nst::Precision precision, uint16_t interval_ms = 0) override;
    void ReleaseReading(Reading *reading) override;
    Snapshot *AcquireSnapshot() override;
    void ReleaseSnapshot(Snapshot *snapshot) override;
    void SetPowerKnobs(KnobType type, std::vector<DeviceLocator> devices, PowerKnobCallback callback) override;
    void SetPowerKnobs(KnobType type, std::vector<DeviceLocator> devices, PowerKnobCallback callback, PowerKnobQueryCallback query) override;

private:
    friend class ReadingP;
    friend class SnapshotP;
    friend class NstP;

    bool IsEmpty() const;
    void Clear();

    NstP *_nst;
    DeviceURN _urn;
    std::vector<std::unique_ptr<ReadingP>> _readings;
    std::vector<std::unique_ptr<SnapshotP>> _snapshots;
};

}
