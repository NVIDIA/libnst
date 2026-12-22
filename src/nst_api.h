// SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <variant>
#include <vector>
#include "nst_common.h"
#ifdef NST_ENABLE_STATISTICS
#include "nst_statistics.h"
#endif

/**
 * @namespace nst
 * @brief Namespace containing the NVIDIA Streaming Telemetry (NST) interface and related classes
 */
namespace nst
{

struct Nst;
struct Device;
struct SchemaDatabase;
using NstDeleter = void (*)(Nst *) noexcept;
using NstPtr = std::unique_ptr<Nst, NstDeleter>;

/**
 * @enum ConfigKey
 * @brief Configuration options for the Nst system
 */
enum class ConfigKey
{
    ACTIVE,                  /**< Whether the Nst system is active */
    ENDPOINT_URL,            /**< URL endpoint for Nst communications; QUIC TLS is carried in the quic:// query (ca, cert, key, server_name); quic:// needs a NST_ENABLE_QUIC build */
    TRANSPORT_PACKET_SIZE,   /**< Maximum transport packet size, only for transports that support it */
    MANIFEST_AUTO_SEND,      /**< Whether to periodically send sensor manifest on the shared worker */
    MANIFEST_INTERVAL_MS,    /**< Interval in milliseconds between automatic manifest sends (default 5000) */
    TELEMETRY_AUTO_SEND,     /**< Whether to dispatch buffered telemetry automatically */
    TELEMETRY_INTERVAL_MS,   /**< Maximum time in milliseconds to buffer telemetry (default 1000) */
    DISPATCH_FAILURE_POLICY, /**< How failed telemetry dispatches affect buffered data */

    SYSTEM_UUID,             /**< Optional system UUID; enables type 3 generation when present */

    ACTUATION_ENDPOINT_URL,  /**< tcp:// URL of the actuation control channel; setting empty disables it and clears all knob registrations */

