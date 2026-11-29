// SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include <cstdint>
#include <utility>
#include <vector>
#include "nst_api.h"
#include "protocol.h"

namespace nst
{

class DeviceP;

class SnapshotP final : public Snapshot
{
public:
    SnapshotP(DeviceP *device, uint64_t timestamp_ms)
        : _device(device)
        , _timestampMs(timestamp_ms)
    {
    }

    void AddValue(int32_t sensor_id, Reading::Precision value) override;

    bool IsEmpty() const;
    void Clear();
    flatbuffers::Offset<nst::protocol::Snapshot> BuildFB(flatbuffers::FlatBufferBuilder &builder) const;

private:
    DeviceP *_device;

    // Timestamp captured at acquisition; retained across reuse until the snapshot is released.
    uint64_t _timestampMs;

    // Captured values keyed by sensor_id (duplicate IDs overwrite).
    std::vector<std::pair<int32_t, Reading::Precision>> _values;
};

}
