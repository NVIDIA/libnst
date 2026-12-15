// SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include <stddef.h>
#include <stdint.h>
#include "nst_common.h"
#ifdef NST_ENABLE_STATISTICS
#include "nst_statistics.h"
#endif

#ifndef __cplusplus
#include <stdbool.h>
#endif

/**
 * @file nst_c.h
 * @brief C-compatible API for libnst telemetry
 * @details This API wraps the C++ implementation behind opaque handles. All fallible functions return
 *          nst_status_t and report created objects or queried values through output parameters. No C++
 *          exception crosses this boundary. Configuration, telemetry additions, manifest updates,
 *          and manual/automatic dispatch are synchronized for valid live handles. Applications must
 *          externally serialize handle acquisition/release, device removal, and destruction against
 *          affected-handle use; the wrapper does not add separate device-bookkeeping synchronization.
 */

#ifdef __cplusplus
extern "C"
{
#endif

    /**
     * @typedef nst_t
     * @brief Opaque handle for a Nst instance
     */
    typedef struct nst_context nst_t;

    /**
     * @typedef nst_device_t
     * @brief Opaque handle for a device-scoped telemetry producer
     */
    typedef struct nst_device nst_device_t;

    /**
     * @typedef nst_reading_t
     * @brief Opaque handle for a sensor-major reading object
     */
    typedef struct nst_reading nst_reading_t;

    /**
     * @typedef nst_snapshot_t
     * @brief Opaque handle for a timestamp-major snapshot object
     */
    typedef struct nst_snapshot nst_snapshot_t;

    /**
     * @typedef nst_schema_database_t
     * @brief Opaque handle for an immutable, thread-safe sensor schema database
     */
    typedef struct nst_schema_database nst_schema_database_t;

    /**
     * @enum nst_status
     * @brief Status codes returned by fallible C API functions
     */
    typedef enum nst_status              // NOSONAR - Public C API must use a C-compatible enum.
    {
        NST_STATUS_OK = 0,               /**< Operation completed successfully */
        NST_STATUS_INVALID_ARGUMENT = 1, /**< A required handle, pointer, enum value, or buffer argument is invalid */
        NST_STATUS_BUFFER_TOO_SMALL = 2, /**< Caller-provided output buffer is too small */
        NST_STATUS_OUT_OF_MEMORY = 3,    /**< Memory allocation failed */
        NST_STATUS_RUNTIME_ERROR = 4,    /**< C++ implementation reported a runtime error */
        NST_STATUS_UNKNOWN_ERROR = 5     /**< Non-standard exception or unknown failure */
    } nst_status_t;

    /**
     * @enum nst_dispatch_failure_policy
     * @brief Controls buffered telemetry after a failed dispatch
     */
    typedef enum nst_dispatch_failure_policy       // NOSONAR - Public C API must use a C-compatible enum.
    {
        NST_DISPATCH_FAILURE_DISCARD_BUFFERED = 0, /**< Discard the failed batch */
        NST_DISPATCH_FAILURE_RETAIN_BUFFERED = 1   /**< Retain the failed batch */
    } nst_dispatch_failure_policy_t;

    /**
     * @enum nst_knob_type
     * @brief Kinds of actuatable knobs
     * @details Values mirror nst::KnobType exactly.
     */
    typedef enum nst_knob_type  // NOSONAR - Public C API must use a C-compatible enum.
    {
        NST_KNOB_CPU_POWER = 1, /**< CPU power limit in watts */
        NST_KNOB_GPU_POWER = 2  /**< GPU power limit in watts */
    } nst_knob_type_t;

    /**
     * @enum nst_actuation_status
     * @brief Outcome of applying a knob, reported to the actuation controller
     * @details Values mirror nst::ActuationStatus exactly. libnst reports UNSUPPORTED and
     *          INVALID_KNOB for knobs that are not registered; callbacks may return any value.
     */
    typedef enum nst_actuation_status            // NOSONAR - Public C API must use a C-compatible enum.
    {
        NST_ACTUATION_OK = 0,                    /**< Knob applied */
        NST_ACTUATION_FAILED = 1,                /**< The application failed to apply the knob */
        NST_ACTUATION_INVALID_VALUE = 2,         /**< The application rejected the value */
        NST_ACTUATION_AUTH_ERROR = 3,            /**< Authentication or authorization failed */
        NST_ACTUATION_NETWORK_ERROR = 4,         /**< Network failure or path closure; completion may be unresolved */
        NST_ACTUATION_KNOB_MANIFEST_CHANGED = 5, /**< The knob manifest changed */
        NST_ACTUATION_UNSUPPORTED = 6,           /**< Knob type not registered for the device */
        NST_ACTUATION_INVALID_KNOB = 7,          /**< Device or locator not registered */
        NST_ACTUATION_INTERNAL_ERROR = 100       /**< Internal error */
    } nst_actuation_status_t;

    /**
     * @struct nst_device_locator
     * @brief Selects the device behind a knob, one of several of the same kind on a device
     */
    typedef struct nst_device_locator
    {
        uint8_t const *uuid; /**< 16 opaque bytes; required */
        uint32_t index;      /**< Index within uuid */
    } nst_device_locator_t;

    /**
     * @brief Applies a power limit to one knob
     * @details Runs on the actuation I/O thread. Keep it short. Do not call actuation configuration
     *          functions or nst_remove_device() from it, and do not destroy the Nst instance from it.
     * @param user_data Pointer passed to nst_device_set_power_knobs()
     * @param device Registered locator of the knob's device; valid only during the call
     * @param watts Requested power limit in watts
     * @return Outcome reported to the controller
     */
    typedef nst_actuation_status_t (*nst_power_knob_callback_t)(void *user_data, nst_device_locator_t const *device, float watts);

    /**
     * @brief Reads the current power limit of one knob
     * @details Runs on the actuation I/O thread under the same rules as nst_power_knob_callback_t. The
     *          value is reported only when the callback returns NST_ACTUATION_OK.
     * @param user_data Pointer passed to nst_device_set_power_knobs_with_query()
     * @param device Registered locator of the knob's device; valid only during the call
     * @param watts Receives the current power limit in watts; never NULL
     * @return Outcome reported to the controller
     */
    typedef nst_actuation_status_t (*nst_power_knob_query_callback_t)(void *user_data, nst_device_locator_t const *device, float *watts);

    /**
     * @enum nst_precision
     * @brief Reading precision types
     * @details Values mirror nst::Nst::Precision exactly.
     */
    typedef enum nst_precision     // NOSONAR - Public C API must use a C-compatible enum.
    {
        NST_PRECISION_INT16 = 0,   /**< Signed 16-bit integer reading values */
        NST_PRECISION_UINT16 = 1,  /**< Unsigned 16-bit integer reading values */
        NST_PRECISION_INT32 = 2,   /**< Signed 32-bit integer reading values */
        NST_PRECISION_UINT32 = 3,  /**< Unsigned 32-bit integer reading values */
        NST_PRECISION_FLOAT32 = 4, /**< 32-bit floating-point reading values */
        NST_PRECISION_FLOAT64 = 5, /**< 64-bit floating-point reading values */
        NST_PRECISION_BYTE = 6,    /**< Unsigned byte reading values */
        NST_PRECISION_BOOL = 7,    /**< Boolean reading values */
        NST_PRECISION_INT64 = 8,   /**< Signed 64-bit integer reading values */
        NST_PRECISION_UINT64 = 9,  /**< Unsigned 64-bit integer reading values */
        NST_PRECISION_COUNT = 10   /**< Number of precision values; not a valid reading precision */
    } nst_precision_t;

    /**
     * @enum nst_sensor_unit_kind
     * @brief Discriminator for nst_sensor_unit_t
     */
    typedef enum nst_sensor_unit_kind // NOSONAR - Public C API must use a C-compatible enum.
    {
        NST_SENSOR_UNIT_PLDM = 0,     /**< Unit is a nst_pldm_sensor_unit_t */
        NST_SENSOR_UNIT_GPU_MGMT = 1  /**< Unit is a nst_gpu_mgmt_unit_t */
    } nst_sensor_unit_kind_t;

    /**
     * @enum nst_pldm_sensor_unit
     * @brief PLDM sensor unit types (Platform Monitoring and Control Specification DSP0248)
     * @details Values mirror the FlatBuffer schema `PLDMSensorUnits` enum exactly.
     */
    typedef enum nst_pldm_sensor_unit // NOSONAR - Public C API must use a C-compatible enum.
    {
        NST_PLDM_SENSOR_UNIT_NONE = 0,
        NST_PLDM_SENSOR_UNIT_UNSPECIFIED = 1,
        NST_PLDM_SENSOR_UNIT_DEGREES_C = 2,
        NST_PLDM_SENSOR_UNIT_DEGREES_F = 3,
        NST_PLDM_SENSOR_UNIT_KELVINS = 4,
        NST_PLDM_SENSOR_UNIT_VOLTS = 5,
        NST_PLDM_SENSOR_UNIT_AMPS = 6,
        NST_PLDM_SENSOR_UNIT_WATTS = 7,
        NST_PLDM_SENSOR_UNIT_JOULES = 8,
        NST_PLDM_SENSOR_UNIT_COULOMBS = 9,
        NST_PLDM_SENSOR_UNIT_VA = 10,
        NST_PLDM_SENSOR_UNIT_NITS = 11,
        NST_PLDM_SENSOR_UNIT_LUMENS = 12,
        NST_PLDM_SENSOR_UNIT_LUX = 13,
        NST_PLDM_SENSOR_UNIT_CANDELAS = 14,
        NST_PLDM_SENSOR_UNIT_KPA = 15,
        NST_PLDM_SENSOR_UNIT_PSI = 16,
        NST_PLDM_SENSOR_UNIT_NEWTONS = 17,
        NST_PLDM_SENSOR_UNIT_CFM = 18,
        NST_PLDM_SENSOR_UNIT_RPM = 19,
        NST_PLDM_SENSOR_UNIT_HERTZ = 20,
        NST_PLDM_SENSOR_UNIT_SECONDS = 21,
        NST_PLDM_SENSOR_UNIT_MINUTES = 22,
        NST_PLDM_SENSOR_UNIT_HOURS = 23,
        NST_PLDM_SENSOR_UNIT_DAYS = 24,
        NST_PLDM_SENSOR_UNIT_WEEKS = 25,
        NST_PLDM_SENSOR_UNIT_MILS = 26,
        NST_PLDM_SENSOR_UNIT_INCHES = 27,
        NST_PLDM_SENSOR_UNIT_FEET = 28,
        NST_PLDM_SENSOR_UNIT_CUBIC_INCHES = 29,
        NST_PLDM_SENSOR_UNIT_CUBIC_FEET = 30,
        NST_PLDM_SENSOR_UNIT_METERS = 31,
        NST_PLDM_SENSOR_UNIT_CUBIC_CENTIMETERS = 32,
        NST_PLDM_SENSOR_UNIT_CUBIC_METERS = 33,
        NST_PLDM_SENSOR_UNIT_LITERS = 34,
        NST_PLDM_SENSOR_UNIT_FLUID_OUNCES = 35,
        NST_PLDM_SENSOR_UNIT_RADIANS = 36,
        NST_PLDM_SENSOR_UNIT_STERADIANS = 37,
        NST_PLDM_SENSOR_UNIT_REVOLUTIONS = 38,
        NST_PLDM_SENSOR_UNIT_CYCLES = 39,
        NST_PLDM_SENSOR_UNIT_GRAVITIES = 40,
        NST_PLDM_SENSOR_UNIT_OUNCES = 41,
        NST_PLDM_SENSOR_UNIT_POUNDS = 42,
        NST_PLDM_SENSOR_UNIT_FOOT_POUNDS = 43,
        NST_PLDM_SENSOR_UNIT_OUNCE_INCHES = 44,
        NST_PLDM_SENSOR_UNIT_GAUSS = 45,
        NST_PLDM_SENSOR_UNIT_GILBERTS = 46,
        NST_PLDM_SENSOR_UNIT_HENRIES = 47,
        NST_PLDM_SENSOR_UNIT_FARADS = 48,
        NST_PLDM_SENSOR_UNIT_OHMS = 49,
        NST_PLDM_SENSOR_UNIT_SIEMENS = 50,
        NST_PLDM_SENSOR_UNIT_MOLES = 51,
        NST_PLDM_SENSOR_UNIT_BECQUERELS = 52,
        NST_PLDM_SENSOR_UNIT_PPM = 53,
        NST_PLDM_SENSOR_UNIT_DECIBELS = 54,
        NST_PLDM_SENSOR_UNIT_DB_A = 55,
        NST_PLDM_SENSOR_UNIT_DB_C = 56,
        NST_PLDM_SENSOR_UNIT_GRAYS = 57,
        NST_PLDM_SENSOR_UNIT_SIEVERTS = 58,
        NST_PLDM_SENSOR_UNIT_COLOR_TEMPERATURE_DEGREES_K = 59,
        NST_PLDM_SENSOR_UNIT_BITS = 60,
        NST_PLDM_SENSOR_UNIT_BYTES = 61,
        NST_PLDM_SENSOR_UNIT_WORDS = 62,
        NST_PLDM_SENSOR_UNIT_DOUBLE_WORDS = 63,
        NST_PLDM_SENSOR_UNIT_QUAD_WORDS = 64,
        NST_PLDM_SENSOR_UNIT_PERCENTAGE = 65,
        NST_PLDM_SENSOR_UNIT_PASCALS = 66,
        NST_PLDM_SENSOR_UNIT_COUNTS = 67,
        NST_PLDM_SENSOR_UNIT_GRAMS = 68,
        NST_PLDM_SENSOR_UNIT_NEWTON_METERS = 69,
        NST_PLDM_SENSOR_UNIT_HITS = 70,
        NST_PLDM_SENSOR_UNIT_MISSES = 71,
        NST_PLDM_SENSOR_UNIT_RETRIES = 72,
        NST_PLDM_SENSOR_UNIT_OVERRUNS_OVERFLOWS = 73,
        NST_PLDM_SENSOR_UNIT_UNDERRUNS = 74,
        NST_PLDM_SENSOR_UNIT_COLLISIONS = 75,
        NST_PLDM_SENSOR_UNIT_PACKETS = 76,
        NST_PLDM_SENSOR_UNIT_MESSAGES = 77,
        NST_PLDM_SENSOR_UNIT_CHARACTERS = 78,
        NST_PLDM_SENSOR_UNIT_ERRORS = 79,
        NST_PLDM_SENSOR_UNIT_CORRECTED_ERRORS = 80,
        NST_PLDM_SENSOR_UNIT_UNCORRECTABLE_ERRORS = 81,
        NST_PLDM_SENSOR_UNIT_SQUARE_MILS = 82,
        NST_PLDM_SENSOR_UNIT_SQUARE_INCHES = 83,
        NST_PLDM_SENSOR_UNIT_SQUARE_FEET = 84,
        NST_PLDM_SENSOR_UNIT_SQUARE_CENTIMETERS = 85,
        NST_PLDM_SENSOR_UNIT_SQUARE_METERS = 86,
        NST_PLDM_SENSOR_UNIT_OEM_UNIT = 255
    } nst_pldm_sensor_unit_t;

    /**
     * @enum nst_gpu_mgmt_unit
     * @brief GPU management sensor units
     * @details Values mirror the FlatBuffer schema `GPUMgmtUnits` enum exactly. Use these for
     *          units that have no PLDM equivalent.
     */
    typedef enum nst_gpu_mgmt_unit // NOSONAR - Public C API must use a C-compatible enum.
    {
        NST_GPU_MGMT_UNIT_NONE = 0,
        NST_GPU_MGMT_UNIT_ABSOLUTE_HUMIDITY = 1,      /**< Grams per cubic meter */
        NST_GPU_MGMT_UNIT_LINEAR_VELOCITY = 2,        /**< Meters per second */
        NST_GPU_MGMT_UNIT_ROTATIONAL_ACCELERATION = 3 /**< Radians per second squared */
    } nst_gpu_mgmt_unit_t;

    /**
     * @struct nst_sensor_unit
     * @brief Discriminated sensor unit, matching the FlatBuffer `Unit` union (PLDMUnit | GPUMgmtUnit)
     */
    typedef struct nst_sensor_unit
    {
        nst_sensor_unit_kind_t kind; /**< Selects which member of value is active */
        union
        {
            nst_pldm_sensor_unit_t pldm;  /**< PLDM unit when kind is NST_SENSOR_UNIT_PLDM */
            nst_gpu_mgmt_unit_t gpu_mgmt; /**< GPU management unit when kind is NST_SENSOR_UNIT_GPU_MGMT */
        } value;
    } nst_sensor_unit_t;

    /**
     * @struct nst_device_detail
     * @brief Device information containing the sensor
     * @details All strings are nullable. When this struct is supplied to nst_device_add_sensor(), string
     *          contents are copied before the call returns. If device_detail is present, model_name
     *          must be non-empty before the manifest is dispatched.
     */
    typedef struct nst_device_detail
    {
        char const *type;          /**< Type of device (RPP, RACK, Node, etc.) */
        char const *id;            /**< Identifier of the device */
        char const *manufacturer;  /**< Manufacturer name */
        char const *model_name;    /**< Required non-empty string when device_detail is present */
        char const *model_version; /**< Model version */
        char const *serial_number; /**< Device serial number */
        char const *hw_revision;   /**< Hardware revision */
    } nst_device_detail_t;

    /**
     * @struct nst_redfish_sensor_metadata
     * @brief Redfish-specific sensor metadata
     * @details All strings are nullable. When this struct is supplied to nst_device_add_sensor(), string
     *          contents are copied before the call returns.
     */
    typedef struct nst_redfish_sensor_metadata
    {
        char const *path; /**< Redfish URI path (e.g. https://<host>:<port>/redfish/v1/Chassis/1/Sensors/CPU0_Temp) */
    } nst_redfish_sensor_metadata_t;

    /**
     * @struct nst_sensor_info
     * @brief Describes a single sensor for the sensor manifest
     * @details nst_device_add_sensor() copies the pointed-to metadata into the Nst instance. The caller may
     *          release or mutate this struct and any pointed-to strings after nst_device_add_sensor() returns.
     */
    typedef struct nst_sensor_info
    {
        int32_t sensor_id;                                     /**< Signed 32-bit sensor identifier; every value is valid and must match nst_device_acquire_reading() */
        nst_sensor_unit_t unit;                                /**< Sensor unit: a PLDM or GPU management unit value */
        nst_device_detail_t const *device_detail;              /**< Optional; NULL means no DeviceDetail is sent on the wire */
        nst_redfish_sensor_metadata_t const *redfish_metadata; /**< Optional; NULL means no Redfish metadata is sent */
    } nst_sensor_info_t;

    /**
     * @struct nst_schema_sensor
     * @brief A sensor resolved from the schema database
     */
    typedef struct nst_schema_sensor
    {
        int32_t sensor_id;         /**< Device-scoped sensor ID to stream: SensorIdBase + IdOffset */
        nst_precision_t precision; /**< Wire value type of the sensor's SensorSpec */
        nst_sensor_unit_t unit;    /**< Unit of the sensor's SensorSpec */
    } nst_schema_sensor_t;

    /**
     * @struct nst_device_identity
     * @brief Compact device identity, as passed to nst_add_device()
     */
    typedef struct nst_device_identity
    {
        uint32_t iana_id;   /**< IANA enterprise number */
        uint32_t schema_id; /**< Compact 28-bit schema identifier */
        uint64_t device_id; /**< Compact 62-bit device identifier */
    } nst_device_identity_t;

    /**
     * @brief Get a generic static description for a nst_status_t value
     * @param status Status code to describe
     * @return Static, null-terminated description string
     */
    char const *nst_status_string(nst_status_t status);

    /**
     * @brief Create a new Nst instance
     * @param out_nst Receives the created Nst handle on success
     * @return NST_STATUS_OK on success; otherwise a status describing the failure
     */
    nst_status_t nst_create(nst_t **out_nst);

    /**
     * @brief Destroy a previously created Nst instance
     * @details Release all reading and snapshot handles before destroying their devices or this
     *          parent instance. All device and child handles are invalid after this call.
     * @param nst Nst handle returned by nst_create(); NULL is allowed
     */
    void nst_destroy(nst_t *nst);

    /**
     * @brief Get the Nst statically embedded version string
     * @return Static, null-terminated version string
     */
    char const *nst_version(void);

    /**
     * @brief Set whether telemetry dispatch is active
     * @param nst Nst instance returned by nst_create()
     * @param active true to enable telemetry dispatch, false to disable it
     * @return NST_STATUS_OK on success; otherwise a status describing the failure
     */
    nst_status_t nst_config_set_active(nst_t *nst, bool active);

    /**
     * @brief Get whether telemetry dispatch is active
     * @param nst Nst instance returned by nst_create()
     * @param out_active Receives the active state on success
     * @return NST_STATUS_OK on success; otherwise a status describing the failure
     */
    nst_status_t nst_config_get_active(nst_t const *nst, bool *out_active);

    /**
     * @brief Set the endpoint URL for telemetry transport
     * @param nst Nst instance returned by nst_create()
     * @param endpoint_url Null-terminated endpoint URL string
     * @return NST_STATUS_OK on success; otherwise a status describing the failure
     */
    nst_status_t nst_config_set_endpoint_url(nst_t *nst, char const *endpoint_url);

    /**
     * @brief Get the endpoint URL for telemetry transport
     * @param nst Nst instance returned by nst_create()
     * @param buffer Caller-provided destination buffer; may be NULL to query the required size
     * @param buffer_size Size of buffer in bytes
     * @param out_required_size Receives the required size in bytes, including the terminating null byte
     * @return NST_STATUS_OK when buffer receives the URL, or NST_STATUS_BUFFER_TOO_SMALL when buffer is NULL or too small
     */
    nst_status_t nst_config_get_endpoint_url(nst_t const *nst, char *buffer, size_t buffer_size, size_t *out_required_size);

    /**
     * @brief Set the maximum transport packet size
     * @param nst Nst instance returned by nst_create()
     * @param packet_size Maximum packet size in bytes, for transports that support it
     * @return NST_STATUS_OK on success; otherwise a status describing the failure
     */
    nst_status_t nst_config_set_transport_packet_size(nst_t *nst, uint64_t packet_size);

    /**
     * @brief Get the maximum transport packet size
     * @param nst Nst instance returned by nst_create()
     * @param out_packet_size Receives the packet size in bytes on success
     * @return NST_STATUS_OK on success; otherwise a status describing the failure
     */
    nst_status_t nst_config_get_transport_packet_size(nst_t const *nst, uint64_t *out_packet_size);

    /**
     * @brief Set whether the sensor manifest is sent automatically on the shared worker
     * @param nst Nst instance returned by nst_create()
     * @param auto_send true to enable periodic manifest sends, false to disable them
     * @return NST_STATUS_OK on success; otherwise a status describing the failure
     */
    nst_status_t nst_config_set_manifest_auto_send(nst_t *nst, bool auto_send);

    /**
     * @brief Get whether the sensor manifest is sent automatically on the shared worker
     * @param nst Nst instance returned by nst_create()
     * @param out_auto_send Receives the manifest auto-send state on success
     * @return NST_STATUS_OK on success; otherwise a status describing the failure
     */
    nst_status_t nst_config_get_manifest_auto_send(nst_t const *nst, bool *out_auto_send);

    /**
     * @brief Set the interval between automatic sensor manifest sends
     * @param nst Nst instance returned by nst_create()
     * @param interval_ms Interval in milliseconds
     * @return NST_STATUS_OK on success; otherwise a status describing the failure
     */
    nst_status_t nst_config_set_manifest_interval_ms(nst_t *nst, uint64_t interval_ms);

    /**
     * @brief Get the interval between automatic sensor manifest sends
     * @param nst Nst instance returned by nst_create()
     * @param out_interval_ms Receives the interval in milliseconds on success
     * @return NST_STATUS_OK on success; otherwise a status describing the failure
     */
    nst_status_t nst_config_get_manifest_interval_ms(nst_t const *nst, uint64_t *out_interval_ms);

    /** Configure automatic telemetry dispatch (disabled by default). */
    nst_status_t nst_config_set_telemetry_auto_send(nst_t *nst, bool auto_send);

    /** Query whether automatic telemetry dispatch is enabled. */
    nst_status_t nst_config_get_telemetry_auto_send(nst_t const *nst, bool *out_auto_send);

    /** Configure the first-data telemetry deadline in milliseconds (default 1000; zero is invalid). */
    nst_status_t nst_config_set_telemetry_interval_ms(nst_t *nst, uint64_t interval_ms);

    /** Query the telemetry auto-dispatch interval. */
    nst_status_t nst_config_get_telemetry_interval_ms(nst_t const *nst, uint64_t *out_interval_ms);

    /**
     * @brief Configure optional type 3 generation. NULL disables it (the default).
     * @param uuid Non-NULL must reference 16 readable bytes, copied exactly.
     * Every byte pattern, including all-zero, enables generation. Callers own text
     * conversion. Runtime changes apply to the next dispatch, including buffered
     * telemetry, without flushing data or resetting deadlines.
     */
    nst_status_t nst_config_set_system_uuid(nst_t *nst, uint8_t const *uuid);

    /**
     * @brief Copy system UUID configuration into caller-owned outputs.
     * @param out_uuid Required pointer to 16 writable bytes; zeroed when disabled.
     * @param out_enabled Required output distinguishing disabled from all-zero UUID.
     */
    nst_status_t nst_config_get_system_uuid(nst_t const *nst, uint8_t *out_uuid, bool *out_enabled);

    /** Configure how a failed nonempty telemetry dispatch affects buffered data. */
    nst_status_t nst_config_set_dispatch_failure_policy(nst_t *nst, nst_dispatch_failure_policy_t policy);

    /** Query the telemetry dispatch failure policy. */
    nst_status_t nst_config_get_dispatch_failure_policy(nst_t const *nst, nst_dispatch_failure_policy_t *out_policy);

    /**
     * @brief Set the actuation control channel endpoint
     * @details The channel connects once the endpoint is non-empty and announces every device's
     *          registered knobs on every connection; with no knobs registered it announces nothing until
     *          some are, or until withdrawing them. An empty string clears all knob registrations
     *          and disconnects, waiting for in-flight callbacks before returning. Register knobs again
     *          to use them after re-enabling.
     *          Clearing or replacing the endpoint attempts terminal responses before disconnecting,
     *          without waiting for a running callback. Results recorded before closure are preserved;
     *          unresolved knobs report NETWORK_ERROR. A callback selected for execution before closure
     *          may begin or finish after disconnection; later knobs are skipped. It may already have
     *          applied its knob; retrying may be unsafe. Responses are best effort and subject to the
     *          TCP send timeout. The setter still waits for callback cleanup before returning; a
     *          replacement channel starts after cleanup.
     * @param nst Nst instance returned by nst_create()
     * @param endpoint_url Null-terminated tcp:// URL, e.g. "tcp://controller:9100" or "tcp://:9100?listen"
     * @return NST_STATUS_OK on success; otherwise a status describing the failure
     */
    nst_status_t nst_config_set_actuation_endpoint_url(nst_t *nst, char const *endpoint_url);

    /** Get the actuation endpoint; buffer semantics match nst_config_get_endpoint_url(). */
    nst_status_t nst_config_get_actuation_endpoint_url(nst_t const *nst, char *buffer, size_t buffer_size, size_t *out_required_size);

    /**
     * @brief Add or retrieve a device
     * @param nst Nst instance returned by nst_create()
     * @param iana_id IANA enterprise number, preserved as 32 bits
     * @param schema_id Compact schema ID, limited to 28 bits
     * @param device_id Compact device ID, limited to 62 bits
     * @param out_device Receives a device handle owned by the Nst instance
     * @return NST_STATUS_OK on success; otherwise a status describing the failure
     */
    nst_status_t nst_add_device(nst_t *nst, uint32_t iana_id, uint32_t schema_id, uint64_t device_id, nst_device_t **out_device);

    /**
     * @brief Remove a device and invalidate its child handles
     * @details Release every reading and snapshot acquired from this device before calling this
     *          function. After successful removal, the device and its child handles must not be used.
     * @param nst Nst instance that owns the device
     * @param device Device returned by nst_add_device()
     * @return NST_STATUS_OK on success; otherwise a status describing the failure
     */
    nst_status_t nst_remove_device(nst_t *nst, nst_device_t const *device);

    /**
     * @brief Acquire a reading for a specific sensor
     * @param device Device returned by nst_add_device()
     * @param sensor_id Unique identifier of the sensor
     * @param precision Data precision type for values added to the reading
     * @param interval_ms If nonzero, values use uniform interval timing instead of per-sample timestamps
     * @param out_reading Receives a reading handle owned by the device
     * @return NST_STATUS_OK on success; otherwise a status describing the failure
     */
    nst_status_t nst_device_acquire_reading(nst_device_t *device, int32_t sensor_id, nst_precision_t precision, uint16_t interval_ms, nst_reading_t **out_reading);

    /**
     * @brief Release a previously acquired reading
     * @details The reading handle is consumed by this call and must not be reused, even if an error status is returned.
     * @param device Device that owns the reading
     * @param reading Reading handle returned by nst_device_acquire_reading()
     * @return NST_STATUS_OK on success; otherwise a status describing the failure
     */
    nst_status_t nst_device_release_reading(nst_device_t *device, nst_reading_t *reading);

    /**
     * @brief Add a time-window aggregate measurement to a reading
     * @details min and max are carried as double, so INT64 and UINT64 windows are exact only up to 2^53.
     *          For INT64 and UINT64, both extrema must be finite and within [-2^63, 2^63) and [0, 2^64), respectively.
     * @param reading Reading handle returned by nst_device_acquire_reading()
     * @param window_reading Measurement window to add
     * @return NST_STATUS_OK on success; otherwise a status describing the failure
     */
    nst_status_t nst_reading_add_window(nst_reading_t *reading, nst_window_reading_t const *window_reading);

    /**
     * @brief Add a signed 16-bit measurement value
     * @param reading Reading handle returned by nst_device_acquire_reading()
     * @param value Value to add
     * @return NST_STATUS_OK on success; otherwise a status describing the failure
     */
    nst_status_t nst_reading_add_int16(nst_reading_t *reading, int16_t value);

    /**
     * @brief Add an unsigned 16-bit measurement value
     * @param reading Reading handle returned by nst_device_acquire_reading()
     * @param value Value to add
     * @return NST_STATUS_OK on success; otherwise a status describing the failure
     */
    nst_status_t nst_reading_add_uint16(nst_reading_t *reading, uint16_t value);

    /**
     * @brief Add a signed 32-bit measurement value
     * @param reading Reading handle returned by nst_device_acquire_reading()
     * @param value Value to add
     * @return NST_STATUS_OK on success; otherwise a status describing the failure
     */
    nst_status_t nst_reading_add_int32(nst_reading_t *reading, int32_t value);

    /**
     * @brief Add an unsigned 32-bit measurement value
     * @param reading Reading handle returned by nst_device_acquire_reading()
     * @param value Value to add
     * @return NST_STATUS_OK on success; otherwise a status describing the failure
     */
    nst_status_t nst_reading_add_uint32(nst_reading_t *reading, uint32_t value);

    /**
     * @brief Add a signed 64-bit measurement value
     * @param reading Reading handle returned by nst_device_acquire_reading()
     * @param value Value to add
     * @return NST_STATUS_OK on success; otherwise a status describing the failure
     */
    nst_status_t nst_reading_add_int64(nst_reading_t *reading, int64_t value);

    /**
     * @brief Add an unsigned 64-bit measurement value
     * @param reading Reading handle returned by nst_device_acquire_reading()
     * @param value Value to add
     * @return NST_STATUS_OK on success; otherwise a status describing the failure
     */
    nst_status_t nst_reading_add_uint64(nst_reading_t *reading, uint64_t value);

    /**
     * @brief Add a 32-bit floating-point measurement value
     * @param reading Reading handle returned by nst_device_acquire_reading()
     * @param value Value to add
     * @return NST_STATUS_OK on success; otherwise a status describing the failure
     */
    nst_status_t nst_reading_add_float32(nst_reading_t *reading, float value);

    /**
     * @brief Add a 64-bit floating-point measurement value
     * @param reading Reading handle returned by nst_device_acquire_reading()
     * @param value Value to add
     * @return NST_STATUS_OK on success; otherwise a status describing the failure
     */
    nst_status_t nst_reading_add_float64(nst_reading_t *reading, double value);

    /**
     * @brief Add an unsigned byte measurement value
     * @param reading Reading handle returned by nst_device_acquire_reading()
     * @param value Value to add
     * @return NST_STATUS_OK on success; otherwise a status describing the failure
     */
    nst_status_t nst_reading_add_byte(nst_reading_t *reading, uint8_t value);

    /**
     * @brief Add a boolean measurement value
     * @param reading Reading handle returned by nst_device_acquire_reading()
     * @param value Value to add
     * @return NST_STATUS_OK on success; otherwise a status describing the failure
     */
    nst_status_t nst_reading_add_bool(nst_reading_t *reading, bool value);

    /**
     * @brief Acquire a point-in-time snapshot
     * @details The snapshot's timestamp is captured at acquisition. Populate it with nst_snapshot_add_*()
     *          and it will be emitted in the next nst_dispatch(). After dispatch its values are cleared
     *          but the object remains valid for reuse.
     * @param device Device returned by nst_add_device()
     * @param out_snapshot Receives a snapshot handle owned by the device
     * @return NST_STATUS_OK on success; otherwise a status describing the failure
     */
    nst_status_t nst_device_acquire_snapshot(nst_device_t *device, nst_snapshot_t **out_snapshot);

    /**
     * @brief Release a previously acquired snapshot
     * @details The snapshot handle is consumed by this call and must not be reused, even if an error status is returned.
     * @param device Device that owns the snapshot
     * @param snapshot Snapshot handle returned by nst_device_acquire_snapshot()
     * @return NST_STATUS_OK on success; otherwise a status describing the failure
     */
    nst_status_t nst_device_release_snapshot(nst_device_t *device, nst_snapshot_t *snapshot);

    /**
     * @brief Register the power knobs of one type on a device that the actuation channel may change
     * @details Replaces the previous registration of this type on this device; a zero count removes
     *          it. Locator bytes are copied before the call returns. Changes are announced again while
     *          connected. Replacement or removal does not wait for callbacks already in flight.
     *          Keep their user_data valid until those callbacks finish. To reclaim it safely, disable
     *          the actuation endpoint (set it to an empty URL) or destroy the Nst instance; both wait
     *          for the actuation worker to finish before returning. Disabling also clears all knob
     *          registrations; register knobs again to use them after re-enabling.
     * @param device Device returned by nst_add_device()
     * @param type Knob type
     * @param locators Array of count unique device locators, each with a non-NULL uuid; may be NULL
     *                 when count is zero
     * @param count Number of locators
     * @param callback Called for each requested knob; required when count is nonzero
     * @param user_data Passed unchanged to callback
     * @return NST_STATUS_OK on success; otherwise a status describing the failure
     */
    nst_status_t nst_device_set_power_knobs(nst_device_t *device, nst_knob_type_t type, nst_device_locator_t const *locators, size_t count, nst_power_knob_callback_t callback, void *user_data);

    /**
     * @brief Register the power knobs of one type on a device that the actuation channel may change
     *        and query
     * @details Behaves like nst_device_set_power_knobs() and also answers query requests. A knob
     *          without a callback reports NST_ACTUATION_UNSUPPORTED for that kind of request, so
     *          passing only query_callback registers read-only knobs. The same lifetime rules apply
     *          to user_data for both callbacks.
     * @param device Device returned by nst_add_device()
     * @param type Knob type
     * @param locators Array of count unique device locators, each with a non-NULL uuid; may be NULL
     *                 when count is zero
     * @param count Number of locators
     * @param callback Called for each knob to set; may be NULL
     * @param query_callback Called for each knob to read; may be NULL
     * @param user_data Passed unchanged to both callbacks
     * @return NST_STATUS_OK on success; NST_STATUS_INVALID_ARGUMENT when count is nonzero and both
     *         callbacks are NULL; otherwise a status describing the failure
     */
    nst_status_t nst_device_set_power_knobs_with_query(nst_device_t *device, nst_knob_type_t type, nst_device_locator_t const *locators, size_t count, nst_power_knob_callback_t callback,
        nst_power_knob_query_callback_t query_callback, void *user_data);

    /**
     * @brief Capture or overwrite a signed 16-bit value for a sensor in this snapshot
     * @param snapshot Snapshot handle returned by nst_device_acquire_snapshot()
     * @param sensor_id Identifier of the sensor
     * @param value Value to capture
     * @return NST_STATUS_OK on success; otherwise a status describing the failure
     */
    nst_status_t nst_snapshot_add_int16(nst_snapshot_t *snapshot, int32_t sensor_id, int16_t value);

    /**
     * @brief Capture or overwrite an unsigned 16-bit value for a sensor in this snapshot
     * @param snapshot Snapshot handle returned by nst_device_acquire_snapshot()
     * @param sensor_id Identifier of the sensor
     * @param value Value to capture
     * @return NST_STATUS_OK on success; otherwise a status describing the failure
     */
    nst_status_t nst_snapshot_add_uint16(nst_snapshot_t *snapshot, int32_t sensor_id, uint16_t value);

    /**
     * @brief Capture or overwrite a signed 32-bit value for a sensor in this snapshot
     * @param snapshot Snapshot handle returned by nst_device_acquire_snapshot()
     * @param sensor_id Identifier of the sensor
     * @param value Value to capture
     * @return NST_STATUS_OK on success; otherwise a status describing the failure
     */
    nst_status_t nst_snapshot_add_int32(nst_snapshot_t *snapshot, int32_t sensor_id, int32_t value);

    /**
     * @brief Capture or overwrite an unsigned 32-bit value for a sensor in this snapshot
     * @param snapshot Snapshot handle returned by nst_device_acquire_snapshot()
     * @param sensor_id Identifier of the sensor
     * @param value Value to capture
     * @return NST_STATUS_OK on success; otherwise a status describing the failure
     */
    nst_status_t nst_snapshot_add_uint32(nst_snapshot_t *snapshot, int32_t sensor_id, uint32_t value);

    /**
     * @brief Capture or overwrite a signed 64-bit value for a sensor in this snapshot
     * @param snapshot Snapshot handle returned by nst_device_acquire_snapshot()
     * @param sensor_id Identifier of the sensor
     * @param value Value to capture
     * @return NST_STATUS_OK on success; otherwise a status describing the failure
     */
    nst_status_t nst_snapshot_add_int64(nst_snapshot_t *snapshot, int32_t sensor_id, int64_t value);

    /**
     * @brief Capture or overwrite an unsigned 64-bit value for a sensor in this snapshot
     * @param snapshot Snapshot handle returned by nst_device_acquire_snapshot()
     * @param sensor_id Identifier of the sensor
     * @param value Value to capture
     * @return NST_STATUS_OK on success; otherwise a status describing the failure
     */
    nst_status_t nst_snapshot_add_uint64(nst_snapshot_t *snapshot, int32_t sensor_id, uint64_t value);

    /**
     * @brief Capture or overwrite a 32-bit floating-point value for a sensor in this snapshot
     * @param snapshot Snapshot handle returned by nst_device_acquire_snapshot()
     * @param sensor_id Identifier of the sensor
     * @param value Value to capture
     * @return NST_STATUS_OK on success; otherwise a status describing the failure
     */
    nst_status_t nst_snapshot_add_float32(nst_snapshot_t *snapshot, int32_t sensor_id, float value);

    /**
     * @brief Capture or overwrite a 64-bit floating-point value for a sensor in this snapshot
     * @param snapshot Snapshot handle returned by nst_device_acquire_snapshot()
     * @param sensor_id Identifier of the sensor
     * @param value Value to capture
     * @return NST_STATUS_OK on success; otherwise a status describing the failure
     */
    nst_status_t nst_snapshot_add_float64(nst_snapshot_t *snapshot, int32_t sensor_id, double value);

    /**
     * @brief Capture or overwrite an unsigned byte value for a sensor in this snapshot
     * @param snapshot Snapshot handle returned by nst_device_acquire_snapshot()
     * @param sensor_id Identifier of the sensor
     * @param value Value to capture
     * @return NST_STATUS_OK on success; otherwise a status describing the failure
     */
    nst_status_t nst_snapshot_add_byte(nst_snapshot_t *snapshot, int32_t sensor_id, uint8_t value);

    /**
     * @brief Capture or overwrite a boolean value for a sensor in this snapshot
     * @param snapshot Snapshot handle returned by nst_device_acquire_snapshot()
     * @param sensor_id Identifier of the sensor
     * @param value Value to capture
     * @return NST_STATUS_OK on success; otherwise a status describing the failure
     */
    nst_status_t nst_snapshot_add_bool(nst_snapshot_t *snapshot, int32_t sensor_id, bool value);

    /**
     * @brief Add a raw payload to the next telemetry packet
     * @param nst Nst instance returned by nst_create()
     * @param iana_id IANA ID of the payload
     * @param payload_type_id Payload type ID of the payload
     * @param data Pointer to payload bytes; copied before this call returns and remains owned by the caller
     * @param size Size of payload data in bytes; must be greater than zero
     * @return NST_STATUS_OK on success; otherwise a status describing the failure
     */
    nst_status_t nst_add_raw_payload(nst_t *nst, uint32_t iana_id, uint32_t payload_type_id, uint8_t const *data, uint16_t size);

    /**
     * @brief Create and send all buffered device telemetry and raw payloads
     * @details A failed nonempty dispatch applies the configured failure policy. Empty dispatches
     *          leave the policy unapplied and report out_sent as false.
     * @param nst Nst instance returned by nst_create()
     * @param out_sent Receives true if data was sent, or false if no data was sent
     * @return NST_STATUS_OK on success; otherwise a status describing the failure
     */
    nst_status_t nst_dispatch(nst_t *nst, bool *out_sent);

    /**
     * @brief Add or replace a sensor in the sensor manifest
     * @param device Device returned by nst_add_device()
     * @param sensor Sensor info; sensor_id must match the ID used in nst_device_acquire_reading()
     * @return NST_STATUS_OK on success; otherwise a status describing the failure
     */
    nst_status_t nst_device_add_sensor(nst_device_t *device, nst_sensor_info_t const *sensor);

    /**
     * @brief Remove a sensor from the sensor manifest by ID
     * @param device Device returned by nst_add_device()
     * @param sensor_id Sensor ID to remove; must match the ID used when added
     * @return NST_STATUS_OK on success; otherwise a status describing the failure
     */
    nst_status_t nst_device_remove_sensor(nst_device_t *device, int32_t sensor_id);

    /**
     * @brief Send the manifest entries of the given sensors of a device now (best-effort)
     * @details Use it to announce sensors added after the initial nst_dispatch_manifest() without
     *          resending the whole manifest. Does nothing when count is 0, inactive, or without a
     *          transport. Does not reset the manifest interval timer.
     * @param device Device returned by nst_add_device()
     * @param sensor_ids Sensor IDs already added with nst_device_add_sensor(); may be NULL only when count is 0
     * @param count Number of elements in sensor_ids
     * @return NST_STATUS_OK on success; otherwise a status describing the failure. Nothing is sent
     *         when a sensor ID was not added to the device.
     */
    nst_status_t nst_device_dispatch_sensor_manifest(nst_device_t *device, int32_t const *sensor_ids, size_t count);

    /**
     * @brief Find an active sensor of this device in the parent's schema database
     * @details Resolve sensors once at setup and stream by sensor_id as usual.
     * @param device Device returned by nst_add_device()
     * @param instance Null-terminated child instance path (e.g. "GPU_1"), or "" for the device's own sensors
     * @param name Null-terminated sensor name
     * @param out_found Receives whether an active sensor was found; false when no database is set
     * @param out_sensor Receives the sensor when found
     * @return NST_STATUS_OK on success, whether or not the sensor was found; otherwise a status describing the failure
     */
    nst_status_t nst_device_find_sensor(nst_device_t const *device, char const *instance, char const *name, bool *out_found, nst_schema_sensor_t *out_sensor);

    /**
     * @brief Send the current sensor manifest now via UDP in batches
     * @details If auto-send is enabled, this resets the periodic timer so the next automatic send occurs
     *          after MANIFEST_INTERVAL_MS.
     * @param nst Nst instance returned by nst_create()
     * @return NST_STATUS_OK on success; otherwise a status describing the failure
     */
    nst_status_t nst_dispatch_manifest(nst_t *nst);

    /**
     * @brief Load and validate a compiled schema database file
     * @details The file is the authored schema database JSON compiled with `flatc -b schema_db.fbs`.
     *          See nst::SchemaDatabase for how devices and sensor IDs resolve.
     * @param path Null-terminated path of the compiled file
     * @param out_database Receives the database handle on success; release it with nst_schema_database_destroy()
     * @return NST_STATUS_OK on success; NST_STATUS_RUNTIME_ERROR if the file cannot be read or is invalid
     */
    nst_status_t nst_schema_database_load(char const *path, nst_schema_database_t **out_database);

    /**
     * @brief Release a schema database handle
     * @details Nst instances that use the database keep it alive until they release it.
     * @param database Handle returned by nst_schema_database_load(); NULL is allowed
     */
    void nst_schema_database_destroy(nst_schema_database_t *database);

    /**
     * @brief Find an active sensor of a device in a schema database
     * @param database Handle returned by nst_schema_database_load()
     * @param iana_id IANA enterprise number of the device
     * @param schema_id Compact schema ID of the device
     * @param instance Null-terminated child instance path (e.g. "GPU_1"), or "" for the device's own sensors
     * @param name Null-terminated sensor name
     * @param out_found Receives whether an active sensor was found
     * @param out_sensor Receives the sensor when found
     * @return NST_STATUS_OK on success, whether or not the sensor was found; otherwise a status describing the failure
     */
    nst_status_t nst_schema_database_find_sensor(nst_schema_database_t const *database, uint32_t iana_id, uint32_t schema_id, char const *instance, char const *name, bool *out_found,
        nst_schema_sensor_t *out_sensor);

    /**
     * @brief Build the Redfish sensor manifest body for the given devices
     * @details Buffer semantics match nst_config_get_endpoint_url(). See
     *          nst::SchemaDatabase::GetSensorManifestJson() for the content.
     * @param database Handle returned by nst_schema_database_load()
     * @param devices Devices to describe; may be NULL when device_count is 0
     * @param device_count Number of devices
     * @param buffer Receives the null-terminated JSON text
     * @param buffer_size Size of buffer in bytes
     * @param out_required_size Receives the size needed including the terminator
     * @return NST_STATUS_OK when buffer receives the JSON, or NST_STATUS_BUFFER_TOO_SMALL when buffer is NULL or too small
     */
    nst_status_t nst_schema_database_get_sensor_manifest_json(nst_schema_database_t const *database, nst_device_identity_t const *devices, size_t device_count, char *buffer, size_t buffer_size,
        size_t *out_required_size);

    /**
     * @brief Set the schema database used by nst_device_find_sensor() and nst_get_sensor_manifest_json()
     * @details The Nst instance shares ownership, so the handle may be destroyed afterwards.
     * @param nst Nst instance returned by nst_create()
     * @param database Handle returned by nst_schema_database_load(), or NULL to clear the database
     * @return NST_STATUS_OK on success; otherwise a status describing the failure
     */
    nst_status_t nst_set_schema_database(nst_t *nst, nst_schema_database_t const *database);

    /**
     * @brief Build the Redfish sensor manifest body for the devices added to this Nst instance
     * @details Buffer semantics match nst_config_get_endpoint_url(). The JSON is empty when no
     *          schema database is set.
     * @param nst Nst instance returned by nst_create()
     * @param buffer Receives the null-terminated JSON text
     * @param buffer_size Size of buffer in bytes
     * @param out_required_size Receives the size needed including the terminator
     * @return NST_STATUS_OK when buffer receives the JSON, or NST_STATUS_BUFFER_TOO_SMALL when buffer is NULL or too small
     */
    nst_status_t nst_get_sensor_manifest_json(nst_t const *nst, char *buffer, size_t buffer_size, size_t *out_required_size);

#ifdef NST_ENABLE_STATISTICS
    /** Read a total before start, during operation, or after stop. Invalid keys or
     * NULL arguments return INVALID_ARGUMENT. A valid unused counter reads zero. */
    nst_status_t nst_get_statistics_counter(nst_t const *nst, StatisticsCounter counter, uint64_t *out_value);
    /** Atomically reset one total; invalid keys/handles return INVALID_ARGUMENT. */
    nst_status_t nst_reset_statistics_counter(nst_t *nst, StatisticsCounter counter);
    /** Reset all totals independently; concurrent events may fall on either side
     * of each counter's reset. Does not change buffered data or connections. */
    nst_status_t nst_reset_statistics(nst_t *nst);
#endif

#ifdef __cplusplus
}
#endif
