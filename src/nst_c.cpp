// SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include "nst_c.h"
#ifdef NST_ENABLE_STATISTICS
#include "statistics.h"
#endif
#include <algorithm>
#include <cstring>
#include <exception>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>
#include "nst_api.h"
#include "private/nst_c_context.h"

namespace
{

template<typename Fn>
nst_status_t translate_exceptions(Fn &&fn) noexcept
{
    try
    {
        fn();
        return NST_STATUS_OK;
    }
    catch(std::bad_alloc const &)
    {
        return NST_STATUS_OUT_OF_MEMORY;
    }
    catch(std::exception const &)
    {
        return NST_STATUS_RUNTIME_ERROR;
    }
    catch(...)
    {
        return NST_STATUS_UNKNOWN_ERROR;
    }
}

char const *empty_if_null(char const *value)
{
    return value ? value : "";
}

template<typename Fn>
nst_status_t copy_string_out(Fn &&produce, char *buffer, size_t buffer_size, size_t *out_required_size)
{
    try
    {
        auto const value = produce();
        size_t const required_size = value.size() + 1;
        *out_required_size = required_size;
        if(!buffer || buffer_size < required_size)
            return NST_STATUS_BUFFER_TOO_SMALL;
        std::memcpy(buffer, value.c_str(), required_size);
        return NST_STATUS_OK;
    }
    catch(std::bad_alloc const &)
    {
        return NST_STATUS_OUT_OF_MEMORY;
    }
    catch(std::exception const &) // NOSONAR cpp:S1181: C ABI maps all standard exceptions to a status code.
    {
        return NST_STATUS_RUNTIME_ERROR;
    }
    catch(...) // NOSONAR cpp:S2738: no exception may cross the C ABI, including non-standard callback failures.
    {
        return NST_STATUS_UNKNOWN_ERROR;
    }
}

nst_status_t get_string_config(nst_t const *nst, nst::ConfigKey key, char *buffer, size_t buffer_size, size_t *out_required_size)
{
    if(!nst || !out_required_size)
        return NST_STATUS_INVALID_ARGUMENT;
    return copy_string_out([nst, key] { return std::get<std::string>(nst->impl->GetConfig(key)); }, buffer, buffer_size, out_required_size);
}

void report_schema_sensor(std::optional<nst::SchemaSensor> const &sensor, bool *out_found, nst_schema_sensor_t *out_sensor)
{
    *out_found = sensor.has_value();
    if(!sensor)
        return;
    out_sensor->sensor_id = sensor->sensor_id;
    out_sensor->precision = static_cast<nst_precision_t>(sensor->precision);
    if(auto const *pldm = std::get_if<nst::PLDMSensorUnits>(&sensor->unit))
    {
        out_sensor->unit.kind = NST_SENSOR_UNIT_PLDM;
        out_sensor->unit.value.pldm = static_cast<nst_pldm_sensor_unit_t>(*pldm);
        return;
    }
    out_sensor->unit.kind = NST_SENSOR_UNIT_GPU_MGMT;
    out_sensor->unit.value.gpu_mgmt = static_cast<nst_gpu_mgmt_unit_t>(std::get<nst::GPUMgmtUnits>(sensor->unit));
}

nst_status_t set_string_config(nst_t *nst, nst::ConfigKey key, char const *value)
{
    if(!nst || !value)
        return NST_STATUS_INVALID_ARGUMENT;
    return translate_exceptions([nst, key, value] { nst->impl->SetConfig(key, std::string(value)); });
}

nst_status_t to_cpp_sensor(nst_sensor_info_t const *sensor, nst::SensorInfo &out)
{
    if(!sensor)
        return NST_STATUS_INVALID_ARGUMENT;

    out.sensor_id = sensor->sensor_id;
    switch(sensor->unit.kind)
    {
    case NST_SENSOR_UNIT_PLDM:
        out.unit = static_cast<nst::PLDMSensorUnits>(sensor->unit.value.pldm);
        break;
    case NST_SENSOR_UNIT_GPU_MGMT:
        out.unit = static_cast<nst::GPUMgmtUnits>(sensor->unit.value.gpu_mgmt);
        break;
    default:
        return NST_STATUS_INVALID_ARGUMENT;
    }

    if(sensor->device_detail)
    {
        nst::DeviceDetail device;
        device.type = empty_if_null(sensor->device_detail->type);
        device.id = empty_if_null(sensor->device_detail->id);
        device.manufacturer = empty_if_null(sensor->device_detail->manufacturer);
        device.model_name = empty_if_null(sensor->device_detail->model_name);
        device.model_version = empty_if_null(sensor->device_detail->model_version);
        device.serial_number = empty_if_null(sensor->device_detail->serial_number);
        device.hw_revision = empty_if_null(sensor->device_detail->hw_revision);
        out.device_detail = std::move(device);
    }

    if(sensor->redfish_metadata)
    {
        nst::RedfishSensorMetadata metadata;
        metadata.path = empty_if_null(sensor->redfish_metadata->path);
        out.redfish_metadata = std::move(metadata);
    }

    return NST_STATUS_OK;
}

template<typename T>
nst_status_t add_reading_value(nst_reading_t *reading, T value) noexcept
{
    if(!reading)
        return NST_STATUS_INVALID_ARGUMENT;

    return translate_exceptions([reading, value] { reading->impl->AddValue(value); });
}

template<typename T>
nst_status_t add_snapshot_value(nst_snapshot_t *snapshot, int32_t sensor_id, T value) noexcept
{
    if(!snapshot)
        return NST_STATUS_INVALID_ARGUMENT;

    return translate_exceptions([snapshot, sensor_id, value] { snapshot->impl->AddValue(sensor_id, value); });
}

#define CHECK_PRECISION_MATCH(c_enum, cpp_enum) static_assert(static_cast<int>(c_enum) == static_cast<int>(cpp_enum), #c_enum " must match " #cpp_enum)
CHECK_PRECISION_MATCH(NST_PRECISION_INT16, nst::Nst::Precision::INT16);
CHECK_PRECISION_MATCH(NST_PRECISION_UINT16, nst::Nst::Precision::UINT16);
CHECK_PRECISION_MATCH(NST_PRECISION_INT32, nst::Nst::Precision::INT32);
CHECK_PRECISION_MATCH(NST_PRECISION_UINT32, nst::Nst::Precision::UINT32);
CHECK_PRECISION_MATCH(NST_PRECISION_FLOAT32, nst::Nst::Precision::FLOAT32);
CHECK_PRECISION_MATCH(NST_PRECISION_FLOAT64, nst::Nst::Precision::FLOAT64);
CHECK_PRECISION_MATCH(NST_PRECISION_BYTE, nst::Nst::Precision::BYTE);
CHECK_PRECISION_MATCH(NST_PRECISION_BOOL, nst::Nst::Precision::BOOL);
CHECK_PRECISION_MATCH(NST_PRECISION_INT64, nst::Nst::Precision::INT64);
CHECK_PRECISION_MATCH(NST_PRECISION_UINT64, nst::Nst::Precision::UINT64);
CHECK_PRECISION_MATCH(NST_PRECISION_COUNT, nst::Nst::Precision::COUNT);
#undef CHECK_PRECISION_MATCH

static_assert(static_cast<int>(NST_DISPATCH_FAILURE_DISCARD_BUFFERED) == static_cast<int>(nst::DispatchFailurePolicy::DISCARD_BUFFERED));
static_assert(static_cast<int>(NST_DISPATCH_FAILURE_RETAIN_BUFFERED) == static_cast<int>(nst::DispatchFailurePolicy::RETAIN_BUFFERED));

#define CHECK_ACTUATION_MATCH(c_enum, cpp_enum) static_assert(static_cast<int>(c_enum) == static_cast<int>(cpp_enum), #c_enum " must match " #cpp_enum)
CHECK_ACTUATION_MATCH(NST_KNOB_CPU_POWER, nst::KnobType::CPU_POWER);
CHECK_ACTUATION_MATCH(NST_KNOB_GPU_POWER, nst::KnobType::GPU_POWER);
CHECK_ACTUATION_MATCH(NST_ACTUATION_OK, nst::ActuationStatus::OK);
CHECK_ACTUATION_MATCH(NST_ACTUATION_FAILED, nst::ActuationStatus::FAILED);
CHECK_ACTUATION_MATCH(NST_ACTUATION_INVALID_VALUE, nst::ActuationStatus::INVALID_VALUE);
CHECK_ACTUATION_MATCH(NST_ACTUATION_AUTH_ERROR, nst::ActuationStatus::AUTH_ERROR);
CHECK_ACTUATION_MATCH(NST_ACTUATION_NETWORK_ERROR, nst::ActuationStatus::NETWORK_ERROR);
CHECK_ACTUATION_MATCH(NST_ACTUATION_KNOB_MANIFEST_CHANGED, nst::ActuationStatus::KNOB_MANIFEST_CHANGED);
CHECK_ACTUATION_MATCH(NST_ACTUATION_UNSUPPORTED, nst::ActuationStatus::UNSUPPORTED);
CHECK_ACTUATION_MATCH(NST_ACTUATION_INVALID_KNOB, nst::ActuationStatus::INVALID_KNOB);
CHECK_ACTUATION_MATCH(NST_ACTUATION_INTERNAL_ERROR, nst::ActuationStatus::INTERNAL_ERROR);
#undef CHECK_ACTUATION_MATCH

#define CHECK_PLDM_MATCH(c_enum, cpp_enum) static_assert(static_cast<uint16_t>(c_enum) == static_cast<uint16_t>(cpp_enum), #c_enum " must match " #cpp_enum)
CHECK_PLDM_MATCH(NST_PLDM_SENSOR_UNIT_NONE, nst::PLDMSensorUnits::None);
CHECK_PLDM_MATCH(NST_PLDM_SENSOR_UNIT_UNSPECIFIED, nst::PLDMSensorUnits::Unspecified);
CHECK_PLDM_MATCH(NST_PLDM_SENSOR_UNIT_DEGREES_C, nst::PLDMSensorUnits::DegreesC);
CHECK_PLDM_MATCH(NST_PLDM_SENSOR_UNIT_DEGREES_F, nst::PLDMSensorUnits::DegreesF);
CHECK_PLDM_MATCH(NST_PLDM_SENSOR_UNIT_KELVINS, nst::PLDMSensorUnits::Kelvins);
CHECK_PLDM_MATCH(NST_PLDM_SENSOR_UNIT_VOLTS, nst::PLDMSensorUnits::Volts);
CHECK_PLDM_MATCH(NST_PLDM_SENSOR_UNIT_AMPS, nst::PLDMSensorUnits::Amps);
CHECK_PLDM_MATCH(NST_PLDM_SENSOR_UNIT_WATTS, nst::PLDMSensorUnits::Watts);
CHECK_PLDM_MATCH(NST_PLDM_SENSOR_UNIT_JOULES, nst::PLDMSensorUnits::Joules);
CHECK_PLDM_MATCH(NST_PLDM_SENSOR_UNIT_COULOMBS, nst::PLDMSensorUnits::Coulombs);
CHECK_PLDM_MATCH(NST_PLDM_SENSOR_UNIT_VA, nst::PLDMSensorUnits::VA);
CHECK_PLDM_MATCH(NST_PLDM_SENSOR_UNIT_NITS, nst::PLDMSensorUnits::Nits);
CHECK_PLDM_MATCH(NST_PLDM_SENSOR_UNIT_LUMENS, nst::PLDMSensorUnits::Lumens);
CHECK_PLDM_MATCH(NST_PLDM_SENSOR_UNIT_LUX, nst::PLDMSensorUnits::Lux);
CHECK_PLDM_MATCH(NST_PLDM_SENSOR_UNIT_CANDELAS, nst::PLDMSensorUnits::Candelas);
CHECK_PLDM_MATCH(NST_PLDM_SENSOR_UNIT_KPA, nst::PLDMSensorUnits::KPa);
CHECK_PLDM_MATCH(NST_PLDM_SENSOR_UNIT_PSI, nst::PLDMSensorUnits::PSI);
CHECK_PLDM_MATCH(NST_PLDM_SENSOR_UNIT_NEWTONS, nst::PLDMSensorUnits::Newtons);
CHECK_PLDM_MATCH(NST_PLDM_SENSOR_UNIT_CFM, nst::PLDMSensorUnits::CFM);
CHECK_PLDM_MATCH(NST_PLDM_SENSOR_UNIT_RPM, nst::PLDMSensorUnits::RPM);
CHECK_PLDM_MATCH(NST_PLDM_SENSOR_UNIT_HERTZ, nst::PLDMSensorUnits::Hertz);
CHECK_PLDM_MATCH(NST_PLDM_SENSOR_UNIT_SECONDS, nst::PLDMSensorUnits::Seconds);
CHECK_PLDM_MATCH(NST_PLDM_SENSOR_UNIT_MINUTES, nst::PLDMSensorUnits::Minutes);
CHECK_PLDM_MATCH(NST_PLDM_SENSOR_UNIT_HOURS, nst::PLDMSensorUnits::Hours);
CHECK_PLDM_MATCH(NST_PLDM_SENSOR_UNIT_DAYS, nst::PLDMSensorUnits::Days);
CHECK_PLDM_MATCH(NST_PLDM_SENSOR_UNIT_WEEKS, nst::PLDMSensorUnits::Weeks);
CHECK_PLDM_MATCH(NST_PLDM_SENSOR_UNIT_MILS, nst::PLDMSensorUnits::Mils);
CHECK_PLDM_MATCH(NST_PLDM_SENSOR_UNIT_INCHES, nst::PLDMSensorUnits::Inches);
CHECK_PLDM_MATCH(NST_PLDM_SENSOR_UNIT_FEET, nst::PLDMSensorUnits::Feet);
CHECK_PLDM_MATCH(NST_PLDM_SENSOR_UNIT_CUBIC_INCHES, nst::PLDMSensorUnits::CubicInches);
CHECK_PLDM_MATCH(NST_PLDM_SENSOR_UNIT_CUBIC_FEET, nst::PLDMSensorUnits::CubicFeet);
CHECK_PLDM_MATCH(NST_PLDM_SENSOR_UNIT_METERS, nst::PLDMSensorUnits::Meters);
CHECK_PLDM_MATCH(NST_PLDM_SENSOR_UNIT_CUBIC_CENTIMETERS, nst::PLDMSensorUnits::CubicCentimeters);
CHECK_PLDM_MATCH(NST_PLDM_SENSOR_UNIT_CUBIC_METERS, nst::PLDMSensorUnits::CubicMeters);
CHECK_PLDM_MATCH(NST_PLDM_SENSOR_UNIT_LITERS, nst::PLDMSensorUnits::Liters);
CHECK_PLDM_MATCH(NST_PLDM_SENSOR_UNIT_FLUID_OUNCES, nst::PLDMSensorUnits::FluidOunces);
CHECK_PLDM_MATCH(NST_PLDM_SENSOR_UNIT_RADIANS, nst::PLDMSensorUnits::Radians);
CHECK_PLDM_MATCH(NST_PLDM_SENSOR_UNIT_STERADIANS, nst::PLDMSensorUnits::Steradians);
CHECK_PLDM_MATCH(NST_PLDM_SENSOR_UNIT_REVOLUTIONS, nst::PLDMSensorUnits::Revolutions);
CHECK_PLDM_MATCH(NST_PLDM_SENSOR_UNIT_CYCLES, nst::PLDMSensorUnits::Cycles);
CHECK_PLDM_MATCH(NST_PLDM_SENSOR_UNIT_GRAVITIES, nst::PLDMSensorUnits::Gravities);
CHECK_PLDM_MATCH(NST_PLDM_SENSOR_UNIT_OUNCES, nst::PLDMSensorUnits::Ounces);
CHECK_PLDM_MATCH(NST_PLDM_SENSOR_UNIT_POUNDS, nst::PLDMSensorUnits::Pounds);
CHECK_PLDM_MATCH(NST_PLDM_SENSOR_UNIT_FOOT_POUNDS, nst::PLDMSensorUnits::FootPounds);
CHECK_PLDM_MATCH(NST_PLDM_SENSOR_UNIT_OUNCE_INCHES, nst::PLDMSensorUnits::OunceInches);
CHECK_PLDM_MATCH(NST_PLDM_SENSOR_UNIT_GAUSS, nst::PLDMSensorUnits::Gauss);
CHECK_PLDM_MATCH(NST_PLDM_SENSOR_UNIT_GILBERTS, nst::PLDMSensorUnits::Gilberts);
CHECK_PLDM_MATCH(NST_PLDM_SENSOR_UNIT_HENRIES, nst::PLDMSensorUnits::Henries);
CHECK_PLDM_MATCH(NST_PLDM_SENSOR_UNIT_FARADS, nst::PLDMSensorUnits::Farads);
CHECK_PLDM_MATCH(NST_PLDM_SENSOR_UNIT_OHMS, nst::PLDMSensorUnits::Ohms);
CHECK_PLDM_MATCH(NST_PLDM_SENSOR_UNIT_SIEMENS, nst::PLDMSensorUnits::Siemens);
CHECK_PLDM_MATCH(NST_PLDM_SENSOR_UNIT_MOLES, nst::PLDMSensorUnits::Moles);
CHECK_PLDM_MATCH(NST_PLDM_SENSOR_UNIT_BECQUERELS, nst::PLDMSensorUnits::Becquerels);
CHECK_PLDM_MATCH(NST_PLDM_SENSOR_UNIT_PPM, nst::PLDMSensorUnits::PPM);
CHECK_PLDM_MATCH(NST_PLDM_SENSOR_UNIT_DECIBELS, nst::PLDMSensorUnits::Decibels);
CHECK_PLDM_MATCH(NST_PLDM_SENSOR_UNIT_DB_A, nst::PLDMSensorUnits::DbA);
CHECK_PLDM_MATCH(NST_PLDM_SENSOR_UNIT_DB_C, nst::PLDMSensorUnits::DbC);
CHECK_PLDM_MATCH(NST_PLDM_SENSOR_UNIT_GRAYS, nst::PLDMSensorUnits::Grays);
CHECK_PLDM_MATCH(NST_PLDM_SENSOR_UNIT_SIEVERTS, nst::PLDMSensorUnits::Sieverts);
CHECK_PLDM_MATCH(NST_PLDM_SENSOR_UNIT_COLOR_TEMPERATURE_DEGREES_K, nst::PLDMSensorUnits::ColorTemperatureDegreesK);
CHECK_PLDM_MATCH(NST_PLDM_SENSOR_UNIT_BITS, nst::PLDMSensorUnits::Bits);
CHECK_PLDM_MATCH(NST_PLDM_SENSOR_UNIT_BYTES, nst::PLDMSensorUnits::Bytes);
CHECK_PLDM_MATCH(NST_PLDM_SENSOR_UNIT_WORDS, nst::PLDMSensorUnits::Words);
CHECK_PLDM_MATCH(NST_PLDM_SENSOR_UNIT_DOUBLE_WORDS, nst::PLDMSensorUnits::DoubleWords);
CHECK_PLDM_MATCH(NST_PLDM_SENSOR_UNIT_QUAD_WORDS, nst::PLDMSensorUnits::QuadWords);
CHECK_PLDM_MATCH(NST_PLDM_SENSOR_UNIT_PERCENTAGE, nst::PLDMSensorUnits::Percentage);
CHECK_PLDM_MATCH(NST_PLDM_SENSOR_UNIT_PASCALS, nst::PLDMSensorUnits::Pascals);
CHECK_PLDM_MATCH(NST_PLDM_SENSOR_UNIT_COUNTS, nst::PLDMSensorUnits::Counts);
CHECK_PLDM_MATCH(NST_PLDM_SENSOR_UNIT_GRAMS, nst::PLDMSensorUnits::Grams);
CHECK_PLDM_MATCH(NST_PLDM_SENSOR_UNIT_NEWTON_METERS, nst::PLDMSensorUnits::NewtonMeters);
CHECK_PLDM_MATCH(NST_PLDM_SENSOR_UNIT_HITS, nst::PLDMSensorUnits::Hits);
CHECK_PLDM_MATCH(NST_PLDM_SENSOR_UNIT_MISSES, nst::PLDMSensorUnits::Misses);
CHECK_PLDM_MATCH(NST_PLDM_SENSOR_UNIT_RETRIES, nst::PLDMSensorUnits::Retries);
CHECK_PLDM_MATCH(NST_PLDM_SENSOR_UNIT_OVERRUNS_OVERFLOWS, nst::PLDMSensorUnits::OverrunsOverflows);
CHECK_PLDM_MATCH(NST_PLDM_SENSOR_UNIT_UNDERRUNS, nst::PLDMSensorUnits::Underruns);
CHECK_PLDM_MATCH(NST_PLDM_SENSOR_UNIT_COLLISIONS, nst::PLDMSensorUnits::Collisions);
CHECK_PLDM_MATCH(NST_PLDM_SENSOR_UNIT_PACKETS, nst::PLDMSensorUnits::Packets);
CHECK_PLDM_MATCH(NST_PLDM_SENSOR_UNIT_MESSAGES, nst::PLDMSensorUnits::Messages);
CHECK_PLDM_MATCH(NST_PLDM_SENSOR_UNIT_CHARACTERS, nst::PLDMSensorUnits::Characters);
CHECK_PLDM_MATCH(NST_PLDM_SENSOR_UNIT_ERRORS, nst::PLDMSensorUnits::Errors);
CHECK_PLDM_MATCH(NST_PLDM_SENSOR_UNIT_CORRECTED_ERRORS, nst::PLDMSensorUnits::CorrectedErrors);
CHECK_PLDM_MATCH(NST_PLDM_SENSOR_UNIT_UNCORRECTABLE_ERRORS, nst::PLDMSensorUnits::UncorrectableErrors);
CHECK_PLDM_MATCH(NST_PLDM_SENSOR_UNIT_SQUARE_MILS, nst::PLDMSensorUnits::SquareMils);
CHECK_PLDM_MATCH(NST_PLDM_SENSOR_UNIT_SQUARE_INCHES, nst::PLDMSensorUnits::SquareInches);
CHECK_PLDM_MATCH(NST_PLDM_SENSOR_UNIT_SQUARE_FEET, nst::PLDMSensorUnits::SquareFeet);
CHECK_PLDM_MATCH(NST_PLDM_SENSOR_UNIT_SQUARE_CENTIMETERS, nst::PLDMSensorUnits::SquareCentimeters);
CHECK_PLDM_MATCH(NST_PLDM_SENSOR_UNIT_SQUARE_METERS, nst::PLDMSensorUnits::SquareMeters);
CHECK_PLDM_MATCH(NST_PLDM_SENSOR_UNIT_OEM_UNIT, nst::PLDMSensorUnits::OEMUnit);
#undef CHECK_PLDM_MATCH

#define CHECK_GPU_MGMT_MATCH(c_enum, cpp_enum) static_assert(static_cast<uint16_t>(c_enum) == static_cast<uint16_t>(cpp_enum), #c_enum " must match " #cpp_enum)
CHECK_GPU_MGMT_MATCH(NST_GPU_MGMT_UNIT_NONE, nst::GPUMgmtUnits::None);
CHECK_GPU_MGMT_MATCH(NST_GPU_MGMT_UNIT_ABSOLUTE_HUMIDITY, nst::GPUMgmtUnits::AbsoluteHumidity);
CHECK_GPU_MGMT_MATCH(NST_GPU_MGMT_UNIT_LINEAR_VELOCITY, nst::GPUMgmtUnits::LinearVelocity);
CHECK_GPU_MGMT_MATCH(NST_GPU_MGMT_UNIT_ROTATIONAL_ACCELERATION, nst::GPUMgmtUnits::RotationalAcceleration);
#undef CHECK_GPU_MGMT_MATCH

}