    COUNT                    /**< Number of configuration keys */
};

/**
 * @enum DispatchFailurePolicy
 * @brief Controls buffered telemetry after a failed dispatch
 */
enum class DispatchFailurePolicy
{
    DISCARD_BUFFERED, /**< Discard the failed batch so new telemetry can be accepted */
    RETAIN_BUFFERED   /**< Retain the failed batch and reject additions that cannot fit */
};

/**
 * @enum PLDMSensorUnits
 * @brief PLDM sensor unit types (Platform Monitoring and Control Specification DSP0248)
 * @details Values mirror the FlatBuffer schema `PLDMSensorUnits` enum exactly.
 */
enum class PLDMSensorUnits : uint16_t
{
    None = 0,
    Unspecified = 1,
    DegreesC = 2,
    DegreesF = 3,
    Kelvins = 4,
    Volts = 5,
    Amps = 6,
    Watts = 7,
    Joules = 8,
    Coulombs = 9,
    VA = 10,
    Nits = 11,
    Lumens = 12,
    Lux = 13,
    Candelas = 14,
    KPa = 15,
    PSI = 16,
    Newtons = 17,
    CFM = 18,
    RPM = 19,
    Hertz = 20,
    Seconds = 21,
    Minutes = 22,
    Hours = 23,
    Days = 24,
    Weeks = 25,
    Mils = 26,
    Inches = 27,
    Feet = 28,
    CubicInches = 29,
    CubicFeet = 30,
    Meters = 31,
    CubicCentimeters = 32,
    CubicMeters = 33,
    Liters = 34,
    FluidOunces = 35,
    Radians = 36,
    Steradians = 37,
    Revolutions = 38,
    Cycles = 39,
    Gravities = 40,
    Ounces = 41,
    Pounds = 42,
    FootPounds = 43,
    OunceInches = 44,
    Gauss = 45,
    Gilberts = 46,
    Henries = 47,
    Farads = 48,
    Ohms = 49,
    Siemens = 50,
    Moles = 51,
    Becquerels = 52,
    PPM = 53,
    Decibels = 54,
    DbA = 55,
    DbC = 56,
    Grays = 57,
    Sieverts = 58,
    ColorTemperatureDegreesK = 59,
    Bits = 60,
    Bytes = 61,
    Words = 62,
    DoubleWords = 63,
    QuadWords = 64,
    Percentage = 65,
    Pascals = 66,
    Counts = 67,
    Grams = 68,
    NewtonMeters = 69,
    Hits = 70,
    Misses = 71,
    Retries = 72,
    OverrunsOverflows = 73,
    Underruns = 74,
    Collisions = 75,
    Packets = 76,
    Messages = 77,
    Characters = 78,
    Errors = 79,
    CorrectedErrors = 80,
    UncorrectableErrors = 81,
    SquareMils = 82,
    SquareInches = 83,
    SquareFeet = 84,
    SquareCentimeters = 85,
    SquareMeters = 86,
    OEMUnit = 255
};

/**
 * @enum GPUMgmtUnits
 * @brief GPU management sensor units
 * @details Values mirror the FlatBuffer schema `GPUMgmtUnits` enum exactly. Use these for
 * units that have no PLDM equivalent.
 */
enum class GPUMgmtUnits : uint16_t
{
    None = 0,
    AbsoluteHumidity = 1,      /**< Grams per cubic meter */
    LinearVelocity = 2,        /**< Meters per second */
    RotationalAcceleration = 3 /**< Radians per second squared */
};

/**
 * @typedef SensorUnit
 * @brief Discriminated sensor unit, matching the FlatBuffer `Unit` union (PLDMUnit | GPUMgmtUnit)
 */
using SensorUnit = std::variant<PLDMSensorUnits, GPUMgmtUnits>;

/**
 * @struct DeviceDetail
 * @brief Device information containing the sensor
 */
struct DeviceDetail
{
    std::string type;       /**< Type of device (RPP, RACK, Node, etc.) */
    std::string id;         /**< Identifier of the device */
    std::string manufacturer;
    std::string model_name; /**< Required non-empty */
    std::string model_version;
    std::string serial_number;
    std::string hw_revision;
};

/**
 * @struct RedfishSensorMetadata
 * @brief Redfish-specific sensor metadata
 */
struct RedfishSensorMetadata
{
    /**< Redfish URI path (e.g. https://<host>:<port>/redfish/v1/Chassis/1/Sensors/CPU0_Temp) */
    std::string path;
};

/**
 * @struct SensorInfo
 * @brief Describes a single sensor for the sensor manifest
 */
struct SensorInfo
{
    int32_t sensor_id = 0;                                 /**< Signed 32-bit sensor identifier; every value is valid and must match AcquireReading */
    SensorUnit unit = PLDMSensorUnits::None;               /**< Sensor unit: a PLDMSensorUnits or GPUMgmtUnits value */
    std::optional<DeviceDetail> device_detail;             /**< Optional; when absent, no DeviceDetail is sent on the wire */
    std::optional<RedfishSensorMetadata> redfish_metadata; /**< Optional; when absent, no Redfish metadata is sent */
};

/** @brief Owned 16-byte system identity; every byte pattern is valid. */
using SystemUUID = std::array<uint8_t, 16>;

/**
 * @enum KnobType
 * @brief Kinds of actuatable knobs
 * @details Values mirror the actuation FlatBuffer schema `KnobType` enum exactly.
 */
enum class KnobType : uint16_t
{
    CPU_POWER = 1, /**< CPU power limit in watts */
    GPU_POWER = 2  /**< GPU power limit in watts */
};

/**
 * @struct DeviceLocator
 * @brief Selects the device behind a knob, one of several of the same kind on a Device
 */
struct DeviceLocator
{
    std::array<uint8_t, 16> uuid; /**< Opaque 16-byte identifier; every byte pattern is valid */
    uint32_t index;               /**< Index within uuid */

