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

class NstUnitTest;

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
    friend class ::NstUnitTest;
    friend class ReadingP;
    friend class SnapshotP;
    friend class NstP;

    bool IsEmpty() const;
    void Clear();
    void MarkPendingLocked(ReadingP *reading);

    NstP *_nst;
    DeviceURN _urn;
    // Position in NstP::_devices order; keeps NstP::_pending_devices in the same order
    uint64_t _sequence = 0;
    // True while the device is listed in NstP::_pending_devices
    bool _pending = false;
    std::vector<std::unique_ptr<ReadingP>> _readings;
    // Readings that may hold buffered values, in _readings order. Every path that buffers a value in a
    // reading lists it here, so building and clearing a device is proportional to what it has buffered.
    std::vector<ReadingP *> _pending_readings;
    uint64_t _next_reading_sequence = 0;
    std::vector<std::unique_ptr<SnapshotP>> _snapshots;
    // The Timeseries payload of the buffered values, empty when nothing is buffered. Meaningful only
    // while _payload_valid; every change to the buffered values clears the flag and NstP builds the
    // payload again when it next needs it.
    std::vector<uint8_t> _payload;
    bool _payload_valid = false;
};

}
