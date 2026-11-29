// SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include "sensor_manifest.h"
#include <algorithm>
#include <cstring>
#include <flatbuffers/flatbuffers.h>
#include <limits>
#include <vector>
#include "network_transport.h"
#include "nst_defs.h"
#include "protocol.h"
#include "throw_error.h"

namespace nst
{

namespace
{

/**
 * @brief Build the Sensor.unit union from a SensorUnit
 * @details A `PLDMSensorUnits` value is emitted as a PLDMUnit; a `GPUMgmtUnits` value as a GPUMgmtUnit.
 */
std::pair<nst::protocol::Unit, flatbuffers::Offset<void>> BuildUnit(flatbuffers::FlatBufferBuilder &builder, const SensorUnit &sensor_unit)
{
    if(const auto *pldm = std::get_if<PLDMSensorUnits>(&sensor_unit))
    {
        auto unit = nst::protocol::CreatePLDMUnit(builder, static_cast<nst::protocol::PLDMSensorUnits>(*pldm));
        return { nst::protocol::Unit_PLDMUnit, unit.Union() };
    }

    auto gpu_mgmt = std::get<GPUMgmtUnits>(sensor_unit);
    auto unit = nst::protocol::CreateGPUMgmtUnit(builder, static_cast<nst::protocol::GPUMgmtUnits>(gpu_mgmt));
    return { nst::protocol::Unit_GPUMgmtUnit, unit.Union() };
}

} // namespace

void SensorManifestManager::AddSensor(const DeviceURN &urn, SensorInfo sensor)
{
    std::scoped_lock lock(_mutex);
    auto device = std::find_if(_devices.begin(), _devices.end(), [&urn](const DeviceSensors &entry) { return entry.urn == urn; });
    if(device == _devices.end())
    {
        DeviceSensors entry{ urn, {} };
        entry.sensors.push_back(std::move(sensor));
        _devices.push_back(std::move(entry));
        return;
    }

    auto existing = std::find_if(device->sensors.begin(), device->sensors.end(), [&sensor](const SensorInfo &entry) { return entry.sensor_id == sensor.sensor_id; });
    if(existing != device->sensors.end())
        *existing = std::move(sensor);
    else
        device->sensors.push_back(std::move(sensor));
}

void SensorManifestManager::RemoveSensor(const DeviceURN &urn, int32_t sensor_id)
{
    std::scoped_lock lock(_mutex);
    auto device = std::find_if(_devices.begin(), _devices.end(), [&urn](const DeviceSensors &entry) { return entry.urn == urn; });
    if(device == _devices.end())
        return;

    device->sensors.erase(std::remove_if(device->sensors.begin(), device->sensors.end(), [sensor_id](const SensorInfo &sensor) { return sensor.sensor_id == sensor_id; }), device->sensors.end());
    if(device->sensors.empty())
        _devices.erase(device);
}

void SensorManifestManager::RemoveDevice(const DeviceURN &urn)
{
    std::scoped_lock lock(_mutex);
    _devices.erase(std::remove_if(_devices.begin(), _devices.end(), [&urn](const DeviceSensors &entry) { return entry.urn == urn; }), _devices.end());
}

bool SensorManifestManager::IsEmpty() const
{
    std::scoped_lock lock(_mutex);
    return _devices.empty();
}

std::vector<uint8_t> SensorManifestManager::BuildManifestPayload(const std::vector<DeviceSensors> &devices, size_t start, size_t end)
{
    flatbuffers::FlatBufferBuilder builder(1024);
    std::vector<flatbuffers::Offset<nst::protocol::Sensor>> sensor_offsets;

    size_t sensor_index = 0;
    for(const auto &device : devices)
    {
        for(const auto &sensor : device.sensors)
        {
            if(sensor_index >= end)
                break;
            if(sensor_index++ < start)
                continue;

            flatbuffers::Offset<nst::protocol::DeviceDetail> device_detail_fb = 0;
            if(sensor.device_detail.has_value())
            {
                const auto &dd = *sensor.device_detail;
                if(dd.model_name.empty())
                    throw_error("device_detail.model_name is required when device_detail is present");
                device_detail_fb = nst::protocol::CreateDeviceDetailDirect(builder, dd.type.empty() ? nullptr : dd.type.c_str(), dd.id.empty() ? nullptr : dd.id.c_str(),
                    dd.manufacturer.empty() ? nullptr : dd.manufacturer.c_str(), dd.model_name.c_str(), dd.model_version.empty() ? nullptr : dd.model_version.c_str(),
                    dd.serial_number.empty() ? nullptr : dd.serial_number.c_str(), dd.hw_revision.empty() ? nullptr : dd.hw_revision.c_str());
            }
            flatbuffers::Offset<nst::protocol::RedfishSensorMetadata> redfish_fb = 0;
            if(sensor.redfish_metadata.has_value() && !sensor.redfish_metadata->path.empty())
                redfish_fb = nst::protocol::CreateRedfishSensorMetadataDirect(builder, sensor.redfish_metadata->path.c_str());
            auto [unit_type, unit_fb] = BuildUnit(builder, sensor.unit);
            nst::protocol::Namespace device_namespace(device.urn.iana_id, device.urn.schema_id);
            nst::protocol::DeviceURN device_urn(device_namespace, device.urn.device_id);
            auto sensor_fb = nst::protocol::CreateSensor(builder, sensor.sensor_id, &device_urn, 0, unit_type, unit_fb, device_detail_fb, redfish_fb);
            sensor_offsets.push_back(sensor_fb);
        }
        if(sensor_index >= end)
            break;
    }

    auto sensors_vec = builder.CreateVector(sensor_offsets);
    auto manifest = nst::protocol::CreateSensorManifest(builder, sensors_vec);
    builder.Finish(manifest);

    return std::vector<uint8_t>(builder.GetBufferPointer(), builder.GetBufferPointer() + builder.GetSize());
}

bool SensorManifestManager::PayloadFits(const std::vector<uint8_t> &payload, uint64_t packet_size)
{
    return payload.size() <= std::numeric_limits<uint16_t>::max() && sizeof(ContainerHeader) + sizeof(PayloadHeader) + payload.size() <= packet_size;
}

void SensorManifestManager::SendManifest(NetworkTransport &transport, uint64_t packet_size)
{
    std::vector<DeviceSensors> snapshot;
    {
        std::scoped_lock lock(_mutex);
        snapshot = _devices;
    }
    SendDevices(transport, packet_size, snapshot);
}

void SensorManifestManager::SendSensors(NetworkTransport &transport, uint64_t packet_size, const DeviceURN &urn, const int32_t *sensor_ids, size_t count)
{
    std::vector<DeviceSensors> selected(1, DeviceSensors{ urn, {} });
    {
        std::scoped_lock lock(_mutex);
        auto device = std::find_if(_devices.begin(), _devices.end(), [&urn](const DeviceSensors &entry) { return entry.urn == urn; });
        if(device == _devices.end())
            throw_error("no sensors were added to the device");
        for(size_t i = 0; i < count; ++i)
        {
            const int32_t sensor_id = sensor_ids[i];
            auto sensor = std::find_if(device->sensors.begin(), device->sensors.end(), [sensor_id](const SensorInfo &entry) { return entry.sensor_id == sensor_id; });
            if(sensor == device->sensors.end())
                throw_error("sensor {} was not added to the device", sensor_id);
            selected.front().sensors.push_back(*sensor);
        }
    }
    SendDevices(transport, packet_size, selected);
}

void SensorManifestManager::SendDevices(NetworkTransport &transport, uint64_t packet_size, const std::vector<DeviceSensors> &snapshot)
{
    size_t batch_start = 0;
    size_t n = 0;
    for(const auto &device : snapshot)
        n += device.sensors.size();

    const auto dispatch = [&transport](const std::vector<uint8_t> &payload)
    {
        if(!transport.AddPayload(IANA_OCP_ID, PAYLOAD_TYPE_SENSOR_MANIFEST_V1, payload.data(), static_cast<uint16_t>(payload.size())))
            throw_error("sensor manifest payload does not fit the transport packet");
        transport.DispatchPayloads();
    };

    while(batch_start < n)
    {
        // try building the entire remaining manifest into one payload
        std::vector<uint8_t> payload = BuildManifestPayload(snapshot, batch_start, n);
        if(PayloadFits(payload, packet_size))
        {
            dispatch(payload);
            batch_start = n;
            continue;
        }
        // Full batch too large; binary search for largest batch that fits
        size_t low = batch_start + 1;
        size_t high = n - 1;
        size_t best_end = batch_start;
        while(low <= high)
        {
            // find the midpoint and build the payload
            size_t mid = low + (high - low + 1) / 2;
            payload = BuildManifestPayload(snapshot, batch_start, mid);
            if(PayloadFits(payload, packet_size))
            {
                // if the payload fits within the packet size, increase the batch size
                best_end = mid;
                low = mid + 1;
            }
            else
            {
                // the payload is too large, decrease the batch size
                high = mid - 1;
            }
        }
        if(best_end <= batch_start)
            throw_error("single sensor manifest exceeds packet size");
        // rebuild the payload with the correct batch size
        dispatch(BuildManifestPayload(snapshot, batch_start, best_end));
        batch_start = best_end;
    }
}

} // namespace nst