    friend bool operator==(const DeviceLocator &lhs, const DeviceLocator &rhs)
    {
        return lhs.uuid == rhs.uuid && lhs.index == rhs.index;
    }
    friend bool operator<(const DeviceLocator &lhs, const DeviceLocator &rhs)
    {
        return lhs.uuid < rhs.uuid || (lhs.uuid == rhs.uuid && lhs.index < rhs.index);
    }
};

/**
 * @enum ActuationStatus
 * @brief Outcome of applying a knob, reported to the actuation controller
 * @details Values mirror the actuation FlatBuffer schema `StatusCode` enum exactly. libnst
 *          reports UNSUPPORTED and INVALID_KNOB for knobs that are not registered; callbacks may
 *          return any value.
 */
enum class ActuationStatus : uint8_t
{
    OK = 0,                    /**< Knob applied */
    FAILED = 1,                /**< The application failed to apply the knob */
    INVALID_VALUE = 2,         /**< The application rejected the value */
    AUTH_ERROR = 3,            /**< Authentication or authorization failed */
    NETWORK_ERROR = 4,         /**< Network failure or path closure; completion may be unresolved */
    KNOB_MANIFEST_CHANGED = 5, /**< The knob manifest changed */
    UNSUPPORTED = 6,           /**< Knob type not registered for the device */
    INVALID_KNOB = 7,          /**< Device or locator not registered */
    INTERNAL_ERROR = 100       /**< Internal error */
};

/**
 * @typedef PowerKnobCallback
 * @brief Applies a power limit to one knob
 * @details Runs on the actuation I/O thread. Keep it short and do not throw. Do not call actuation
 *          configuration (Device::SetPowerKnobs, RemoveDevice, or ACTUATION_ENDPOINT_URL) from it,
 *          and do not destroy the Nst instance from it.
 *          Replacing or removing knobs does not wait for in-flight callbacks; captured resources
 *          must remain alive until they finish. Disabling the actuation endpoint clears all knob
 *          registrations and joins its worker before returning. Clearing or replacing the endpoint
 *          attempts a terminal response before disconnecting, without waiting for a running callback.
 *          Results recorded before closure are preserved; unresolved knobs report NETWORK_ERROR.
 *          A callback selected for execution before closure may begin or finish after disconnection;
 *          later knobs are skipped. It may already have applied its knob; retrying may be unsafe.
 *          Responses are best effort and subject to the TCP send timeout. The endpoint setter still
 *          waits for callback cleanup before returning; a replacement channel starts after cleanup.
 * @param device Registered locator of the knob's device
 * @param watts Requested power limit in watts
 */
using PowerKnobCallback = std::function<ActuationStatus(const DeviceLocator &device, float watts)>;

/**
 * @typedef PowerKnobQueryCallback
 * @brief Reads the current power limit of one knob
 * @details Runs on the actuation I/O thread under the same rules as PowerKnobCallback: keep it short,
 *          do not throw, and do not call actuation configuration or destroy the Nst instance from it.
 *          A value is reported only when the callback returns OK.
 * @param device Registered locator of the knob's device
 * @param watts Receives the current power limit in watts
 */
using PowerKnobQueryCallback = std::function<ActuationStatus(const DeviceLocator &device, float &watts)>;

/**
 * @typedef ConfigValue
 * @brief Configuration scalars, strings, dispatch policy, or an optional system UUID.
 * @details SYSTEM_UUID takes std::optional<SystemUUID>: an engaged value enables type 3,
 * including an all-zero UUID; an empty optional disables it (the default).
 * Values are copied. Text conversion belongs to callers. Runtime changes apply
 * to the next dispatch, including buffered telemetry, without resetting deadlines.
 */
using ConfigValue = std::variant<bool, int64_t, uint64_t, double, std::string, DispatchFailurePolicy, std::optional<SystemUUID>>;

using WindowReading = nst_window_reading_t;

/**
 * @struct Reading
 * @brief Interface for handling sensor readings
 */
struct Reading
{
    using Precision = std::variant<int16_t, uint16_t, int32_t, uint32_t, float, double, uint8_t, bool, int64_t, uint64_t>;

