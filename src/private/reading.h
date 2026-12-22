// SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include <algorithm>
#include <limits>
#include <memory>
#include <variant>
#include <vector>
#include "nst_api.h"
#include "protocol.h"

namespace nst
{

class DeviceP;

class ReadingP final : public Reading
{
public:
    template<typename T>
    ReadingP(DeviceP *device, int32_t sensor_id, std::in_place_type_t<T>, uint16_t interval_ms = 0)
        : _device(device)
        , _sensorId(sensor_id)
        , _intervalMs(interval_ms)
        , _values(std::in_place_type<Values<T>>)
    {
    }


    void AddWindowReading(const WindowReading &window_reading) override;
    void AddValue(Precision value) override;

    bool IsEmpty() const;
    void Clear();
    flatbuffers::Offset<nst::protocol::Reading> BuildFB(flatbuffers::FlatBufferBuilder &builder) const;

    friend bool operator==(const ReadingP &lhs, const ReadingP &rhs)
    {
        return lhs._sensorId == rhs._sensorId;
    }
    friend bool operator!=(const ReadingP &lhs, const ReadingP &rhs)
    {
        return lhs._sensorId != rhs._sensorId;
    }

private:
    friend class DeviceP;

    DeviceP *_device;
    int32_t _sensorId;
    uint16_t _intervalMs = 0;
    uint64_t _startMs = 0;
    // Position in DeviceP::_readings order; keeps DeviceP::_pending_readings in the same order
    uint64_t _sequence = 0;
    // True while the reading is listed in DeviceP::_pending_readings
    bool _pending = false;

    std::vector<WindowReading> _windowReadings;

    template<typename T>
    using Values = std::vector<std::pair<uint64_t, T>>;

    std::variant<Values<int16_t>, Values<uint16_t>, Values<int32_t>, Values<uint32_t>, Values<float>, Values<double>, Values<uint8_t>, Values<bool>, Values<int64_t>, Values<uint64_t>> _values;

    template<typename T>
    void AddValueLocked(const T &value, uint64_t current_ts, uint64_t candidate_start_ms, uint64_t prior_start_ms);

    /**
     * @brief Build the typed WindowReadings union for the reading's precision
     * @param builder FlatBuffer builder
     * @param window_type Set to the union discriminator (NONE when no window readings or the precision has no window type)
     * @return Offset to the WindowReadingsArray* table, or 0 when there is nothing to emit
     * @details The schema defines window readings for Int16, Uint16, Int32, Uint32, Int64, Uint64, Float32, Float64 and Byte.
     *          Bool has no window type and is never instantiated here: the caller (BuildFB) skips bool, and
     *          AddWindowReading rejects bool so _windowReadings would be empty anyway.
     */
    template<typename T>
    flatbuffers::Offset<void> BuildWindowReadingsFB(flatbuffers::FlatBufferBuilder &builder, nst::protocol::WindowReadings &window_type) const
    {
        window_type = nst::protocol::WindowReadings_NONE;
        if(_windowReadings.empty())
            return 0;

        // Window min/max preserve the reading's scalar type; average stays float64.
        if constexpr(std::is_same_v<T, int16_t>)
        {
            std::vector<flatbuffers::Offset<nst::protocol::WindowReadingInt16>> items;
            for(const auto &wr : _windowReadings)
                items.push_back(nst::protocol::CreateWindowReadingInt16(builder, wr.start_ms, wr.end_ms, wr.nsamples, static_cast<int16_t>(wr.min), static_cast<int16_t>(wr.max), wr.average));
            window_type = nst::protocol::WindowReadings_WindowReadingsArrayInt16;
            return nst::protocol::CreateWindowReadingsArrayInt16(builder, builder.CreateVector(items)).Union();
        }
        else if constexpr(std::is_same_v<T, uint16_t>)
        {
            std::vector<flatbuffers::Offset<nst::protocol::WindowReadingUint16>> items;
            for(const auto &wr : _windowReadings)
                items.push_back(nst::protocol::CreateWindowReadingUint16(builder, wr.start_ms, wr.end_ms, wr.nsamples, static_cast<uint16_t>(wr.min), static_cast<uint16_t>(wr.max), wr.average));
            window_type = nst::protocol::WindowReadings_WindowReadingsArrayUint16;
            return nst::protocol::CreateWindowReadingsArrayUint16(builder, builder.CreateVector(items)).Union();
        }
        else if constexpr(std::is_same_v<T, int32_t>)
        {
            std::vector<flatbuffers::Offset<nst::protocol::WindowReadingInt32>> items;
            for(const auto &wr : _windowReadings)
                items.push_back(nst::protocol::CreateWindowReadingInt32(builder, wr.start_ms, wr.end_ms, wr.nsamples, static_cast<int32_t>(wr.min), static_cast<int32_t>(wr.max), wr.average));
            window_type = nst::protocol::WindowReadings_WindowReadingsArrayInt32;
            return nst::protocol::CreateWindowReadingsArrayInt32(builder, builder.CreateVector(items)).Union();
        }
        else if constexpr(std::is_same_v<T, uint32_t>)
        {
            std::vector<flatbuffers::Offset<nst::protocol::WindowReadingUint32>> items;
            for(const auto &wr : _windowReadings)
                items.push_back(nst::protocol::CreateWindowReadingUint32(builder, wr.start_ms, wr.end_ms, wr.nsamples, static_cast<uint32_t>(wr.min), static_cast<uint32_t>(wr.max), wr.average));
            window_type = nst::protocol::WindowReadings_WindowReadingsArrayUint32;
            return nst::protocol::CreateWindowReadingsArrayUint32(builder, builder.CreateVector(items)).Union();
        }
        else if constexpr(std::is_same_v<T, int64_t>)
        {
            std::vector<flatbuffers::Offset<nst::protocol::WindowReadingInt64>> items;
            for(const auto &wr : _windowReadings)
                items.push_back(nst::protocol::CreateWindowReadingInt64(builder, wr.start_ms, wr.end_ms, wr.nsamples, static_cast<int64_t>(wr.min), static_cast<int64_t>(wr.max), wr.average));
            window_type = nst::protocol::WindowReadings_WindowReadingsArrayInt64;
            return nst::protocol::CreateWindowReadingsArrayInt64(builder, builder.CreateVector(items)).Union();
        }
        else if constexpr(std::is_same_v<T, uint64_t>)
        {
            std::vector<flatbuffers::Offset<nst::protocol::WindowReadingUint64>> items;
            for(const auto &wr : _windowReadings)
                items.push_back(nst::protocol::CreateWindowReadingUint64(builder, wr.start_ms, wr.end_ms, wr.nsamples, static_cast<uint64_t>(wr.min), static_cast<uint64_t>(wr.max), wr.average));
            window_type = nst::protocol::WindowReadings_WindowReadingsArrayUint64;
            return nst::protocol::CreateWindowReadingsArrayUint64(builder, builder.CreateVector(items)).Union();
        }
        else if constexpr(std::is_same_v<T, float>)
        {
            std::vector<flatbuffers::Offset<nst::protocol::WindowReadingFloat32>> items;
            for(const auto &wr : _windowReadings)
                items.push_back(nst::protocol::CreateWindowReadingFloat32(builder, wr.start_ms, wr.end_ms, wr.nsamples, static_cast<float>(wr.min), static_cast<float>(wr.max), wr.average));
            window_type = nst::protocol::WindowReadings_WindowReadingsArrayFloat32;
            return nst::protocol::CreateWindowReadingsArrayFloat32(builder, builder.CreateVector(items)).Union();
        }
        else if constexpr(std::is_same_v<T, double>)
        {
            std::vector<flatbuffers::Offset<nst::protocol::WindowReadingFloat64>> items;
            for(const auto &wr : _windowReadings)
                items.push_back(nst::protocol::CreateWindowReadingFloat64(builder, wr.start_ms, wr.end_ms, wr.nsamples, wr.min, wr.max, wr.average));
            window_type = nst::protocol::WindowReadings_WindowReadingsArrayFloat64;
            return nst::protocol::CreateWindowReadingsArrayFloat64(builder, builder.CreateVector(items)).Union();
        }
        else if constexpr(std::is_same_v<T, uint8_t>)
        {
            std::vector<flatbuffers::Offset<nst::protocol::WindowReadingByte>> items;
            for(const auto &wr : _windowReadings)
                items.push_back(nst::protocol::CreateWindowReadingByte(builder, wr.start_ms, wr.end_ms, wr.nsamples, static_cast<uint8_t>(wr.min), static_cast<uint8_t>(wr.max), wr.average));
            window_type = nst::protocol::WindowReadings_WindowReadingsArrayByte;
            return nst::protocol::CreateWindowReadingsArrayByte(builder, builder.CreateVector(items)).Union();
        }
        else
        {
            static_assert(std::is_same_v<T, bool>, "unexpected window reading precision type");
        }
    }

