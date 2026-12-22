// SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include "device.h"
#include <algorithm>
#include <utility>
#include "misc.h"
#include "nst.h"
#include "throw_error.h"

namespace nst
{

DeviceP::DeviceP(NstP *nst, DeviceURN urn)
    : _nst(nst)
    , _urn(urn)
{
}


void DeviceP::AddSensor(SensorInfo sensor)
{
    std::scoped_lock lock(_nst->_state_mutex);
    _nst->_manifest_manager->AddSensor(_urn, std::move(sensor));
    _nst->ManifestModifiedLocked();
}


void DeviceP::RemoveSensor(int32_t sensor_id)
{
    std::scoped_lock lock(_nst->_state_mutex);
    _nst->_manifest_manager->RemoveSensor(_urn, sensor_id);
    _nst->ManifestModifiedLocked();
}


void DeviceP::DispatchSensorManifest(const int32_t *sensor_ids, size_t count)
{
    if(count == 0)
        return;
    if(!sensor_ids)
        throw_error("sensor_ids must not be null");
    std::scoped_lock lock(_nst->_state_mutex);
    if(_nst->_active && _nst->_transport)
        _nst->_manifest_manager->SendSensors(*_nst->_transport, _nst->_transport->GetPacketSize(), _urn, sensor_ids, count);
}


std::optional<SchemaSensor> DeviceP::FindSensor(std::string_view instance, std::string_view name) const
{
    std::shared_ptr<const SchemaDatabaseP> schema_database;
    {
        std::scoped_lock lock(_nst->_schemaMutex);
        schema_database = _nst->_schemaDatabase;
    }
    if(!schema_database)
        return std::nullopt;
    return schema_database->FindSensor(_urn, instance, name);
}


Reading *DeviceP::AcquireReading(int32_t sensor_id, Nst::Precision precision, uint16_t interval_ms)
{
    std::scoped_lock lock(_nst->_state_mutex);
    std::unique_ptr<ReadingP> reading;
    switch(precision)
    {
    case Nst::Precision::INT16:
        reading = std::make_unique<ReadingP>(this, sensor_id, std::in_place_type<int16_t>, interval_ms);
        break;
    case Nst::Precision::UINT16:
        reading = std::make_unique<ReadingP>(this, sensor_id, std::in_place_type<uint16_t>, interval_ms);
        break;
    case Nst::Precision::INT32:
        reading = std::make_unique<ReadingP>(this, sensor_id, std::in_place_type<int32_t>, interval_ms);
        break;
    case Nst::Precision::UINT32:
        reading = std::make_unique<ReadingP>(this, sensor_id, std::in_place_type<uint32_t>, interval_ms);
        break;
    case Nst::Precision::FLOAT32:
        reading = std::make_unique<ReadingP>(this, sensor_id, std::in_place_type<float>, interval_ms);
        break;
    case Nst::Precision::FLOAT64:
        reading = std::make_unique<ReadingP>(this, sensor_id, std::in_place_type<double>, interval_ms);
        break;
    case Nst::Precision::BYTE:
        reading = std::make_unique<ReadingP>(this, sensor_id, std::in_place_type<uint8_t>, interval_ms);
        break;
    case Nst::Precision::BOOL:
        reading = std::make_unique<ReadingP>(this, sensor_id, std::in_place_type<bool>, interval_ms);
        break;
    case Nst::Precision::INT64:
        reading = std::make_unique<ReadingP>(this, sensor_id, std::in_place_type<int64_t>, interval_ms);
        break;
    case Nst::Precision::UINT64:
        reading = std::make_unique<ReadingP>(this, sensor_id, std::in_place_type<uint64_t>, interval_ms);
        break;
    case Nst::Precision::COUNT:
        throw_error("unsupported precision");
    }

    auto it = std::find_if(_readings.begin(), _readings.end(), [&reading](const std::unique_ptr<ReadingP> &existing) { return *existing == *reading; });
    if(it != _readings.end())
        return it->get();

    // An out-of-range precision leaves no reading to number
    if(reading)
        reading->_sequence = _next_reading_sequence++;
    _readings.push_back(std::move(reading));
    return _readings.back().get();
}


void DeviceP::ReleaseReading(Reading *reading)
{
    std::scoped_lock lock(_nst->_state_mutex);
    auto it = std::find_if(_readings.begin(), _readings.end(), [reading](const std::unique_ptr<ReadingP> &existing) { return existing.get() == reading; });
    if(it == _readings.end())
        throw_error("reading not found");
    _pending_readings.erase(std::remove(_pending_readings.begin(), _pending_readings.end(), it->get()), _pending_readings.end());
    _readings.erase(it);
    _payload_valid = false;
    _nst->RefreshTelemetryDeadlineLocked(false);
}


Snapshot *DeviceP::AcquireSnapshot()
{
    std::scoped_lock lock(_nst->_state_mutex);
    _snapshots.push_back(std::make_unique<SnapshotP>(this, get_current_timestamp_ms()));
    return _snapshots.back().get();
}


void DeviceP::ReleaseSnapshot(Snapshot *snapshot)
{
    std::scoped_lock lock(_nst->_state_mutex);
    auto it = std::find_if(_snapshots.begin(), _snapshots.end(), [snapshot](const std::unique_ptr<SnapshotP> &existing) { return existing.get() == snapshot; });
    if(it == _snapshots.end())
        throw_error("snapshot not found");
    _snapshots.erase(it);
    _payload_valid = false;
    _nst->RefreshTelemetryDeadlineLocked(false);
}


void DeviceP::SetPowerKnobs(KnobType type, std::vector<DeviceLocator> devices, PowerKnobCallback callback)
{
    SetPowerKnobs(type, std::move(devices), std::move(callback), nullptr);
}


void DeviceP::SetPowerKnobs(KnobType type, std::vector<DeviceLocator> devices, PowerKnobCallback callback, PowerKnobQueryCallback query)
{
    // Outside _state_mutex: replacing the actuation transport joins a thread whose callbacks may add telemetry
    _nst->_actuation.SetPowerKnobs(_urn, type, std::move(devices), std::move(callback), std::move(query));
}


void DeviceP::MarkPendingLocked(ReadingP *reading)
{
    if(reading->_pending)
        return;
    const auto position = std::lower_bound(_pending_readings.begin(), _pending_readings.end(), reading, [](const ReadingP *a, const ReadingP *b) { return a->_sequence < b->_sequence; });
    _pending_readings.insert(position, reading);
    // Set last: a failed insert must not leave the reading marked but unlisted
    reading->_pending = true;
}


bool DeviceP::IsEmpty() const
{
    if(std::any_of(_snapshots.begin(), _snapshots.end(), [](const std::unique_ptr<SnapshotP> &snapshot) { return !snapshot->IsEmpty(); }))
        return false;
    return std::all_of(_pending_readings.begin(), _pending_readings.end(), [](const ReadingP *reading) { return reading->IsEmpty(); });
}


void DeviceP::Clear()
{
    for(auto *reading : _pending_readings)
    {
        reading->Clear();
        reading->_pending = false;
    }
    _pending_readings.clear();
    for(const auto &snapshot : _snapshots)
        snapshot->Clear();
    _payload.clear();
    _payload_valid = true;
}

}