    /**
     * @brief Virtual destructor
     */
    virtual ~Reading() = default;

    /**
     * @brief Add a time-window aggregate measurement
     * @details min and max are carried as double, so INT64 and UINT64 windows are exact only up to 2^53.
     *          For INT64 and UINT64, both extrema must be finite and within [-2^63, 2^63) and [0, 2^64), respectively.
     * @param window_reading Measurement window to add
     */
    virtual void AddWindowReading(const WindowReading &window_reading) = 0;

    /**
     * @brief Add a measurement value
     * @param value The value to add
     */
    virtual void AddValue(Precision value) = 0;
};

/**
 * @struct Snapshot
 * @brief Interface for a point-in-time, timestamp-major capture of one value per sensor
 * @details Where a Reading is sensor-major (one sensor, many timestamped values), a Snapshot is
 *          timestamp-major: a single instant carrying one value for each of several sensors. The
 *          timestamp is captured when the snapshot is acquired. Populate it with AddValue() and it is
 *          emitted in the next Dispatch() alongside any readings. After dispatch its values are cleared
 *          while the object stays alive for reuse (release it with Device::ReleaseSnapshot).
 */
struct Snapshot
{
    /**
     * @brief Virtual destructor
     */
    virtual ~Snapshot() = default;

    /**
     * @brief Capture or overwrite the value for a sensor in this snapshot
     * @param sensor_id Identifier of the sensor (must match the manifest and reading IDs)
     * @param value The scalar value; its variant type selects the on-wire snapshot value type
     */
    virtual void AddValue(int32_t sensor_id, Reading::Precision value) = 0;
};


/**
 * @struct Nst
 * @brief Main interface for the Nst system
 * @details Each instance owns one worker thread shared by manifest and telemetry auto-send. For valid
 *          live handles, configuration, telemetry additions, manifest updates, and manual/automatic
 *          dispatch are synchronized. Handle acquisition/release, device removal, and destruction
 *          must be externally serialized against use of affected handles.
 */
struct Nst
{
    enum class Precision
    {
        INT16,
        UINT16,
        INT32,
        UINT32,
        FLOAT32,
        FLOAT64,
        BYTE,
        BOOL,
        INT64,
        UINT64,

        COUNT
    };
    /**
     * @brief Create a new managed Nst instance
     * @details The returned NstPtr owns the instance and releases it automatically when the pointer
     *          goes out of scope. Callers must not delete the raw pointer returned by get().
     * @return Managed pointer to the created Nst object
     */
    static NstPtr Create();

    /**
     * @brief Get the Nst statically embedded version string
     * @return Version string
     */
    static std::string_view Version();

    /**
     * @brief Virtual destructor
     */
    virtual ~Nst() = default;

    /**
     * @brief Set a configuration option for the Nst system
     * @param key The configuration key to set
     * @param value The value to assign to the configuration option
     */
    virtual void SetConfig(ConfigKey key, ConfigValue value) = 0;

    /**
     * @brief Get the current value of a configuration option
     * @param key The configuration key to query
     * @return The current value of the specified configuration option
     */
    virtual ConfigValue GetConfig(ConfigKey key) const = 0;

    /**
     * @brief Add a raw payload to the next telemetry packet
     * @param iana_id IANA ID of the payload
     * @param payload_type_id Payload type ID of the payload
     * @param data Pointer to the payload data; copied before this call returns and remains owned by the caller
     * @param size Size of the payload data
     */
    virtual void AddRawPayload(uint32_t iana_id, uint32_t payload_type_id, const uint8_t *data, uint16_t size) = 0;