    template<typename T, typename U, auto create_readings, auto create_readings_array>
    flatbuffers::Offset<nst::protocol::Reading> BuildFB(flatbuffers::FlatBufferBuilder &builder, const std::vector<std::pair<uint64_t, T>> &values, nst::protocol::InstanceReadings type) const
    {
        // create the typed window readings union (bool has no window type, so skip it entirely)
        nst::protocol::WindowReadings window_type = nst::protocol::WindowReadings_NONE;
        flatbuffers::Offset<void> window_offset = 0;
        if constexpr(!std::is_same_v<T, bool>)
            window_offset = BuildWindowReadingsFB<T>(builder, window_type);

        // A reading is built again for every value added to its device. These vectors only carry the
        // values to the builder, so each thread keeps them between calls instead of allocating them.
        static thread_local std::vector<flatbuffers::Offset<U>> instance_readings;
        static thread_local std::vector<uint16_t> time_offsets;
        static thread_local std::vector<T> v;
        instance_readings.clear();

        if(_intervalMs > 0)
        {
            v.clear();
            v.reserve(values.size());
            for(const auto &[ts, val] : values)
                v.push_back(val);

            auto values_vector = builder.CreateVector(v);
            auto reading = create_readings(builder, _startMs, _intervalMs, 0, values_vector);
            instance_readings.push_back(reading);
        }
        else
        {
            for(size_t index = 0; index < values.size();)
            {
                time_offsets.clear();
                v.clear();
                const uint64_t aligned_start = values[index].first & ~static_cast<uint64_t>(0xFFFF);

                for(size_t i = index; i <= values.size(); ++i)
                {
                    if(i == values.size() || values[i].first - aligned_start > std::numeric_limits<uint16_t>::max())
                    {
                        auto time_offsets_vector = builder.CreateVector(time_offsets);
                        auto values_vector = builder.CreateVector(v);
                        auto reading = create_readings(builder, aligned_start, 0, time_offsets_vector, values_vector);
                        instance_readings.push_back(reading);

                        index = i;
                        break;
                    }
                    else
                    {
                        time_offsets.push_back(static_cast<uint16_t>(values[i].first - aligned_start));
                        v.push_back(values[i].second);
                    }
                }
            }
        }

        auto instance_readings_vector = builder.CreateVector(instance_readings);
        auto instance_readings_array_offset = create_readings_array(builder, instance_readings_vector).Union();

        return nst::protocol::CreateReading(builder, _sensorId, window_type, window_offset, type, instance_readings_array_offset);
    }
};

}