extern "C"
{

    char const *nst_status_string(nst_status_t status)
    {
        switch(status)
        {
        case NST_STATUS_OK:
            return "ok";
        case NST_STATUS_INVALID_ARGUMENT:
            return "invalid argument";
        case NST_STATUS_BUFFER_TOO_SMALL:
            return "buffer too small";
        case NST_STATUS_OUT_OF_MEMORY:
            return "out of memory";
        case NST_STATUS_RUNTIME_ERROR:
            return "runtime error";
        case NST_STATUS_UNKNOWN_ERROR:
            return "unknown error";
        }
        return "unknown status";
    }

    nst_status_t nst_create(nst_t **out_nst)
    {
        if(!out_nst)
            return NST_STATUS_INVALID_ARGUMENT;

        *out_nst = nullptr;
        return translate_exceptions(
            [out_nst]
            {
                auto created = nst::Nst::Create();
                if(!created)
                    throw std::bad_alloc();
                auto context = std::make_unique<nst_context>(std::move(created));
                *out_nst = context.release();
            });
    }

    void nst_destroy(nst_t *nst)
    {
        if(!nst)
            return;

        // Takes ownership of `nst` and frees it when this scope exits (RAII);
        // the guard exists for its destructor, so it is intentionally not read.
        // cppcheck-suppress unreadVariable
        std::unique_ptr<nst_t> owned_context(nst);
    }

    char const *nst_version(void)
    {
        return nst::Nst::Version().data();
    }

    nst_status_t nst_config_set_active(nst_t *nst, bool active)
    {
        if(!nst)
            return NST_STATUS_INVALID_ARGUMENT;
        return translate_exceptions([nst, active] { nst->impl->SetConfig(nst::ConfigKey::ACTIVE, active); });
    }

    nst_status_t nst_config_get_active(nst_t const *nst, bool *out_active)
    {
        if(!nst || !out_active)
            return NST_STATUS_INVALID_ARGUMENT;
        return translate_exceptions([nst, out_active] { *out_active = std::get<bool>(nst->impl->GetConfig(nst::ConfigKey::ACTIVE)); });
    }

    nst_status_t nst_config_set_endpoint_url(nst_t *nst, char const *endpoint_url)
    {
        return set_string_config(nst, nst::ConfigKey::ENDPOINT_URL, endpoint_url);
    }

    nst_status_t nst_config_get_endpoint_url(nst_t const *nst, char *buffer, size_t buffer_size, size_t *out_required_size)
    {
        return get_string_config(nst, nst::ConfigKey::ENDPOINT_URL, buffer, buffer_size, out_required_size);
    }

    nst_status_t nst_config_set_transport_packet_size(nst_t *nst, uint64_t packet_size)
    {
        if(!nst)
            return NST_STATUS_INVALID_ARGUMENT;
        return translate_exceptions([nst, packet_size] { nst->impl->SetConfig(nst::ConfigKey::TRANSPORT_PACKET_SIZE, packet_size); });
    }

    nst_status_t nst_config_get_transport_packet_size(nst_t const *nst, uint64_t *out_packet_size)
    {
        if(!nst || !out_packet_size)
            return NST_STATUS_INVALID_ARGUMENT;
        return translate_exceptions([nst, out_packet_size] { *out_packet_size = std::get<uint64_t>(nst->impl->GetConfig(nst::ConfigKey::TRANSPORT_PACKET_SIZE)); });
    }

    nst_status_t nst_config_set_manifest_auto_send(nst_t *nst, bool auto_send)
    {
        if(!nst)
            return NST_STATUS_INVALID_ARGUMENT;
        return translate_exceptions([nst, auto_send] { nst->impl->SetConfig(nst::ConfigKey::MANIFEST_AUTO_SEND, auto_send); });
    }

    nst_status_t nst_config_get_manifest_auto_send(nst_t const *nst, bool *out_auto_send)
    {
        if(!nst || !out_auto_send)
            return NST_STATUS_INVALID_ARGUMENT;
        return translate_exceptions([nst, out_auto_send] { *out_auto_send = std::get<bool>(nst->impl->GetConfig(nst::ConfigKey::MANIFEST_AUTO_SEND)); });
    }

    nst_status_t nst_config_set_manifest_interval_ms(nst_t *nst, uint64_t interval_ms)
    {
        if(!nst)
            return NST_STATUS_INVALID_ARGUMENT;
        return translate_exceptions([nst, interval_ms] { nst->impl->SetConfig(nst::ConfigKey::MANIFEST_INTERVAL_MS, interval_ms); });
    }

    nst_status_t nst_config_get_manifest_interval_ms(nst_t const *nst, uint64_t *out_interval_ms)
    {
        if(!nst || !out_interval_ms)
            return NST_STATUS_INVALID_ARGUMENT;
        return translate_exceptions([nst, out_interval_ms] { *out_interval_ms = std::get<uint64_t>(nst->impl->GetConfig(nst::ConfigKey::MANIFEST_INTERVAL_MS)); });
    }

    nst_status_t nst_config_set_telemetry_auto_send(nst_t *nst, bool auto_send)
    {
        if(!nst)
            return NST_STATUS_INVALID_ARGUMENT;
        return translate_exceptions([nst, auto_send] { nst->impl->SetConfig(nst::ConfigKey::TELEMETRY_AUTO_SEND, auto_send); });
    }

    nst_status_t nst_config_get_telemetry_auto_send(nst_t const *nst, bool *out_auto_send)
    {
        if(!nst || !out_auto_send)
            return NST_STATUS_INVALID_ARGUMENT;
        return translate_exceptions([nst, out_auto_send] { *out_auto_send = std::get<bool>(nst->impl->GetConfig(nst::ConfigKey::TELEMETRY_AUTO_SEND)); });
    }

    nst_status_t nst_config_set_telemetry_interval_ms(nst_t *nst, uint64_t interval_ms)
    {
        if(!nst)
            return NST_STATUS_INVALID_ARGUMENT;
        return translate_exceptions([nst, interval_ms] { nst->impl->SetConfig(nst::ConfigKey::TELEMETRY_INTERVAL_MS, interval_ms); });
    }

    nst_status_t nst_config_get_telemetry_interval_ms(nst_t const *nst, uint64_t *out_interval_ms)
    {
        if(!nst || !out_interval_ms)
            return NST_STATUS_INVALID_ARGUMENT;
        return translate_exceptions([nst, out_interval_ms] { *out_interval_ms = std::get<uint64_t>(nst->impl->GetConfig(nst::ConfigKey::TELEMETRY_INTERVAL_MS)); });
    }

    nst_status_t nst_config_set_system_uuid(nst_t *nst, uint8_t const *uuid)
    {
        if(!nst)
            return NST_STATUS_INVALID_ARGUMENT;
        return translate_exceptions(
            [nst, uuid]
            {
                std::optional<nst::SystemUUID> value;
                if(uuid)
                {
                    value.emplace();
                    std::copy_n(uuid, value->size(), value->data());
                }
                nst->impl->SetConfig(nst::ConfigKey::SYSTEM_UUID, value);
            });
    }

    nst_status_t nst_config_get_system_uuid(nst_t const *nst, uint8_t *out_uuid, bool *out_enabled)
    {
        if(!nst || !out_uuid || !out_enabled)
            return NST_STATUS_INVALID_ARGUMENT;
        return translate_exceptions(
            [nst, out_uuid, out_enabled]
            {
                const auto value = std::get<std::optional<nst::SystemUUID>>(nst->impl->GetConfig(nst::ConfigKey::SYSTEM_UUID));
                const auto bytes = value.value_or(nst::SystemUUID{});
                std::copy(bytes.begin(), bytes.end(), out_uuid);
                *out_enabled = value.has_value();
            });
    }

    nst_status_t nst_config_set_dispatch_failure_policy(nst_t *nst, nst_dispatch_failure_policy_t policy)
    {
        if(!nst || (policy != NST_DISPATCH_FAILURE_DISCARD_BUFFERED && policy != NST_DISPATCH_FAILURE_RETAIN_BUFFERED))
            return NST_STATUS_INVALID_ARGUMENT;
        return translate_exceptions([nst, policy] { nst->impl->SetConfig(nst::ConfigKey::DISPATCH_FAILURE_POLICY, static_cast<nst::DispatchFailurePolicy>(policy)); });
    }

    nst_status_t nst_config_get_dispatch_failure_policy(nst_t const *nst, nst_dispatch_failure_policy_t *out_policy)
    {
        if(!nst || !out_policy)
            return NST_STATUS_INVALID_ARGUMENT;
        return translate_exceptions(
            [nst, out_policy] { *out_policy = static_cast<nst_dispatch_failure_policy_t>(std::get<nst::DispatchFailurePolicy>(nst->impl->GetConfig(nst::ConfigKey::DISPATCH_FAILURE_POLICY))); });
    }

    nst_status_t nst_config_set_actuation_endpoint_url(nst_t *nst, char const *endpoint_url)
    {
        return set_string_config(nst, nst::ConfigKey::ACTUATION_ENDPOINT_URL, endpoint_url);
    }

    nst_status_t nst_config_get_actuation_endpoint_url(nst_t const *nst, char *buffer, size_t buffer_size, size_t *out_required_size)
    {
        return get_string_config(nst, nst::ConfigKey::ACTUATION_ENDPOINT_URL, buffer, buffer_size, out_required_size);
    }

    nst_status_t nst_add_device(nst_t *nst, uint32_t iana_id, uint32_t schema_id, uint64_t device_id, nst_device_t **out_device)
    {
        if(!nst || !out_device)
            return NST_STATUS_INVALID_ARGUMENT;

        *out_device = nullptr;
        return translate_exceptions(
            [nst, iana_id, schema_id, device_id, out_device]
            {
                auto *cpp_device = nst->impl->AddDevice(iana_id, schema_id, device_id);
                if(auto existing = std::find_if(nst->devices.begin(), nst->devices.end(), [cpp_device](const std::unique_ptr<nst_device> &device) { return device->impl == cpp_device; });
                    existing != nst->devices.end())
                {
                    *out_device = existing->get();
                    return;
                }
                nst->devices.push_back(std::make_unique<nst_device>(cpp_device));
                *out_device = nst->devices.back().get();
            });
    }

    nst_status_t nst_remove_device(nst_t *nst, nst_device_t const *device)
    {
        if(!nst || !device)
            return NST_STATUS_INVALID_ARGUMENT;

        auto existing = std::find_if(nst->devices.begin(), nst->devices.end(), [device](const std::unique_ptr<nst_device> &candidate) { return candidate.get() == device; });
        if(existing == nst->devices.end())
            return NST_STATUS_INVALID_ARGUMENT;
        return translate_exceptions(
            [nst, existing]
            {
                nst->impl->RemoveDevice((*existing)->impl);
                nst->devices.erase(existing);
            });
    }

    nst_status_t nst_device_acquire_reading(nst_device_t *device, int32_t sensor_id, nst_precision_t precision, uint16_t interval_ms, nst_reading_t **out_reading)
    {
        if(!device || !out_reading)
            return NST_STATUS_INVALID_ARGUMENT;

        *out_reading = nullptr;
        auto const precision_value = static_cast<int>(precision);
        if(precision_value < static_cast<int>(NST_PRECISION_INT16) || precision_value >= static_cast<int>(NST_PRECISION_COUNT))
            return NST_STATUS_INVALID_ARGUMENT;
        auto const cpp_precision = static_cast<nst::Nst::Precision>(precision_value);

        return translate_exceptions(
            [device, sensor_id, cpp_precision, interval_ms, out_reading]
            {
                auto *cpp_reading = device->impl->AcquireReading(sensor_id, cpp_precision, interval_ms);
                try
                {
                    auto reading = std::make_unique<nst_reading>(cpp_reading);
                    *out_reading = reading.release();
                }
                catch(...)
                {
                    device->impl->ReleaseReading(cpp_reading);
                    throw;
                }
            });
    }

    nst_status_t nst_device_release_reading(nst_device_t *device, nst_reading_t *reading)
    {
        if(!device || !reading)
            return NST_STATUS_INVALID_ARGUMENT;
        return translate_exceptions(
            [device, reading]
            {
                std::unique_ptr<nst_reading_t> owned_reading(reading);
                device->impl->ReleaseReading(owned_reading->impl);
            });
    }

    nst_status_t nst_reading_add_window(nst_reading_t *reading, nst_window_reading_t const *window_reading)
    {
        if(!reading || !window_reading)
            return NST_STATUS_INVALID_ARGUMENT;

        return translate_exceptions([reading, window_reading] { reading->impl->AddWindowReading(*window_reading); });
    }

    nst_status_t nst_reading_add_int16(nst_reading_t *reading, int16_t value)
    {
        return add_reading_value(reading, value);
    }

    nst_status_t nst_reading_add_uint16(nst_reading_t *reading, uint16_t value)
    {
        return add_reading_value(reading, value);
    }

    nst_status_t nst_reading_add_int32(nst_reading_t *reading, int32_t value)
    {
        return add_reading_value(reading, value);
    }

    nst_status_t nst_reading_add_uint32(nst_reading_t *reading, uint32_t value)
    {
        return add_reading_value(reading, value);
    }

    nst_status_t nst_reading_add_int64(nst_reading_t *reading, int64_t value)
    {
        return add_reading_value(reading, value);
    }

    nst_status_t nst_reading_add_uint64(nst_reading_t *reading, uint64_t value)
    {
        return add_reading_value(reading, value);
    }

    nst_status_t nst_reading_add_float32(nst_reading_t *reading, float value)
    {
        return add_reading_value(reading, value);
    }

    nst_status_t nst_reading_add_float64(nst_reading_t *reading, double value)
    {
        return add_reading_value(reading, value);
    }

    nst_status_t nst_reading_add_byte(nst_reading_t *reading, uint8_t value)
    {
        return add_reading_value(reading, value);
    }

    nst_status_t nst_reading_add_bool(nst_reading_t *reading, bool value)
    {
        return add_reading_value(reading, value);
    }

    nst_status_t nst_device_acquire_snapshot(nst_device_t *device, nst_snapshot_t **out_snapshot)
    {
        if(!device || !out_snapshot)
            return NST_STATUS_INVALID_ARGUMENT;

        *out_snapshot = nullptr;
        return translate_exceptions(
            [device, out_snapshot]
            {
                auto *cpp_snapshot = device->impl->AcquireSnapshot();
                try
                {
                    auto snapshot = std::make_unique<nst_snapshot>(cpp_snapshot);
                    *out_snapshot = snapshot.release();
                }
                catch(...)
                {
                    device->impl->ReleaseSnapshot(cpp_snapshot);
                    throw;
                }
            });
    }

    nst_status_t nst_device_release_snapshot(nst_device_t *device, nst_snapshot_t *snapshot)
    {
        if(!device || !snapshot)
            return NST_STATUS_INVALID_ARGUMENT;
        return translate_exceptions(
            [device, snapshot]
            {
                std::unique_ptr<nst_snapshot_t> owned_snapshot(snapshot);
                device->impl->ReleaseSnapshot(owned_snapshot->impl);
            });
    }

    nst_status_t nst_device_set_power_knobs(nst_device_t *device, nst_knob_type_t type, nst_device_locator_t const *locators, size_t count,
        nst_power_knob_callback_t callback, // NOSONAR cpp:S5205: public C ABI requires a function pointer callback.
        void *user_data)
    {
        if(count > 0 && !callback)
            return NST_STATUS_INVALID_ARGUMENT;
        return nst_device_set_power_knobs_with_query(device, type, locators, count, callback, nullptr, user_data);
    }

    nst_status_t nst_device_set_power_knobs_with_query(nst_device_t *device, nst_knob_type_t type, nst_device_locator_t const *locators, size_t count,
        nst_power_knob_callback_t callback,             // NOSONAR cpp:S5205: public C ABI requires a function pointer callback.
        nst_power_knob_query_callback_t query_callback, // NOSONAR cpp:S5205: public C ABI requires a function pointer callback.
        void *user_data)
    {
        if(!device || (count > 0 && (!locators || (!callback && !query_callback))))
            return NST_STATUS_INVALID_ARGUMENT;
        if(type != NST_KNOB_CPU_POWER && type != NST_KNOB_GPU_POWER)
            return NST_STATUS_INVALID_ARGUMENT;
        if(std::any_of(locators, locators + count, [](const nst_device_locator_t &locator) { return !locator.uuid; }))
            return NST_STATUS_INVALID_ARGUMENT;

        return translate_exceptions(
            [device, type, locators, count, callback, query_callback, user_data]
            {
                std::vector<nst::DeviceLocator> devices;
                std::for_each(locators, locators + count,
                    [&devices](const nst_device_locator_t &locator)
                    {
                        nst::DeviceLocator &cpp_locator = devices.emplace_back(nst::DeviceLocator{ {}, locator.index });
                        memcpy(cpp_locator.uuid.data(), locator.uuid, cpp_locator.uuid.size());
                    });
                nst::PowerKnobCallback cpp_callback;
                if(callback)
                {
                    cpp_callback = [callback, user_data](const nst::DeviceLocator &locator, float watts)
                    {
                        const nst_device_locator_t c_locator{ locator.uuid.data(), locator.index };
                        return static_cast<nst::ActuationStatus>(callback(user_data, &c_locator, watts));
                    };
                }
                nst::PowerKnobQueryCallback cpp_query;
                if(query_callback)
                {
                    cpp_query = [query_callback, user_data](const nst::DeviceLocator &locator, float &watts)
                    {
                        const nst_device_locator_t c_locator{ locator.uuid.data(), locator.index };
                        return static_cast<nst::ActuationStatus>(query_callback(user_data, &c_locator, &watts));
                    };
                }
                device->impl->SetPowerKnobs(static_cast<nst::KnobType>(type), std::move(devices), std::move(cpp_callback), std::move(cpp_query));
            });
    }

    nst_status_t nst_snapshot_add_int16(nst_snapshot_t *snapshot, int32_t sensor_id, int16_t value)
    {
        return add_snapshot_value(snapshot, sensor_id, value);
    }

    nst_status_t nst_snapshot_add_uint16(nst_snapshot_t *snapshot, int32_t sensor_id, uint16_t value)
    {
        return add_snapshot_value(snapshot, sensor_id, value);
    }

    nst_status_t nst_snapshot_add_int32(nst_snapshot_t *snapshot, int32_t sensor_id, int32_t value)
    {
        return add_snapshot_value(snapshot, sensor_id, value);
    }

    nst_status_t nst_snapshot_add_uint32(nst_snapshot_t *snapshot, int32_t sensor_id, uint32_t value)
    {
        return add_snapshot_value(snapshot, sensor_id, value);
    }

    nst_status_t nst_snapshot_add_int64(nst_snapshot_t *snapshot, int32_t sensor_id, int64_t value)
    {
        return add_snapshot_value(snapshot, sensor_id, value);
    }

    nst_status_t nst_snapshot_add_uint64(nst_snapshot_t *snapshot, int32_t sensor_id, uint64_t value)
    {
        return add_snapshot_value(snapshot, sensor_id, value);
    }

    nst_status_t nst_snapshot_add_float32(nst_snapshot_t *snapshot, int32_t sensor_id, float value)
    {
        return add_snapshot_value(snapshot, sensor_id, value);
    }

    nst_status_t nst_snapshot_add_float64(nst_snapshot_t *snapshot, int32_t sensor_id, double value)
    {
        return add_snapshot_value(snapshot, sensor_id, value);
    }

    nst_status_t nst_snapshot_add_byte(nst_snapshot_t *snapshot, int32_t sensor_id, uint8_t value)
    {
        return add_snapshot_value(snapshot, sensor_id, value);
    }

    nst_status_t nst_snapshot_add_bool(nst_snapshot_t *snapshot, int32_t sensor_id, bool value)
    {
        return add_snapshot_value(snapshot, sensor_id, value);
    }

    nst_status_t nst_add_raw_payload(nst_t *nst, uint32_t iana_id, uint32_t payload_type_id, uint8_t const *data, uint16_t size)
    {
        if(!nst || !data || size == 0)
            return NST_STATUS_INVALID_ARGUMENT;

        return translate_exceptions([nst, iana_id, payload_type_id, data, size] { nst->impl->AddRawPayload(iana_id, payload_type_id, data, size); });
    }

#ifdef NST_ENABLE_STATISTICS
    nst_status_t nst_get_statistics_counter(nst_t const *nst, StatisticsCounter counter, uint64_t *out_value)
    {
        if(!nst || !out_value || !nst::Statistics::Valid(counter))
            return NST_STATUS_INVALID_ARGUMENT;
        return translate_exceptions([nst, counter, out_value] { *out_value = nst->impl->GetStatisticsCounter(counter); });
    }

    nst_status_t nst_reset_statistics_counter(nst_t *nst, StatisticsCounter counter)
    {
        if(!nst || !nst::Statistics::Valid(counter))
            return NST_STATUS_INVALID_ARGUMENT;
        return translate_exceptions([nst, counter] { nst->impl->ResetStatisticsCounter(counter); });
    }

    nst_status_t nst_reset_statistics(nst_t *nst)
    {
        if(!nst)
            return NST_STATUS_INVALID_ARGUMENT;
        return translate_exceptions([nst] { nst->impl->ResetStatistics(); });
    }
#endif

    nst_status_t nst_dispatch(nst_t *nst, bool *out_sent)
    {
        if(!nst || !out_sent)
            return NST_STATUS_INVALID_ARGUMENT;
        return translate_exceptions([nst, out_sent] { *out_sent = nst->impl->Dispatch(); });
    }

    nst_status_t nst_device_add_sensor(nst_device_t *device, nst_sensor_info_t const *sensor)
    {
        if(!device)
            return NST_STATUS_INVALID_ARGUMENT;

        nst::SensorInfo cpp_sensor;
        nst_status_t sensor_status = NST_STATUS_OK;
        if(auto const conversion_status = translate_exceptions([sensor, &cpp_sensor, &sensor_status] { sensor_status = to_cpp_sensor(sensor, cpp_sensor); }); conversion_status != NST_STATUS_OK)
            return conversion_status;
        if(sensor_status != NST_STATUS_OK)
            return sensor_status;

        return translate_exceptions([device, sensor = std::move(cpp_sensor)]() mutable { device->impl->AddSensor(std::move(sensor)); });
    }

    nst_status_t nst_device_remove_sensor(nst_device_t *device, int32_t sensor_id)
    {
        if(!device)
            return NST_STATUS_INVALID_ARGUMENT;
        return translate_exceptions([device, sensor_id] { device->impl->RemoveSensor(sensor_id); });
    }

    nst_status_t nst_device_dispatch_sensor_manifest(nst_device_t *device, int32_t const *sensor_ids, size_t count)
    {
        if(!device || (!sensor_ids && count > 0))
            return NST_STATUS_INVALID_ARGUMENT;
        return translate_exceptions([device, sensor_ids, count] { device->impl->DispatchSensorManifest(sensor_ids, count); });
    }

    nst_status_t nst_dispatch_manifest(nst_t *nst)
    {
        if(!nst)
            return NST_STATUS_INVALID_ARGUMENT;
        return translate_exceptions([nst] { nst->impl->DispatchManifest(); });
    }

    nst_status_t nst_device_find_sensor(nst_device_t const *device, char const *instance, char const *name, bool *out_found, nst_schema_sensor_t *out_sensor)
    {
        if(!device || !instance || !name || !out_found || !out_sensor)
            return NST_STATUS_INVALID_ARGUMENT;
        return translate_exceptions([device, instance, name, out_found, out_sensor] { report_schema_sensor(device->impl->FindSensor(instance, name), out_found, out_sensor); });
    }

    nst_status_t nst_schema_database_load(char const *path, nst_schema_database_t **out_database)
    {
        if(!path || !out_database)
            return NST_STATUS_INVALID_ARGUMENT;

        *out_database = nullptr;
        return translate_exceptions(
            [path, out_database]
            {
                auto database = std::make_unique<nst_schema_database>(nst::SchemaDatabase::Load(path));
                *out_database = database.release();
            });
    }

    void nst_schema_database_destroy(nst_schema_database_t *database)
    {
        // Takes ownership of `database` and frees it when this scope exits (RAII);
        // the guard exists for its destructor, so it is intentionally not read.
        // cppcheck-suppress unreadVariable
        std::unique_ptr<nst_schema_database_t> owned_database(database);
    }

    nst_status_t nst_schema_database_find_sensor(nst_schema_database_t const *database, uint32_t iana_id, uint32_t schema_id, char const *instance, char const *name, bool *out_found,
        nst_schema_sensor_t *out_sensor)
    {
        if(!database || !instance || !name || !out_found || !out_sensor)
            return NST_STATUS_INVALID_ARGUMENT;
        return translate_exceptions(
            [database, iana_id, schema_id, instance, name, out_found, out_sensor] { report_schema_sensor(database->impl->FindSensor(iana_id, schema_id, instance, name), out_found, out_sensor); });
    }

    nst_status_t nst_schema_database_get_sensor_manifest_json(nst_schema_database_t const *database, nst_device_identity_t const *devices, size_t device_count, char *buffer, size_t buffer_size,
        size_t *out_required_size)
    {
        if(!database || (!devices && device_count != 0) || !out_required_size)
            return NST_STATUS_INVALID_ARGUMENT;
        return copy_string_out(
            [database, devices, device_count]
            {
                std::vector<nst::DeviceIdentity> identities;
                identities.reserve(device_count);
                for(size_t i = 0; i < device_count; ++i)
                    identities.push_back(nst::DeviceIdentity{ devices[i].iana_id, devices[i].schema_id, devices[i].device_id });
                return database->impl->GetSensorManifestJson(identities);
            },
            buffer, buffer_size, out_required_size);
    }

    nst_status_t nst_set_schema_database(nst_t *nst, nst_schema_database_t const *database)
    {
        if(!nst)
            return NST_STATUS_INVALID_ARGUMENT;
        return translate_exceptions([nst, database] { nst->impl->SetSchemaDatabase(database ? database->impl : nullptr); });
    }

    nst_status_t nst_get_sensor_manifest_json(nst_t const *nst, char *buffer, size_t buffer_size, size_t *out_required_size)
    {
        if(!nst || !out_required_size)
            return NST_STATUS_INVALID_ARGUMENT;
        return copy_string_out([nst] { return nst->impl->GetSensorManifestJson(); }, buffer, buffer_size, out_required_size);
    }
}