    /**
     * @brief Build and send all buffered device telemetry and raw payloads
     * @details A failed nonempty dispatch applies DISPATCH_FAILURE_POLICY. DISCARD_BUFFERED clears
     *          the batch; RETAIN_BUFFERED preserves it. Empty dispatches do not apply the policy.
     * @return true if data was sent, false if no data was sent
     * @throws std::runtime_error if the buffered data cannot be represented by the wire format or fit in one transport packet
     */
    virtual bool Dispatch() = 0;

    /**
     * @brief Add or retrieve a device
     * @details Device creation is idempotent for the complete identity tuple.
     * @param iana_id IANA enterprise number
     * @param schema_id Compact 28-bit schema identifier
     * @param device_id Compact 62-bit device identifier
     * @return Device owned by this Nst instance
     */
    virtual Device *AddDevice(uint32_t iana_id, uint32_t schema_id, uint64_t device_id) = 0;

    /**
     * @brief Remove a device and invalidate all of its child handles
     * @param device Device returned by AddDevice
     */
    virtual void RemoveDevice(Device *device) = 0;

    /**
     * @brief Send the current sensor manifest now via UDP in batches (respecting packet size).
     *          If auto-send is enabled, resets the periodic timer so the next send is after MANIFEST_INTERVAL_MS.
     */
    virtual void DispatchManifest() = 0;

    /**
     * @brief Set the schema database used by Device::FindSensor() and GetSensorManifestJson()
     * @details The database is shared, not copied; several Nst instances and the application may
     *          use one loaded instance. Without a database, Device::FindSensor() finds nothing and
     *          everything else behaves as before.
     * @param database Database returned by SchemaDatabase::Load(), or nullptr to clear it
     */
    virtual void SetSchemaDatabase(std::shared_ptr<const SchemaDatabase> database) = 0;

    /**
     * @brief Build the Redfish sensor manifest body for the devices registered with AddDevice()
     * @details Equivalent to SchemaDatabase::GetSensorManifestJson() with every registered device.
     * @return JSON object text, or an empty string when no schema database is set
     */
    virtual std::string GetSensorManifestJson() const = 0;

#ifdef NST_ENABLE_STATISTICS
    /** Read a per-instance total; invalid keys throw std::runtime_error. */
    virtual uint64_t GetStatisticsCounter(StatisticsCounter counter) const = 0;
    /** Reset one total atomically; invalid keys throw std::runtime_error. */
    virtual void ResetStatisticsCounter(StatisticsCounter counter) = 0;
    /** Reset all totals independently, without changing buffered data or connections. */
    virtual void ResetStatistics() = 0;
#endif
};

/**
 * @struct SchemaSensor
 * @brief A sensor resolved from the schema database
 */
struct SchemaSensor
{
    int32_t sensor_id;        /**< Device-scoped sensor ID to stream: SensorIdBase + IdOffset */
    Nst::Precision precision; /**< Wire value type of the sensor's SensorSpec */
    SensorUnit unit;          /**< Unit of the sensor's SensorSpec */
};

/**
 * @struct DeviceIdentity
 * @brief Compact device identity, as passed to Nst::AddDevice()
 */
struct DeviceIdentity
{
    uint32_t iana_id;   /**< IANA enterprise number */
    uint32_t schema_id; /**< Compact 28-bit schema identifier */
    uint64_t device_id; /**< Compact 62-bit device identifier */
};

/**
 * @struct SchemaDatabase
 * @brief Immutable, thread-safe sensor schema database loaded from a compiled schema database file
 * @details The file is authored database JSON (e.g. libnst/schema_db/nvidia-5703.json) compiled with
 *          `flatc -b schema_db.fbs`. A device binds to the file's root instance with its schema ID;
 *          a schema without a root instance describes a device of its own with base 0 and no
 *          children. Sensor IDs are SensorIdBase + IdOffset. Instance paths name child instances
 *          by InstanceId, joined with '/' when nested; "" selects the root's own sensors.
 */
struct SchemaDatabase
{
    /**
     * @brief Load and validate a compiled schema database file
     * @param path Path of the compiled file
     * @return Database that may be shared by Nst instances and the application
     * @throws std::runtime_error if the file cannot be read or is not a valid schema database
     */
    static std::shared_ptr<const SchemaDatabase> Load(const std::string &path);

