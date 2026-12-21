// SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include "reading.h"
#include "device.h"
#include "misc.h"
#include "nst.h"
#include "throw_error.h"

namespace nst
{


void ReadingP::AddWindowReading(const WindowReading &window_reading)
{
    // The schema defines no window reading type for bool precision.
    if(std::holds_alternative<Values<bool>>(_values))
        throw_error("window readings are not supported for BOOL precision");

    // Exclusive power-of-two bounds avoid rounding the integer maxima up as doubles.
    if(std::holds_alternative<Values<int64_t>>(_values))
    {
        if(!(window_reading.min >= -0x1p63 && window_reading.min < 0x1p63 && window_reading.max >= -0x1p63 && window_reading.max < 0x1p63))
            throw_error("window extrema must be finite and in INT64 range");
    }
    else if(std::holds_alternative<Values<uint64_t>>(_values))
    {
        if(!(window_reading.min >= 0.0 && window_reading.min < 0x1p64 && window_reading.max >= 0.0 && window_reading.max < 0x1p64))
            throw_error("window extrema must be finite and in UINT64 range");
    }

    std::scoped_lock lock(_device->_nst->_state_mutex);
    _device->MarkPendingLocked(this);
    _windowReadings.push_back(window_reading);
    bool packet_fits;
    try
    {
        packet_fits = _device->_nst->PacketFitsTransportLocked(_device);
    }
    catch(...)
    {
        _windowReadings.pop_back();
        throw;
    }
    if(!packet_fits)
    {
        _windowReadings.pop_back();
        _device->_nst->PrepareForOverflowCandidateLocked();
        // A dispatch empties the list of pending readings
        _device->MarkPendingLocked(this);
        _windowReadings.push_back(window_reading);
        try
        {
            packet_fits = _device->_nst->PacketFitsTransportLocked(_device);
        }
        catch(...)
        {
            _windowReadings.pop_back();
            throw;
        }
        if(!packet_fits)
        {
            _windowReadings.pop_back();
            throw_error("window reading cannot fit in one packet");
        }
    }
    _device->_nst->TelemetryModifiedLocked();
}


void ReadingP::AddValue(Precision value)
{
    std::scoped_lock lock(_device->_nst->_state_mutex);
    const auto prior_start_ms = _startMs;
    uint64_t current_ts = 0;
    uint64_t candidate_start_ms = 0;
    if(_intervalMs > 0)
    {
        candidate_start_ms = get_current_timestamp_ms();
    }
    else
    {
        current_ts = get_current_timestamp_ms();
    }

    std::visit([current_ts, candidate_start_ms, prior_start_ms, this](const auto &val) { AddValueLocked(val, current_ts, candidate_start_ms, prior_start_ms); }, value);
    _device->_nst->TelemetryModifiedLocked();
}


template<typename T>
void ReadingP::AddValueLocked(const T &value, uint64_t current_ts, uint64_t candidate_start_ms, uint64_t prior_start_ms)
{
    auto &values = std::get<Values<T>>(_values);
    _device->MarkPendingLocked(this);
    if(_intervalMs > 0 && _startMs == 0)
        _startMs = candidate_start_ms;
    values.emplace_back(current_ts, value);

    bool packet_fits;
    try
    {
        packet_fits = _device->_nst->PacketFitsTransportLocked(_device);
    }
    catch(...)
    {
        values.pop_back();
        _startMs = prior_start_ms;
        throw;
    }
    if(!packet_fits)
    {
        values.pop_back();
        _startMs = prior_start_ms;
        _device->_nst->PrepareForOverflowCandidateLocked();
        // A dispatch empties the list of pending readings
        _device->MarkPendingLocked(this);
        if(_intervalMs > 0)
            _startMs = candidate_start_ms;
        values.emplace_back(current_ts, value);
        try
        {
            packet_fits = _device->_nst->PacketFitsTransportLocked(_device);
        }
        catch(...)
        {
            values.pop_back();
            _startMs = 0;
            throw;
        }
        if(!packet_fits)
        {
            values.pop_back();
            _startMs = 0;
            throw_error("reading value cannot fit in one packet");
        }
    }
}


bool ReadingP::IsEmpty() const
{
    return std::visit([](const auto &values) { return values.empty(); }, _values) && _windowReadings.empty();
}


void ReadingP::Clear()
{
    std::visit([](auto &values) { values.clear(); }, _values);
    _windowReadings.clear();
    _startMs = 0;
}


flatbuffers::Offset<nst::protocol::Reading> ReadingP::BuildFB(flatbuffers::FlatBufferBuilder &builder) const
{
    // build the reading
    return std::visit(
        [&](const auto &values) -> flatbuffers::Offset<nst::protocol::Reading>
        {
            using ValueType = typename std::decay_t<decltype(values)>::value_type::second_type;
            if constexpr(std::is_same_v<ValueType, int16_t>)
                return BuildFB<int16_t, nst::protocol::InstanceReadingsInt16, nst::protocol::CreateInstanceReadingsInt16, nst::protocol::CreateInstanceReadingsArrayInt16>(builder, values,
                    nst::protocol::InstanceReadings_InstanceReadingsArrayInt16);
            else if constexpr(std::is_same_v<ValueType, uint16_t>)
                return BuildFB<uint16_t, nst::protocol::InstanceReadingsUint16, nst::protocol::CreateInstanceReadingsUint16, nst::protocol::CreateInstanceReadingsArrayUint16>(builder, values,
                    nst::protocol::InstanceReadings_InstanceReadingsArrayUint16);
            else if constexpr(std::is_same_v<ValueType, int32_t>)
                return BuildFB<int32_t, nst::protocol::InstanceReadingsInt32, nst::protocol::CreateInstanceReadingsInt32, nst::protocol::CreateInstanceReadingsArrayInt32>(builder, values,
                    nst::protocol::InstanceReadings_InstanceReadingsArrayInt32);
            else if constexpr(std::is_same_v<ValueType, uint32_t>)
                return BuildFB<uint32_t, nst::protocol::InstanceReadingsUint32, nst::protocol::CreateInstanceReadingsUint32, nst::protocol::CreateInstanceReadingsArrayUint32>(builder, values,
                    nst::protocol::InstanceReadings_InstanceReadingsArrayUint32);
            else if constexpr(std::is_same_v<ValueType, int64_t>)
                return BuildFB<int64_t, nst::protocol::InstanceReadingsInt64, nst::protocol::CreateInstanceReadingsInt64, nst::protocol::CreateInstanceReadingsArrayInt64>(builder, values,
                    nst::protocol::InstanceReadings_InstanceReadingsArrayInt64);
            else if constexpr(std::is_same_v<ValueType, uint64_t>)
                return BuildFB<uint64_t, nst::protocol::InstanceReadingsUint64, nst::protocol::CreateInstanceReadingsUint64, nst::protocol::CreateInstanceReadingsArrayUint64>(builder, values,
                    nst::protocol::InstanceReadings_InstanceReadingsArrayUint64);
            else if constexpr(std::is_same_v<ValueType, float>)
                return BuildFB<float, nst::protocol::InstanceReadingsFloat32, nst::protocol::CreateInstanceReadingsFloat32, nst::protocol::CreateInstanceReadingsArrayFloat32>(builder, values,
                    nst::protocol::InstanceReadings_InstanceReadingsArrayFloat32);
            else if constexpr(std::is_same_v<ValueType, double>)
                return BuildFB<double, nst::protocol::InstanceReadingsFloat64, nst::protocol::CreateInstanceReadingsFloat64, nst::protocol::CreateInstanceReadingsArrayFloat64>(builder, values,
                    nst::protocol::InstanceReadings_InstanceReadingsArrayFloat64);
            else if constexpr(std::is_same_v<ValueType, uint8_t>)
                return BuildFB<uint8_t, nst::protocol::InstanceReadingsByte, nst::protocol::CreateInstanceReadingsByte, nst::protocol::CreateInstanceReadingsArrayByte>(builder, values,
                    nst::protocol::InstanceReadings_InstanceReadingsArrayByte);
            else if constexpr(std::is_same_v<ValueType, bool>)
                return BuildFB<bool, nst::protocol::InstanceReadingsBool, nst::protocol::CreateInstanceReadingsBool, nst::protocol::CreateInstanceReadingsArrayBool>(builder, values,
                    nst::protocol::InstanceReadings_InstanceReadingsArrayBool);
            else
                throw_error("unexpected precision type");
        },
        _values);
}


}
