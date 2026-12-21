// SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include "snapshot.h"
#include <algorithm>
#include <optional>
#include <type_traits>
#include <variant>
#include "device.h"
#include "nst.h"
#include "throw_error.h"

namespace nst
{


void SnapshotP::AddValue(int32_t sensor_id, Reading::Precision value)
{
    std::scoped_lock lock(_device->_nst->_state_mutex);
    auto it = std::find_if(_values.begin(), _values.end(), [sensor_id](const auto &entry) { return entry.first == sensor_id; });
    std::optional<Reading::Precision> previous;
    if(it != _values.end())
    {
        previous = it->second;
        it->second = value;
    }
    else
        _values.emplace_back(sensor_id, value);

    const auto rollback = [&]
    {
        auto current = std::find_if(_values.begin(), _values.end(), [sensor_id](const auto &entry) { return entry.first == sensor_id; });
        if(previous)
            current->second = *previous;
        else
            _values.erase(current);
    };

    bool packet_fits;
    try
    {
        packet_fits = _device->_nst->PacketFitsTransportLocked(_device);
    }
    catch(...)
    {
        rollback();
        throw;
    }
    if(!packet_fits)
    {
        rollback();
        _device->_nst->PrepareForOverflowCandidateLocked();
        _values.emplace_back(sensor_id, value);
        try
        {
            packet_fits = _device->_nst->PacketFitsTransportLocked(_device);
        }
        catch(...)
        {
            _values.pop_back();
            throw;
        }
        if(!packet_fits)
        {
            _values.pop_back();
            throw_error("snapshot value cannot fit in one packet");
        }
    }
    _device->_nst->TelemetryModifiedLocked();
}


bool SnapshotP::IsEmpty() const
{
    return _values.empty();
}


void SnapshotP::Clear()
{
    _values.clear();
}


flatbuffers::Offset<nst::protocol::Snapshot> SnapshotP::BuildFB(flatbuffers::FlatBufferBuilder &builder) const
{
    std::vector<flatbuffers::Offset<nst::protocol::SnapshotReading>> snapshot_readings;
    snapshot_readings.reserve(_values.size());

    for(const auto &[sensor_id, value] : _values)
    {
        nst::protocol::SnapshotValue value_type = nst::protocol::SnapshotValue_NONE;
        auto value_offset = std::visit(
            [&builder, &value_type](const auto &v) -> flatbuffers::Offset<void>
            {
                using ValueType = std::decay_t<decltype(v)>;
                if constexpr(std::is_same_v<ValueType, int16_t>)
                {
                    value_type = nst::protocol::SnapshotValue_SnapshotValueInt16;
                    return nst::protocol::CreateSnapshotValueInt16(builder, v).Union();
                }
                else if constexpr(std::is_same_v<ValueType, uint16_t>)
                {
                    value_type = nst::protocol::SnapshotValue_SnapshotValueUint16;
                    return nst::protocol::CreateSnapshotValueUint16(builder, v).Union();
                }
                else if constexpr(std::is_same_v<ValueType, int32_t>)
                {
                    value_type = nst::protocol::SnapshotValue_SnapshotValueInt32;
                    return nst::protocol::CreateSnapshotValueInt32(builder, v).Union();
                }
                else if constexpr(std::is_same_v<ValueType, uint32_t>)
                {
                    value_type = nst::protocol::SnapshotValue_SnapshotValueUint32;
                    return nst::protocol::CreateSnapshotValueUint32(builder, v).Union();
                }
                else if constexpr(std::is_same_v<ValueType, int64_t>)
                {
                    value_type = nst::protocol::SnapshotValue_SnapshotValueInt64;
                    return nst::protocol::CreateSnapshotValueInt64(builder, v).Union();
                }
                else if constexpr(std::is_same_v<ValueType, uint64_t>)
                {
                    value_type = nst::protocol::SnapshotValue_SnapshotValueUint64;
                    return nst::protocol::CreateSnapshotValueUint64(builder, v).Union();
                }
                else if constexpr(std::is_same_v<ValueType, float>)
                {
                    value_type = nst::protocol::SnapshotValue_SnapshotValueFloat32;
                    return nst::protocol::CreateSnapshotValueFloat32(builder, v).Union();
                }
                else if constexpr(std::is_same_v<ValueType, double>)
                {
                    value_type = nst::protocol::SnapshotValue_SnapshotValueFloat64;
                    return nst::protocol::CreateSnapshotValueFloat64(builder, v).Union();
                }
                else if constexpr(std::is_same_v<ValueType, uint8_t>)
                {
                    value_type = nst::protocol::SnapshotValue_SnapshotValueByte;
                    return nst::protocol::CreateSnapshotValueByte(builder, v).Union();
                }
                else if constexpr(std::is_same_v<ValueType, bool>)
                {
                    value_type = nst::protocol::SnapshotValue_SnapshotValueBool;
                    return nst::protocol::CreateSnapshotValueBool(builder, v).Union();
                }
                else
                    throw_error("unexpected snapshot precision type");
            },
            value);

        snapshot_readings.push_back(nst::protocol::CreateSnapshotReading(builder, sensor_id, value_type, value_offset));
    }

    auto snapshot_readings_vector = builder.CreateVector(snapshot_readings);
    return nst::protocol::CreateSnapshot(builder, _timestampMs, snapshot_readings_vector);
}


}