    /**
     * @brief Virtual destructor
     */
    virtual ~SchemaDatabase() = default;

    /**
     * @brief Find an active sensor of a device
     * @param iana_id IANA enterprise number of the device
     * @param schema_id Compact schema ID of the device
     * @param instance Child instance path, or "" for the device's own sensors
     * @param name Sensor name
     * @return The sensor, or nullopt when the schema, instance, or name is unknown or the sensor is retired
     */
    virtual std::optional<SchemaSensor> FindSensor(uint32_t iana_id, uint32_t schema_id, std::string_view instance, std::string_view name) const = 0;

    /**
     * @brief Build the Redfish sensor manifest body
     * @details Contains SensorTypes, DeviceSchema, and Devices keyed by device UUID. Devices lists the
     *          given devices whose schema is in the database, once each in the given order. The
     *          Redfish server adds the @odata properties and derives the ETag from the body.
     * @param devices Devices to describe
     * @return JSON object text
     * @throws std::runtime_error if a device identity exceeds its field width
     */
    virtual std::string GetSensorManifestJson(const std::vector<DeviceIdentity> &devices) const = 0;
};

/**
 * @struct Device
 * @brief Device-scoped sensor manifest and telemetry interface
 * @details A Device owns its Reading and Snapshot handles and scopes sensor IDs to one device
 *          identity. Buffered telemetry from every device is sent together by Nst::Dispatch(),
 *          while sensor metadata is sent by Nst::DispatchManifest(), or for selected sensors of one
 *          device by DispatchSensorManifest(). The parent Nst instance owns the Device; removing
 *          the device or destroying the parent invalidates the Device and all handles acquired
 *          from it.
 */
struct Device
{
    /**
     * @brief Virtual destructor
     */
    virtual ~Device() = default;

    /**
     * @brief Add a sensor to this device's entry in the global sensor manifest
     * @details Adding the same sensor ID again for this device replaces its existing manifest entry.
     * @param sensor Sensor metadata; sensor_id must match the ID used for readings and snapshots
     */
    virtual void AddSensor(SensorInfo sensor) = 0;

    /**
     * @brief Remove a sensor from this device's entry in the global sensor manifest
     * @details Removing manifest metadata does not alter buffered readings or snapshots.
     * @param sensor_id Device-scoped sensor ID to remove
     */
    virtual void RemoveSensor(int32_t sensor_id) = 0;

    /**
     * @brief Send the manifest entries of the given sensors of this device now (best-effort)
     * @details Use it to announce sensors added after the initial Nst::DispatchManifest() without
     *          resending the whole manifest. Entries are sent in batches respecting the packet size.
     *          Does nothing when count is 0, inactive, or without a transport. Does not reset the
     *          MANIFEST_INTERVAL_MS timer; automatic manifest sends still repeat these entries.
     * @param sensor_ids Sensor IDs already added with AddSensor(); may be null only when count is 0
     * @param count Number of elements in sensor_ids
     * @throws std::runtime_error if sensor_ids is null with a nonzero count, or a sensor ID was not
     *         added to this device; nothing is sent then
     */
    virtual void DispatchSensorManifest(const int32_t *sensor_ids, size_t count) = 0;

    /**
     * @brief Find an active sensor of this device in the parent's schema database
     * @details Resolve sensors once at setup and stream by sensor_id as usual.
     * @param instance Child instance path (e.g. "GPU_1"), or "" for the device's own sensors
     * @param name Sensor name
     * @return The sensor, or nullopt when no database is set or it has no such active sensor for this device
     */
    virtual std::optional<SchemaSensor> FindSensor(std::string_view instance, std::string_view name) const = 0;

