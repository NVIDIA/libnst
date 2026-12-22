// SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include <chrono>
#include <condition_variable>
#include <exception>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>
#include "actuation.h"
#include "device.h"
#include "network_transport.h"
#include "nst_api.h"
#include "raw_payload.h"
#include "schema_database/schema_database.h"
#include "sensor_manifest.h"
#ifdef NST_ENABLE_STATISTICS
#include "statistics.h"
#endif

class NstUnitTest;
class QuicTestProbe;

namespace nst
{

class NstP final : public Nst
{
public:
    using TransportFactory = std::function<std::unique_ptr<NetworkTransport>(const std::string &)>;

    NstP();
    explicit NstP(TransportFactory transport_factory);
    ~NstP() override;

    void SetConfig(ConfigKey key, ConfigValue value) override;
    ConfigValue GetConfig(ConfigKey key) const override;
    Device *AddDevice(uint32_t iana_id, uint32_t schema_id, uint64_t device_id) override;
    void RemoveDevice(Device *device) override;
    void AddRawPayload(uint32_t iana_id, uint32_t payload_type_id, const uint8_t *data, uint16_t size) override;
    bool Dispatch() override;
    void DispatchManifest() override;
    void SetSchemaDatabase(std::shared_ptr<const SchemaDatabase> database) override;
    std::string GetSensorManifestJson() const override;
#ifdef NST_ENABLE_STATISTICS
    uint64_t GetStatisticsCounter(StatisticsCounter counter) const override;
    void ResetStatisticsCounter(StatisticsCounter counter) override;
    void ResetStatistics() override;
#endif

private:
    friend class ::NstUnitTest;
    friend class ::QuicTestProbe;
    friend class DeviceP;
    friend class ReadingP;
    friend class SnapshotP;

    static std::unique_ptr<NetworkTransport> DefaultTransportFactory(const std::string &uri);
    void InstallTransport(const std::string &url, bool reset_deadlines);

    using Clock = std::chrono::steady_clock;
    using Deadline = std::optional<Clock::time_point>;
    enum class WorkerTask
    {
        MANIFEST,
        TELEMETRY
    };

    void WorkerThreadFunc() noexcept;
    void DispatchForWorkerLocked(WorkerTask task) noexcept;
    bool DispatchPacketLocked(std::exception_ptr &unexpected_exception) noexcept;
    bool DispatchLocked();
    void DispatchManifestLocked();
    void ApplyDispatchFailurePolicyLocked();
    bool TelemetryEligibleLocked() const;
    bool ManifestEligibleLocked() const;
    void RefreshTelemetryDeadlineLocked(bool reset);
    void RefreshManifestDeadlineLocked(bool reset);
    void WakeWorkerLocked();
    void TelemetryModifiedLocked();
    void ManifestModifiedLocked();
    void PrepareForOverflowCandidateLocked();

#ifdef NST_ENABLE_STATISTICS
    Statistics _statistics;
#endif
    bool _active = false;
    std::optional<SystemUUID> _system_uuid;
    std::string _endpointURL;
    TransportFactory _transport_factory;
    std::unique_ptr<NetworkTransport> _transport;

    std::vector<std::unique_ptr<DeviceP>> _devices;
    // Devices that may hold buffered telemetry, in _devices order. Every path that buffers a value lists its
    // device here, so dispatch-path work is proportional to what is buffered, not to what is registered.
    std::vector<DeviceP *> _pending_devices;
    uint64_t _next_device_sequence = 0;
    // Reused for every payload built under _state_mutex; cleared before each use
    flatbuffers::FlatBufferBuilder _builder;
    std::vector<std::unique_ptr<RawPayload>> _raw_payloads;

    std::unique_ptr<SensorManifestManager> _manifest_manager{ std::make_unique<SensorManifestManager>() };
    // Own mutex: lookups must not wait on _state_mutex, which is held across sends
    mutable std::mutex _schemaMutex;
    std::shared_ptr<const SchemaDatabaseP> _schemaDatabase;
    std::thread _worker_thread;
    bool _worker_stop = false;
    std::condition_variable _worker_cv;
    // Times the worker was asked to wake for a changed deadline; read by the unit tests
    uint64_t _worker_wakeups = 0;
    // The deadline the worker sleeps towards, empty while it runs; read by the unit tests
    Deadline _worker_sleep_deadline;
    std::mutex _endpoint_config_mutex;
    mutable std::mutex _state_mutex;
    bool _manifest_auto_send = false;
    uint64_t _manifest_interval_ms = 5000;
    Deadline _manifest_deadline;
    bool _telemetry_auto_send = false;
    uint64_t _telemetry_interval_ms = 1000;
    Deadline _telemetry_deadline;
    DispatchFailurePolicy _dispatch_failure_policy = DispatchFailurePolicy::DISCARD_BUFFERED;

    /**
     * @brief Convert ConfigKey enum to string representation
     * @param key The ConfigKey to convert
     * @return String representation of the key
     */
    static std::string_view ConfigKeyToString(ConfigKey key);

    bool PacketFitsTransportLocked(DeviceP *touched = nullptr);
    void MarkPendingLocked(DeviceP *device);
    bool IsEmptyLocked() const;
    void ClearLocked();
    flatbuffers::Offset<protocol::Timeseries> BuildTimeseriesFB(const DeviceP &device, flatbuffers::FlatBufferBuilder &builder) const;
    flatbuffers::Offset<protocol::AggregateSystemReadings> BuildAggregateTimeseriesFB(flatbuffers::FlatBufferBuilder &builder) const;
    void RefreshPayloadLocked(DeviceP &device);
    void BufferPacketLocked();

    // Last, so its I/O thread stops while the telemetry state its callbacks may use still exists
    Actuation _actuation;
};

}
