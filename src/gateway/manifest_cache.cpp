// SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include "manifest_cache.h"
#include <cstring>
#include <flatbuffers/flatbuffers.h>
#include <limits>
#include <utility>
#include "nst_defs.h"
#include "v1/nst_generated.h"

namespace nst::gateway
{

namespace protocol = ::nst::schema::v1;

struct IncomingSensor
{
    ManifestDeviceKey device;
    int32_t sensor_id;
    ManifestMetadata metadata;
};

std::optional<std::string> copy_string(const flatbuffers::String *value)
{
    if(value == nullptr)
        return std::nullopt;
    return value->str();
}

const char *read_manifest(const uint8_t *data, uint16_t size, std::vector<IncomingSensor> &updates)
{
    if(size == 0)
        return nullptr;
    // Received payloads carry no alignment guarantee.
    std::vector<uint64_t> aligned((size + sizeof(uint64_t) - 1) / sizeof(uint64_t));
    std::memcpy(aligned.data(), data, size);
    const auto *bytes = reinterpret_cast<const uint8_t *>(aligned.data());
    flatbuffers::Verifier verifier(bytes, size);
    if(!verifier.VerifyBuffer<protocol::SensorManifest>(nullptr))
        return nullptr;

    const auto *manifest = flatbuffers::GetRoot<protocol::SensorManifest>(bytes);
    if(manifest->sensors() == nullptr)
        return nullptr;

    const size_t original_size = updates.size();
    for(const auto *sensor : *manifest->sensors())
    {
        if(sensor == nullptr || sensor->device_uuidv8() == nullptr)
        {
            updates.resize(original_size);
            return "sensor manifest contains a sensor without device_uuidv8";
        }

        const auto *urn = sensor->device_uuidv8();
        const auto &device_namespace = urn->namespace_();
        IncomingSensor update{
            { device_namespace.iana_id(), device_namespace.schema_id(), urn->device_id() },
            sensor->sensor_id(), {}
        };
        update.metadata.unit_type = static_cast<uint8_t>(sensor->unit_type());
        if(const auto *unit = sensor->unit_as_PLDMUnit())
            update.metadata.unit_value = static_cast<uint16_t>(unit->unit());
        else if(const auto *unit = sensor->unit_as_GPUMgmtUnit())
            update.metadata.unit_value = static_cast<uint16_t>(unit->unit());

        if(const auto *detail = sensor->device_detail())
        {
            ManifestDeviceDetail copy;
            copy.fields = { copy_string(detail->type()), copy_string(detail->id()), copy_string(detail->manufacturer()), copy_string(detail->model_name()), copy_string(detail->model_version()),
                copy_string(detail->serial_number()), copy_string(detail->hw_revision()) };
            update.metadata.device_detail = std::move(copy);
        }
        if(const auto *redfish = sensor->redfish_metadata())
            update.metadata.redfish_path = copy_string(redfish->path());
        if(const auto *label = sensor->sensor_label())
            update.metadata.sensor_label.emplace(label->begin(), label->end());

        updates.push_back(std::move(update));
    }
    return nullptr;
}

flatbuffers::Offset<flatbuffers::String> create_string(flatbuffers::FlatBufferBuilder &builder, const std::optional<std::string> &value)
{
    return value ? builder.CreateString(*value) : 0;
}

const char *ManifestCache::Observe(uint32_t iana_id, uint32_t payload_type_id, const uint8_t *data, uint16_t size)
{
    if(iana_id != IANA_NVIDIA_ID || payload_type_id != PAYLOAD_TYPE_SENSOR_MANIFEST_V1)
        return nullptr;

    std::vector<IncomingSensor> updates;
    const char *diagnostic = read_manifest(data, size, updates);
    if(updates.empty())
        return diagnostic;
    std::scoped_lock lock(_mutex);
    for(IncomingSensor &update : updates)
        Update(update.device, update.sensor_id, std::move(update.metadata));
    return diagnostic;
}

void ManifestCache::Update(const ManifestDeviceKey &device, int32_t sensor_id, ManifestMetadata metadata)
{
    auto [device_it, new_device] = _devices.try_emplace(device);
    auto detail_it = _details.end();
    try
    {
        if(metadata.device_detail)
            detail_it = _details.try_emplace(std::move(*metadata.device_detail), 0).first;
        CachedMetadata cached{ metadata.unit_type, metadata.unit_value, detail_it == _details.end() ? nullptr : &detail_it->first, std::move(metadata.redfish_path), std::move(metadata.sensor_label) };
        auto [sensor_it, new_sensor] = device_it->second.try_emplace(sensor_id, std::move(cached));
        const ManifestDeviceDetail *old_detail = new_sensor ? nullptr : sensor_it->second.device_detail;
        if(!new_sensor)
            sensor_it->second = std::move(cached);
        if(detail_it != _details.end())
            ++detail_it->second;
        if(old_detail)
        {
            auto old_detail_it = _details.find(*old_detail);
            if(--old_detail_it->second == 0)
                _details.erase(old_detail_it);
        }
    }
    catch(...)
    {
        if(new_device && device_it->second.empty())
            _devices.erase(device_it);
        if(detail_it != _details.end() && detail_it->second == 0)
            _details.erase(detail_it);
        throw;
    }
}

ManifestCache::Snapshot ManifestCache::TakeSnapshot() const
{
    std::scoped_lock lock(_mutex);
    Snapshot snapshot;
    std::map<const ManifestDeviceDetail *, size_t> detail_indexes;
    for(const auto &[device, sensors] : _devices)
    {
        for(const auto &[sensor_id, metadata] : sensors)
        {
            Sensor copy{ device, sensor_id, metadata.unit_type, metadata.unit_value, std::nullopt, metadata.redfish_path, metadata.sensor_label };
            if(metadata.device_detail)
            {
                auto [detail_index, new_detail] = detail_indexes.try_emplace(metadata.device_detail, snapshot.details.size());
                if(new_detail)
                    snapshot.details.push_back(*metadata.device_detail);
                copy.detail_index = detail_index->second;
            }
            snapshot.sensors.push_back(std::move(copy));
        }
    }
    return snapshot;
}

std::optional<std::vector<uint8_t>> ManifestCache::BuildPayload(const Snapshot &snapshot, size_t begin, size_t end, size_t maximum_size)
{
    flatbuffers::FlatBufferBuilder builder;
    std::vector<flatbuffers::Offset<protocol::Sensor>> sensors;
    sensors.reserve(end - begin);
    std::map<size_t, flatbuffers::Offset<protocol::DeviceDetail>> details;

    for(size_t index = begin; index < end; ++index)
    {
        const Sensor &sensor = snapshot.sensors[index];
        flatbuffers::Offset<void> unit;
        const auto unit_type = static_cast<protocol::Unit>(sensor.unit_type);
        if(unit_type == protocol::Unit_PLDMUnit)
            unit = protocol::CreatePLDMUnit(builder, static_cast<protocol::PLDMSensorUnits>(sensor.unit_value)).Union();
        else if(unit_type == protocol::Unit_GPUMgmtUnit)
            unit = protocol::CreateGPUMgmtUnit(builder, static_cast<protocol::GPUMgmtUnits>(sensor.unit_value)).Union();

        flatbuffers::Offset<protocol::DeviceDetail> detail;
        if(sensor.detail_index.has_value())
        {
            const auto [found, inserted] = details.try_emplace(*sensor.detail_index);
            if(inserted)
            {
                const auto &fields = snapshot.details[*sensor.detail_index].fields;
                found->second = protocol::CreateDeviceDetail(builder, create_string(builder, fields[0]), create_string(builder, fields[1]), create_string(builder, fields[2]),
                    create_string(builder, fields[3]), create_string(builder, fields[4]), create_string(builder, fields[5]), create_string(builder, fields[6]));
            }
            detail = found->second;
        }

        flatbuffers::Offset<protocol::RedfishSensorMetadata> redfish;
        if(sensor.redfish_path)
            redfish = protocol::CreateRedfishSensorMetadata(builder, create_string(builder, *sensor.redfish_path));

        const protocol::Namespace device_namespace(sensor.device.iana_id, sensor.device.schema_id);
        const protocol::DeviceURN urn(device_namespace, sensor.device.device_id);
        flatbuffers::Offset<flatbuffers::Vector<uint8_t>> label;
        if(sensor.sensor_label)
            label = builder.CreateVector(*sensor.sensor_label);

        sensors.push_back(protocol::CreateSensor(builder, sensor.sensor_id, &urn, label, unit_type, unit, detail, redfish));
    }

    builder.Finish(protocol::CreateSensorManifest(builder, builder.CreateVector(sensors)));
    if(builder.GetSize() > std::numeric_limits<uint16_t>::max() || builder.GetSize() > maximum_size)
        return std::nullopt;
    return std::vector<uint8_t>(builder.GetBufferPointer(), builder.GetBufferPointer() + builder.GetSize());
}

}