    /**
     * @brief Acquire a reading for a sensor on this device
     * @details The Device owns the returned object. Release it through ReleaseReading() before
     *          removing the device or destroying the parent Nst instance. If interval_ms is nonzero,
     *          timestamps are computed as start_ms + i * interval_ms, where start_ms is captured by
     *          the first AddValue() call; otherwise each value receives its own timestamp.
     * @param sensor_id Device-scoped signed sensor identifier; every int32_t value is valid
     * @param precision Data precision for values added to the reading
     * @param interval_ms Uniform sampling interval in milliseconds, or 0 for per-value timestamps
     * @return Reading owned by this Device
     */
    virtual Reading *AcquireReading(int32_t sensor_id, Nst::Precision precision, uint16_t interval_ms = 0) = 0;

    /**
     * @brief Release a reading acquired from this device
     * @param reading Reading returned by this Device's AcquireReading(); invalid after this call
     */
    virtual void ReleaseReading(Reading *reading) = 0;

    /**
     * @brief Acquire a point-in-time snapshot for this device
     * @details The timestamp is captured at acquisition. Populate the snapshot with AddValue() and it
     *          will be included in the next Nst::Dispatch(). A successful dispatch clears its values,
     *          but the object remains valid for reuse with its original timestamp. Release and acquire
     *          a new snapshot to capture a fresh timestamp.
     * @return Snapshot owned by this Device
     */
    virtual Snapshot *AcquireSnapshot() = 0;

    /**
     * @brief Release a snapshot acquired from this device
     * @param snapshot Snapshot returned by this Device's AcquireSnapshot(); invalid after this call
     */
    virtual void ReleaseSnapshot(Snapshot *snapshot) = 0;

    /**
     * @brief Register the power knobs of one type on this device that the actuation channel may change
     * @details Replaces the previous registration of this type on this device; empty devices removes
     *          it. The actuation channel connects once ACTUATION_ENDPOINT_URL is non-empty, reconnects when
     *          the peer drops, and announces every device's knobs on every connection. Changing knobs
     *          or removing the device while connected announces again. With no knobs registered
     *          nothing is announced, except an empty set that withdraws the last announced knobs. If
     *          the actuation I/O thread failed, the next actuation configuration call throws that
     *          failure and the following one reconnects. Disabling ACTUATION_ENDPOINT_URL clears every
     *          device's registrations; register knobs again to use them after re-enabling.
     * @param type Knob type
     * @param devices Locators of the devices with a knob of this type; must be unique
     * @param callback Called on the actuation I/O thread for each requested knob; see PowerKnobCallback
     * @throws std::runtime_error for an unsupported type, duplicate devices, a missing callback, or an
     *         announcement that no longer fits in one frame
     */
    virtual void SetPowerKnobs(KnobType type, std::vector<DeviceLocator> devices, PowerKnobCallback callback) = 0;

    /**
     * @brief Register the power knobs of one type on this device that the actuation channel may change
     *        and query
     * @details Behaves like SetPowerKnobs(type, devices, callback) and also answers query requests. A
     *          knob without a callback reports UNSUPPORTED for that kind of request, so passing only a
     *          query callback registers read-only knobs.
     * @param type Knob type
     * @param devices Locators of the devices with a knob of this type; must be unique
     * @param callback Called on the actuation I/O thread for each knob to set; may be empty
     * @param query Called on the actuation I/O thread for each knob to read; may be empty
     * @throws std::runtime_error for an unsupported type, duplicate devices, both callbacks missing, or
     *         an announcement that no longer fits in one frame
     */
    virtual void SetPowerKnobs(KnobType type, std::vector<DeviceLocator> devices, PowerKnobCallback callback, PowerKnobQueryCallback query) = 0;
};

}
