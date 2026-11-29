// SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <map>
#include <mutex>
#include <optional>
#include <string>
#include <tuple>
#include <vector>

namespace nst::gateway
{

struct ManifestDeviceKey
{
    uint32_t iana_id = 0;
    uint32_t schema_id = 0;
    uint64_t device_id = 0;

    friend bool operator<(const ManifestDeviceKey &lhs, const ManifestDeviceKey &rhs)
    {
        return std::tie(lhs.iana_id, lhs.schema_id, lhs.device_id) < std::tie(rhs.iana_id, rhs.schema_id, rhs.device_id);
    }
};

struct ManifestDeviceDetail
{
    std::array<std::optional<std::string>, 7> fields;

    friend bool operator<(const ManifestDeviceDetail &lhs, const ManifestDeviceDetail &rhs)
    {
        return lhs.fields < rhs.fields;
    }
};

struct ManifestMetadata
{
    uint8_t unit_type = 0;
    uint16_t unit_value = 0;
    std::optional<std::vector<uint8_t>> sensor_label;
    std::optional<ManifestDeviceDetail> device_detail;
    // The outer optional represents the table; the inner optional represents its path.
    std::optional<std::optional<std::string>> redfish_path;
};

class ManifestCache
{
public:
    struct Sensor
    {
        ManifestDeviceKey device;
        int32_t sensor_id = 0;
        uint8_t unit_type = 0;
        uint16_t unit_value = 0;
        std::optional<size_t> detail_index;
        std::optional<std::optional<std::string>> redfish_path;
        std::optional<std::vector<uint8_t>> sensor_label;
    };

    struct Snapshot
    {
        std::vector<ManifestDeviceDetail> details;
        std::vector<Sensor> sensors;
    };

    // Caches an NVIDIA sensor manifest payload and ignores others. Returns a diagnostic when the
    // manifest has no usable device URN.
    const char *Observe(uint32_t iana_id, uint32_t payload_type_id, const uint8_t *data, uint16_t size);
    Snapshot TakeSnapshot() const;
    // A manifest payload for sensors [begin, end), or nullopt when it exceeds maximum_size bytes
    static std::optional<std::vector<uint8_t>> BuildPayload(const Snapshot &snapshot, size_t begin, size_t end, size_t maximum_size);

private:
    struct CachedMetadata
    {
        uint8_t unit_type = 0;
        uint16_t unit_value = 0;
        const ManifestDeviceDetail *device_detail = nullptr;
        std::optional<std::optional<std::string>> redfish_path;
        std::optional<std::vector<uint8_t>> sensor_label;
    };

    void Update(const ManifestDeviceKey &device, int32_t sensor_id, ManifestMetadata metadata);

    mutable std::mutex _mutex;
    std::map<ManifestDeviceDetail, size_t> _details;
    std::map<ManifestDeviceKey, std::map<int32_t, CachedMetadata>> _devices;
};

}
