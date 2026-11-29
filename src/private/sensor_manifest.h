// SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include <cstddef>
#include <cstdint>
#include <mutex>
#include <vector>
#include "device_urn.h"
#include "nst_api.h"

namespace nst
{

class NetworkTransport;

/**
 * @class SensorManifestManager
 * @brief Thread-safe storage and batched sending of sensor manifest
 */
class SensorManifestManager
{
public:
    SensorManifestManager() = default;
    ~SensorManifestManager() = default;

    void AddSensor(const DeviceURN &urn, SensorInfo sensor);
    void RemoveSensor(const DeviceURN &urn, int32_t sensor_id);
    void RemoveDevice(const DeviceURN &urn);

    /**
     * @brief Build and dispatch manifest in batches, each dispatch not exceeding packet_size
     */
    void SendManifest(NetworkTransport &transport, uint64_t packet_size);

    /**
     * @brief Build and dispatch the given sensors of one device in batches, each dispatch not exceeding packet_size
     * @throws std::runtime_error if a sensor ID was not added for the device; nothing is sent then
     */
    void SendSensors(NetworkTransport &transport, uint64_t packet_size, const DeviceURN &urn, const int32_t *sensor_ids, size_t count);

    bool IsEmpty() const;

private:
    struct DeviceSensors
    {
        DeviceURN urn;
        std::vector<SensorInfo> sensors;
    };

    mutable std::mutex _mutex;
    std::vector<DeviceSensors> _devices;

    /**
     * @brief Build the SensorManifest FlatBuffer payload for sensors [start, end)
     */
    static std::vector<uint8_t> BuildManifestPayload(const std::vector<DeviceSensors> &devices, size_t start, size_t end);

    /// True when the payload fits a dispatch of packet_size bytes
    static bool PayloadFits(const std::vector<uint8_t> &payload, uint64_t packet_size);

    /**
     * @brief Dispatch every sensor of snapshot in batches, each dispatch not exceeding packet_size
     */
    static void SendDevices(NetworkTransport &transport, uint64_t packet_size, const std::vector<DeviceSensors> &snapshot);
};

} // namespace nst
