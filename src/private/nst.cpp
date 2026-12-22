// SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include "nst.h"
#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstring>
#include <exception>
#include <iterator>
#include <limits>
#include <optional>
#include <stdexcept>
#include <utility>
#include "misc.h"
#ifndef NST_DISABLE_QUIC
#include "network_transport_quic.h"
#endif
#include "nst_defs.h"
#include "protocol.h"
#include "throw_error.h"
#include "uri.h"

namespace nst
{

NstP::NstP()
    : NstP(DefaultTransportFactory)
{
}

NstP::NstP(TransportFactory transport_factory)
    : _transport_factory(std::move(transport_factory))
{
    _worker_thread = std::thread(&NstP::WorkerThreadFunc, this);
}

NstP::~NstP()
{
    {
        std::scoped_lock lock(_state_mutex);
        _worker_stop = true;
    }
    _worker_cv.notify_one();
    if(_worker_thread.joinable())
        _worker_thread.join();
}

#ifndef NST_DISABLE_QUIC
static std::optional<QuicEndpoint> parse_quic_url(const std::string &url)
{
    const network::UriParseResult parsed = network::parse_uri(url);
    if(!parsed || parsed.uri.scheme != "quic")
        return std::nullopt;
    return parse_quic_endpoint(parsed.uri);
}


static bool same_quic_endpoint(const QuicEndpoint &a, const QuicEndpoint &b)
{
    return a.role == b.role && a.endpoint.host == b.endpoint.host && a.endpoint.port == b.endpoint.port && a.stream == b.stream;
}
#endif


std::unique_ptr<NetworkTransport> NstP::DefaultTransportFactory(const std::string &uri)
{
    return NetworkTransport::Create(uri);
}


void NstP::InstallTransport(const std::string &url, bool reset_deadlines)
{
    auto transport = _transport_factory(url);
    uint64_t packet_size = 0;
    bool preserve_packet_size = false;
#ifndef NST_DISABLE_QUIC
    const std::optional<QuicEndpoint> target = parse_quic_url(url);
    NetworkTransportQUIC *live_listener = nullptr;
#endif
    {
        std::scoped_lock lock(_state_mutex);
        bool quic_current = false;
#ifndef NST_DISABLE_QUIC
        if(auto *quic = dynamic_cast<NetworkTransportQUIC *>(_transport.get()))
        {
            quic_current = true;
            if(const uint64_t configured = quic->ConfiguredPacketSize(); configured != 0)
            {
                packet_size = configured;
                preserve_packet_size = true;
            }
            const std::optional<QuicEndpoint> current = parse_quic_url(_endpointURL);
            if(quic->Listening() && target && current && same_quic_endpoint(*current, *target))
                live_listener = quic;
        }
#endif
        if(!quic_current && _transport && _endpointURL == url)
        {
            packet_size = _transport->GetPacketSize();
            preserve_packet_size = true;
        }
    }

#ifndef NST_DISABLE_QUIC
    // A second listener on the same address and ALPN is rejected, so keep this listener and publish a new
    // configuration. Only the TLS material changes here, so telemetry deadlines are preserved.
    if(live_listener != nullptr)
    {
        live_listener->ReplaceTls(target->tls);
        std::scoped_lock lock(_state_mutex);
        _endpointURL = url;
        RefreshManifestDeadlineLocked(false);
        RefreshTelemetryDeadlineLocked(false);
        return;
    }
#endif

    if(transport)
    {
#ifdef NST_ENABLE_STATISTICS
        transport->SetStatistics(_statistics);
#endif
        if(preserve_packet_size)
            transport->SetPacketSize(packet_size);
        transport->Start();
    }

    std::scoped_lock lock(_state_mutex);
    _endpointURL = url;
    _transport = std::move(transport);
    RefreshManifestDeadlineLocked(reset_deadlines);
    RefreshTelemetryDeadlineLocked(reset_deadlines);
}


void NstP::SetConfig(ConfigKey key, ConfigValue value)
{
    // Outside _state_mutex: replacing the actuation transport joins a thread whose callbacks may add telemetry
    if(key == ConfigKey::ACTUATION_ENDPOINT_URL)
    {
        _actuation.SetEndpointURL(std::get<std::string>(std::move(value)));
        return;
    }

    if(key == ConfigKey::ENDPOINT_URL)
    {
        std::scoped_lock endpoint_lock(_endpoint_config_mutex);
        const auto &endpoint_url = std::get<std::string>(value);
        {
            std::scoped_lock lock(_state_mutex);
            if(_endpointURL == endpoint_url)
                return;
        }
        InstallTransport(endpoint_url, true);
        return;
    }

    if(key == ConfigKey::TRANSPORT_PACKET_SIZE)
    {
        std::scoped_lock lock(_endpoint_config_mutex, _state_mutex);
        if(!_transport)
            throw_error("transport not initialized - set ENDPOINT_URL first");
        _transport->SetPacketSize(std::get<uint64_t>(value));
        RefreshManifestDeadlineLocked(true);
        RefreshTelemetryDeadlineLocked(true);
        return;
    }

    std::scoped_lock lock(_state_mutex);

    switch(key)
    {
    case ConfigKey::ACTIVE:
        _active = std::get<bool>(value);
        RefreshManifestDeadlineLocked(true);
        RefreshTelemetryDeadlineLocked(true);
        break;

    case ConfigKey::ENDPOINT_URL:
        break;

    case ConfigKey::TRANSPORT_PACKET_SIZE:
        break;

    case ConfigKey::MANIFEST_AUTO_SEND:
        _manifest_auto_send = std::get<bool>(value);
        RefreshManifestDeadlineLocked(true);
        break;
    case ConfigKey::MANIFEST_INTERVAL_MS:
    {
        const auto interval = std::get<uint64_t>(value);
        if(interval == 0)
            throw_error("manifest interval must be greater than zero");
        _manifest_interval_ms = interval;
        RefreshManifestDeadlineLocked(true);
    }
    break;

    case ConfigKey::TELEMETRY_AUTO_SEND:
        _telemetry_auto_send = std::get<bool>(value);
        RefreshTelemetryDeadlineLocked(true);
        break;
    case ConfigKey::TELEMETRY_INTERVAL_MS:
    {
        const auto interval = std::get<uint64_t>(value);
        if(interval == 0)
            throw_error("telemetry interval must be greater than zero");
        _telemetry_interval_ms = interval;
        RefreshTelemetryDeadlineLocked(true);
    }
    break;
    case ConfigKey::DISPATCH_FAILURE_POLICY:
    {
        const auto policy = std::get<DispatchFailurePolicy>(value);
        if(policy != DispatchFailurePolicy::DISCARD_BUFFERED && policy != DispatchFailurePolicy::RETAIN_BUFFERED)
            throw_error("unsupported dispatch failure policy");
        _dispatch_failure_policy = policy;
    }
    break;

    case ConfigKey::SYSTEM_UUID:
        _system_uuid = std::get<std::optional<SystemUUID>>(value);
        break;

    case ConfigKey::ACTUATION_ENDPOINT_URL:
        break;

    case ConfigKey::COUNT:
        throw_error("unsupported config key: {}", ConfigKeyToString(key));
    }
}


ConfigValue NstP::GetConfig(ConfigKey key) const
{
    if(key == ConfigKey::ACTUATION_ENDPOINT_URL)
        return _actuation.GetEndpointURL();

    std::scoped_lock lock(_state_mutex);
    ConfigValue value;

    switch(key)
    {
    case ConfigKey::ACTIVE:
        value = _active;
        break;

    case ConfigKey::ENDPOINT_URL:
        value = _endpointURL;
        break;

    case ConfigKey::TRANSPORT_PACKET_SIZE:
        if(!_transport)
            throw_error("transport not initialized - set ENDPOINT_URL first");
        value = _transport->GetPacketSize();
        break;

    case ConfigKey::MANIFEST_AUTO_SEND:
        value = _manifest_auto_send;
        break;

    case ConfigKey::MANIFEST_INTERVAL_MS:
        value = _manifest_interval_ms;
        break;

    case ConfigKey::TELEMETRY_AUTO_SEND:
        value = _telemetry_auto_send;
        break;

    case ConfigKey::TELEMETRY_INTERVAL_MS:
        value = _telemetry_interval_ms;
        break;

    case ConfigKey::DISPATCH_FAILURE_POLICY:
        value = _dispatch_failure_policy;
        break;

    case ConfigKey::SYSTEM_UUID:
        value = _system_uuid;
        break;

    case ConfigKey::ACTUATION_ENDPOINT_URL:
        break;

    case ConfigKey::COUNT:
        throw_error("unsupported config key: {}", ConfigKeyToString(key));
    }

    return value;
}


Device *NstP::AddDevice(uint32_t iana_id, uint32_t schema_id, uint64_t device_id)
{
    std::scoped_lock lock(_state_mutex);
    const auto urn = make_device_urn(iana_id, schema_id, device_id);
    if(auto existing = std::find_if(_devices.begin(), _devices.end(), [&urn](const std::unique_ptr<DeviceP> &device) { return device->_urn == urn; }); existing != _devices.end())
        return existing->get();

    _devices.push_back(std::make_unique<DeviceP>(this, urn));
    _devices.back()->_sequence = _next_device_sequence++;
    return _devices.back().get();
}


void NstP::RemoveDevice(Device *device)
{
    const auto find_device = [this, device]
    {
        auto existing = std::find_if(_devices.begin(), _devices.end(), [device](const std::unique_ptr<DeviceP> &candidate) { return candidate.get() == device; });
        if(existing == _devices.end())
            throw_error("device not found");
        return existing;
    };
    const DeviceURN urn = [this, &find_device]
    {
        std::scoped_lock lock(_state_mutex);
        return (*find_device())->_urn;
    }();
    // Outside _state_mutex: re-announcing can join a thread whose callbacks may add telemetry. Withdrawing
    // knobs first leaves the device in place when it throws.
    _actuation.RemoveDevice(urn);

    std::scoped_lock lock(_state_mutex);
    const auto existing = find_device();
    _manifest_manager->RemoveDevice(urn);
    _pending_devices.erase(std::remove(_pending_devices.begin(), _pending_devices.end(), existing->get()), _pending_devices.end());
    _devices.erase(existing);
    ManifestModifiedLocked();
    RefreshTelemetryDeadlineLocked(false);
}


void NstP::AddRawPayload(uint32_t iana_id, uint32_t payload_type_id, const uint8_t *data, uint16_t size)
{
    if(size == 0 || data == nullptr)
        throw_error("cannot add empty raw payload");

    auto writable_data = std::make_unique<uint8_t[]>(size);
    memcpy(writable_data.get(), data, size);
    std::scoped_lock lock(_state_mutex);
    _raw_payloads.push_back(std::make_unique<RawPayload>(iana_id, payload_type_id, std::move(writable_data), size));

    bool packet_fits;
    try
    {
        packet_fits = PacketFitsTransportLocked();
    }
    catch(...)
    {
        _raw_payloads.pop_back();
        throw;
    }
    if(!packet_fits)
    {
        auto candidate = std::move(_raw_payloads.back());
        _raw_payloads.pop_back();
        PrepareForOverflowCandidateLocked();
        _raw_payloads.push_back(std::move(candidate));
        try
        {
            packet_fits = PacketFitsTransportLocked();
        }
        catch(...)
        {
            _raw_payloads.pop_back();
            throw;
        }
        if(!packet_fits)
        {
            _raw_payloads.pop_back();
            throw_error("raw payload cannot fit in one packet");
        }
    }
    TelemetryModifiedLocked();
}


bool NstP::Dispatch()
{
    std::scoped_lock lock(_state_mutex);
    return DispatchLocked();
}


void NstP::DispatchManifest()
{
    std::scoped_lock lock(_state_mutex);
    try
    {
        DispatchManifestLocked();
    }
    catch(...)
    {
        RefreshManifestDeadlineLocked(true);
        throw;
    }
    RefreshManifestDeadlineLocked(true);
}


void NstP::SetSchemaDatabase(std::shared_ptr<const SchemaDatabase> database)
{
    auto schema_database = std::dynamic_pointer_cast<const SchemaDatabaseP>(database);
    if(database && !schema_database)
        throw_error("schema database must come from SchemaDatabase::Load()");
    std::scoped_lock lock(_schemaMutex);
    _schemaDatabase.swap(schema_database);
}


std::string NstP::GetSensorManifestJson() const
{
    std::shared_ptr<const SchemaDatabaseP> schema_database;
    {
        std::scoped_lock lock(_schemaMutex);
        schema_database = _schemaDatabase;
    }
    if(!schema_database)
        return {};

    std::vector<DeviceURN> urns;
    {
        std::scoped_lock lock(_state_mutex);
        for(const auto &device : _devices)
            urns.push_back(device->_urn);
    }
    return schema_database->ToJson(urns);
}


bool NstP::DispatchLocked()
{
    if(IsEmptyLocked())
    {
        _telemetry_deadline.reset();
        return false;
    }

    if(!_active || !_transport)
    {
        ApplyDispatchFailurePolicyLocked();
        RefreshTelemetryDeadlineLocked(true);
        return false;
    }

    try
    {
        BufferPacketLocked();
    }
    catch(...)
    {
        ApplyDispatchFailurePolicyLocked();
        RefreshTelemetryDeadlineLocked(true);
        throw;
    }

    if(std::exception_ptr unexpected_exception; !DispatchPacketLocked(unexpected_exception))
    {
        ApplyDispatchFailurePolicyLocked();
        RefreshTelemetryDeadlineLocked(true);
        if(unexpected_exception)
            std::rethrow_exception(unexpected_exception);
        return false;
    }

    ClearLocked();
    if(_telemetry_deadline)
    {
        _telemetry_deadline.reset();
        WakeWorkerLocked();
    }
    return true;
}


bool NstP::DispatchPacketLocked(std::exception_ptr &unexpected_exception) noexcept
{
    try
    {
        _transport->DispatchPayloads();
        return true;
    }
    catch(const std::runtime_error &)
    {
        return false;
    }
    catch(...)
    {
        unexpected_exception = std::current_exception();
        return false;
    }
}


void NstP::DispatchManifestLocked()
{
    if(_active && _transport)
        _manifest_manager->SendManifest(*_transport, _transport->GetPacketSize());
}


#ifdef NST_ENABLE_STATISTICS
uint64_t NstP::GetStatisticsCounter(StatisticsCounter counter) const
{
    if(!Statistics::Valid(counter))
        throw_error("invalid statistics counter");
    return _statistics.Get(counter);
}

void NstP::ResetStatisticsCounter(StatisticsCounter counter)
{
    if(!Statistics::Valid(counter))
        throw_error("invalid statistics counter");
    _statistics.Reset(counter);
}

void NstP::ResetStatistics()
{
    _statistics.Reset();
}
#endif

void NstP::ApplyDispatchFailurePolicyLocked()
{
    if(_dispatch_failure_policy == DispatchFailurePolicy::DISCARD_BUFFERED)
        ClearLocked();
}


bool NstP::TelemetryEligibleLocked() const
{
    return _telemetry_auto_send && _active && _transport && !IsEmptyLocked();
}


bool NstP::ManifestEligibleLocked() const
{
    return _manifest_auto_send && _active && _transport && !_manifest_manager->IsEmpty();
}


void NstP::RefreshTelemetryDeadlineLocked(bool reset)
{
    const Deadline previous = _telemetry_deadline;
    if(!TelemetryEligibleLocked())
        _telemetry_deadline.reset();
    else if(reset || !_telemetry_deadline)
        _telemetry_deadline = Clock::now() + std::chrono::milliseconds(_telemetry_interval_ms);
    if(_telemetry_deadline != previous)
        WakeWorkerLocked();
}


void NstP::RefreshManifestDeadlineLocked(bool reset)
{
    const Deadline previous = _manifest_deadline;
    if(!ManifestEligibleLocked())
        _manifest_deadline.reset();
    else if(reset || !_manifest_deadline)
        _manifest_deadline = Clock::now() + std::chrono::milliseconds(_manifest_interval_ms);
    if(_manifest_deadline != previous)
        WakeWorkerLocked();
}


void NstP::WakeWorkerLocked()
{
    // The worker sleeps until the earlier deadline and reads both again when it wakes. Deadlines change
    // only under _state_mutex, so a sleeping worker has to be woken only when one of them changed.
    ++_worker_wakeups;
    _worker_cv.notify_one();
}


void NstP::TelemetryModifiedLocked()
{
    RefreshTelemetryDeadlineLocked(false);
}


void NstP::ManifestModifiedLocked()
{
    RefreshManifestDeadlineLocked(false);
}


void NstP::PrepareForOverflowCandidateLocked()
{
    if(IsEmptyLocked())
        return;
    if(DispatchLocked())
        return;
    if(_dispatch_failure_policy == DispatchFailurePolicy::RETAIN_BUFFERED)
        throw_error("failed to dispatch buffered telemetry");
}


void NstP::DispatchForWorkerLocked(WorkerTask task) noexcept
{
    const auto refresh_deadline = [this, task]
    {
        if(task == WorkerTask::MANIFEST)
            RefreshManifestDeadlineLocked(true);
        else
            RefreshTelemetryDeadlineLocked(true);
    };

    try
    {
        if(task == WorkerTask::MANIFEST)
            DispatchManifestLocked();
        else
            DispatchLocked();
    }
    catch(...)
    {
        refresh_deadline();
        return;
    }
    refresh_deadline();
}


void NstP::WorkerThreadFunc() noexcept
{
    std::unique_lock lock(_state_mutex);
    while(!_worker_stop)
    {
        Deadline next_deadline;
        if(_manifest_deadline)
            next_deadline = _manifest_deadline;
        if(_telemetry_deadline && (!next_deadline || *_telemetry_deadline < *next_deadline))
            next_deadline = _telemetry_deadline;

        _worker_sleep_deadline = next_deadline;
        if(next_deadline)
            _worker_cv.wait_until(lock, *next_deadline);
        else
            _worker_cv.wait(lock, [this] { return _worker_stop || _manifest_deadline || _telemetry_deadline; });
        _worker_sleep_deadline.reset();

        if(_worker_stop)
            break;

        auto now = Clock::now();
        if(_manifest_deadline && *_manifest_deadline <= now)
        {
            _manifest_deadline.reset();
            DispatchForWorkerLocked(WorkerTask::MANIFEST);
        }

        now = Clock::now();
        if(_telemetry_deadline && *_telemetry_deadline <= now)
        {
            _telemetry_deadline.reset();
            DispatchForWorkerLocked(WorkerTask::TELEMETRY);
        }
    }
}


std::string_view NstP::ConfigKeyToString(ConfigKey key)
{
    using KeyValuePair = std::pair<ConfigKey, std::string_view>;
    static constexpr std::array<KeyValuePair, static_cast<size_t>(ConfigKey::COUNT)> KEY_TO_STRING = {
        KeyValuePair{ ConfigKey::ACTIVE,                  "ACTIVE"                  },
        KeyValuePair{ ConfigKey::ENDPOINT_URL,            "ENDPOINT_URL"            },
        KeyValuePair{ ConfigKey::TRANSPORT_PACKET_SIZE,   "TRANSPORT_PACKET_SIZE"   },
        KeyValuePair{ ConfigKey::MANIFEST_AUTO_SEND,      "MANIFEST_AUTO_SEND"      },
        KeyValuePair{ ConfigKey::MANIFEST_INTERVAL_MS,    "MANIFEST_INTERVAL_MS"    },
        KeyValuePair{ ConfigKey::TELEMETRY_AUTO_SEND,     "TELEMETRY_AUTO_SEND"     },
        KeyValuePair{ ConfigKey::TELEMETRY_INTERVAL_MS,   "TELEMETRY_INTERVAL_MS"   },
        KeyValuePair{ ConfigKey::DISPATCH_FAILURE_POLICY, "DISPATCH_FAILURE_POLICY" },
        KeyValuePair{ ConfigKey::SYSTEM_UUID,             "SYSTEM_UUID"             },
        KeyValuePair{ ConfigKey::ACTUATION_ENDPOINT_URL,  "ACTUATION_ENDPOINT_URL"  }
    };
    static_assert(std::size(KEY_TO_STRING) == static_cast<size_t>(ConfigKey::COUNT), "number of entries must match the number of ConfigKey enum values");

    for(const auto &[k, v] : KEY_TO_STRING)
    {
        if(k == key)
            return v;
    }

    return "UNDEFINED";
}


void NstP::MarkPendingLocked(DeviceP *device)
{
    if(device->_pending)
        return;
    const auto position = std::lower_bound(_pending_devices.begin(), _pending_devices.end(), device, [](const DeviceP *a, const DeviceP *b) { return a->_sequence < b->_sequence; });
    _pending_devices.insert(position, device);
    // Set last: a failed insert must not leave the device marked but unlisted
    device->_pending = true;
}


bool NstP::PacketFitsTransportLocked(DeviceP *touched)
{
    // The caller takes the candidate back out of touched unless this returns true, so the payload of
    // touched is left marked stale on every other way out
    struct StalePayload
    {
        explicit StalePayload(DeviceP *d)
            : device(d)
        {
        }
        StalePayload(const StalePayload &) = delete;
        StalePayload &operator=(const StalePayload &) = delete;
        StalePayload(StalePayload &&) = delete;
        StalePayload &operator=(StalePayload &&) = delete;
        ~StalePayload()
        {
            if(device && !keep)
                device->_payload_valid = false;
        }

        DeviceP *device;
        bool keep = false;
    };
    StalePayload stale{ touched };

    if(touched)
    {
        MarkPendingLocked(touched);
        touched->_payload_valid = false;
    }
    if(!_transport)
        throw_error("transport not initialized - set ENDPOINT_URL first");

    uint64_t packet_size = sizeof(ContainerHeader);
    if(_system_uuid)
    {
        _builder.Clear();
        const auto aggregate = BuildAggregateTimeseriesFB(_builder);
        if(aggregate.o != 0)
        {
            _builder.Finish(aggregate);
            if(_builder.GetSize() > std::numeric_limits<uint16_t>::max())
                return false;
            packet_size += sizeof(PayloadHeader) + _builder.GetSize();
        }
    }
    else
    {
        // Only a device whose buffered values changed is built again; the others keep their payload
        for(auto *device : _pending_devices)
        {
            if(!device->_payload_valid)
                RefreshPayloadLocked(*device);
            if(device->_payload.empty())
                continue;
            if(device->_payload.size() > std::numeric_limits<uint16_t>::max())
                return false;
            packet_size += sizeof(PayloadHeader) + device->_payload.size();
        }
    }

    for(const auto &payload : _raw_payloads)
        packet_size += sizeof(PayloadHeader) + payload->_size;

    stale.keep = packet_size <= _transport->GetPacketSize();
    return stale.keep;
}


bool NstP::IsEmptyLocked() const
{
    return _raw_payloads.empty()
        && std::all_of(_pending_devices.begin(), _pending_devices.end(), [](const DeviceP *device) { return device->_payload_valid ? device->_payload.empty() : device->IsEmpty(); });
}


void NstP::ClearLocked()
{
    for(auto *device : _pending_devices)
    {
        device->Clear();
        device->_pending = false;
    }
    _pending_devices.clear();
    _raw_payloads.clear();
}


flatbuffers::Offset<protocol::Timeseries> NstP::BuildTimeseriesFB(const DeviceP &device, flatbuffers::FlatBufferBuilder &builder) const
{
    // Kept by each thread between calls: a device is built again for every value added to it
    static thread_local std::vector<flatbuffers::Offset<nst::protocol::Reading>> reading_offsets;
    reading_offsets.clear();
    for(const auto *reading : device._pending_readings)
    {
        if(!reading->IsEmpty())
            reading_offsets.push_back(reading->BuildFB(builder));
    }
    auto readings = builder.CreateVector(reading_offsets);

    flatbuffers::Offset<flatbuffers::Vector<flatbuffers::Offset<nst::protocol::Snapshot>>> snapshots = 0;
    std::vector<flatbuffers::Offset<nst::protocol::Snapshot>> snapshot_offsets;
    for(const auto &snapshot : device._snapshots)
    {
        if(!snapshot->IsEmpty())
            snapshot_offsets.push_back(snapshot->BuildFB(builder));
    }
    if(!snapshot_offsets.empty())
        snapshots = builder.CreateVector(snapshot_offsets);

    nst::protocol::Namespace device_namespace(device._urn.iana_id, device._urn.schema_id);
    nst::protocol::DeviceURN device_urn(device_namespace, device._urn.device_id);
    return nst::protocol::CreateTimeseries(builder, &device_urn, readings, snapshots);
}


flatbuffers::Offset<protocol::AggregateSystemReadings> NstP::BuildAggregateTimeseriesFB(flatbuffers::FlatBufferBuilder &builder) const
{
    std::vector<flatbuffers::Offset<protocol::AggregateReading>> entries;
    for(const auto *device : _pending_devices)
    {
        if(device->IsEmpty())
            continue;
        const auto timeseries = BuildTimeseriesFB(*device, builder);
        entries.push_back(protocol::CreateAggregateReading(builder, protocol::AggregateReadingValue_Timeseries, timeseries.Union()));
    }
    if(entries.empty())
        return 0;
    const auto system_id = builder.CreateVector(_system_uuid->data(), _system_uuid->size());
    const auto readings = builder.CreateVector(entries);
    return protocol::CreateAggregateSystemReadings(builder, system_id, readings);
}


void NstP::RefreshPayloadLocked(DeviceP &device)
{
    device._payload.clear();
    if(!device.IsEmpty())
    {
        _builder.Clear();
        _builder.Finish(BuildTimeseriesFB(device, _builder));
        device._payload.assign(_builder.GetBufferPointer(), _builder.GetBufferPointer() + _builder.GetSize());
    }
    device._payload_valid = true;
}


void NstP::BufferPacketLocked()
{
    if(!_transport)
        throw_error("transport not initialized - set ENDPOINT_URL first");

    uint64_t total_size = sizeof(ContainerHeader);
    bool aggregate_payload = false;
    if(_system_uuid)
    {
        _builder.Clear();
        const auto aggregate = BuildAggregateTimeseriesFB(_builder);
        if(aggregate.o != 0)
        {
            _builder.Finish(aggregate);
            if(_builder.GetSize() > std::numeric_limits<uint16_t>::max())
                throw_error("aggregate payload exceeds the maximum payload size");
            total_size += sizeof(PayloadHeader) + _builder.GetSize();
            aggregate_payload = true;
        }
    }
    else
    {
        for(auto *device : _pending_devices)
        {
            if(!device->_payload_valid)
                RefreshPayloadLocked(*device);
            if(device->_payload.empty())
                continue;
            if(device->_payload.size() > std::numeric_limits<uint16_t>::max())
                throw_error("timeseries payload exceeds the maximum payload size");
            total_size += sizeof(PayloadHeader) + device->_payload.size();
        }
    }

    for(const auto &payload : _raw_payloads)
        total_size += sizeof(PayloadHeader) + payload->_size;

    // Checked up front so the transport never holds a partial packet
    if(total_size > _transport->GetPacketSize())
        throw_error("packet size exceeds the maximum allowed size");

    bool buffered = true;
    if(aggregate_payload)
        buffered = _transport->AddPayload(IANA_NVIDIA_ID, PAYLOAD_TYPE_AGGREGATE_TIMESERIES_V1, _builder.GetBufferPointer(), static_cast<uint16_t>(_builder.GetSize()));
    else if(!_system_uuid)
    {
        for(const auto *device : _pending_devices)
        {
            if(!device->_payload.empty())
                buffered = buffered && _transport->AddPayload(IANA_OCP_ID, PAYLOAD_TYPE_TIMESERIES_V1, device->_payload.data(), static_cast<uint16_t>(device->_payload.size()));
        }
    }
    for(const auto &payload : _raw_payloads)
        buffered = buffered && _transport->AddPayload(payload->_iana_id, payload->_payload_type_id, payload->_data.get(), payload->_size);
    if(!buffered)
    {
        _transport->ClearPayloads();
        throw_error("transport rejected a payload that fits the packet size");
    }
}


static_assert(nst::protocol::InstanceReadings_MAX == static_cast<uint8_t>(Nst::Precision::COUNT), "mismatching nst::protocol::InstanceReadings and Nst::Precision::Precision");

// Static assert checks: public PLDMSensorUnits must match the FlatBuffer PLDMSensorUnits enum
#define CHECK_ENUM_MATCH(enum1, enum2) static_assert(static_cast<uint16_t>(enum1) == static_cast<uint16_t>(enum2), #enum1 " must match " #enum2 " enum")
CHECK_ENUM_MATCH(PLDMSensorUnits::None, nst::protocol::PLDMSensorUnits_None);
CHECK_ENUM_MATCH(PLDMSensorUnits::Unspecified, nst::protocol::PLDMSensorUnits_Unspecified);
CHECK_ENUM_MATCH(PLDMSensorUnits::DegreesC, nst::protocol::PLDMSensorUnits_DegreesC);
CHECK_ENUM_MATCH(PLDMSensorUnits::DegreesF, nst::protocol::PLDMSensorUnits_DegreesF);
CHECK_ENUM_MATCH(PLDMSensorUnits::Kelvins, nst::protocol::PLDMSensorUnits_Kelvins);
CHECK_ENUM_MATCH(PLDMSensorUnits::Volts, nst::protocol::PLDMSensorUnits_Volts);
CHECK_ENUM_MATCH(PLDMSensorUnits::Amps, nst::protocol::PLDMSensorUnits_Amps);
CHECK_ENUM_MATCH(PLDMSensorUnits::Watts, nst::protocol::PLDMSensorUnits_Watts);
CHECK_ENUM_MATCH(PLDMSensorUnits::Joules, nst::protocol::PLDMSensorUnits_Joules);
CHECK_ENUM_MATCH(PLDMSensorUnits::Coulombs, nst::protocol::PLDMSensorUnits_Coulombs);
CHECK_ENUM_MATCH(PLDMSensorUnits::VA, nst::protocol::PLDMSensorUnits_VA);
CHECK_ENUM_MATCH(PLDMSensorUnits::Nits, nst::protocol::PLDMSensorUnits_Nits);
CHECK_ENUM_MATCH(PLDMSensorUnits::Lumens, nst::protocol::PLDMSensorUnits_Lumens);
CHECK_ENUM_MATCH(PLDMSensorUnits::Lux, nst::protocol::PLDMSensorUnits_Lux);
CHECK_ENUM_MATCH(PLDMSensorUnits::Candelas, nst::protocol::PLDMSensorUnits_Candelas);
CHECK_ENUM_MATCH(PLDMSensorUnits::KPa, nst::protocol::PLDMSensorUnits_KPa);
CHECK_ENUM_MATCH(PLDMSensorUnits::PSI, nst::protocol::PLDMSensorUnits_PSI);
CHECK_ENUM_MATCH(PLDMSensorUnits::Newtons, nst::protocol::PLDMSensorUnits_Newtons);
CHECK_ENUM_MATCH(PLDMSensorUnits::CFM, nst::protocol::PLDMSensorUnits_CFM);
CHECK_ENUM_MATCH(PLDMSensorUnits::RPM, nst::protocol::PLDMSensorUnits_RPM);
CHECK_ENUM_MATCH(PLDMSensorUnits::Hertz, nst::protocol::PLDMSensorUnits_Hertz);
CHECK_ENUM_MATCH(PLDMSensorUnits::Seconds, nst::protocol::PLDMSensorUnits_Seconds);
CHECK_ENUM_MATCH(PLDMSensorUnits::Minutes, nst::protocol::PLDMSensorUnits_Minutes);
CHECK_ENUM_MATCH(PLDMSensorUnits::Hours, nst::protocol::PLDMSensorUnits_Hours);
CHECK_ENUM_MATCH(PLDMSensorUnits::Days, nst::protocol::PLDMSensorUnits_Days);
CHECK_ENUM_MATCH(PLDMSensorUnits::Weeks, nst::protocol::PLDMSensorUnits_Weeks);
CHECK_ENUM_MATCH(PLDMSensorUnits::Mils, nst::protocol::PLDMSensorUnits_Mils);
CHECK_ENUM_MATCH(PLDMSensorUnits::Inches, nst::protocol::PLDMSensorUnits_Inches);
CHECK_ENUM_MATCH(PLDMSensorUnits::Feet, nst::protocol::PLDMSensorUnits_Feet);
CHECK_ENUM_MATCH(PLDMSensorUnits::CubicInches, nst::protocol::PLDMSensorUnits_CubicInches);
CHECK_ENUM_MATCH(PLDMSensorUnits::CubicFeet, nst::protocol::PLDMSensorUnits_CubicFeet);
CHECK_ENUM_MATCH(PLDMSensorUnits::Meters, nst::protocol::PLDMSensorUnits_Meters);
CHECK_ENUM_MATCH(PLDMSensorUnits::CubicCentimeters, nst::protocol::PLDMSensorUnits_CubicCentimeters);
CHECK_ENUM_MATCH(PLDMSensorUnits::CubicMeters, nst::protocol::PLDMSensorUnits_CubicMeters);
CHECK_ENUM_MATCH(PLDMSensorUnits::Liters, nst::protocol::PLDMSensorUnits_Liters);
CHECK_ENUM_MATCH(PLDMSensorUnits::FluidOunces, nst::protocol::PLDMSensorUnits_FluidOunces);
CHECK_ENUM_MATCH(PLDMSensorUnits::Radians, nst::protocol::PLDMSensorUnits_Radians);
CHECK_ENUM_MATCH(PLDMSensorUnits::Steradians, nst::protocol::PLDMSensorUnits_Steradians);
CHECK_ENUM_MATCH(PLDMSensorUnits::Revolutions, nst::protocol::PLDMSensorUnits_Revolutions);
CHECK_ENUM_MATCH(PLDMSensorUnits::Cycles, nst::protocol::PLDMSensorUnits_Cycles);
CHECK_ENUM_MATCH(PLDMSensorUnits::Gravities, nst::protocol::PLDMSensorUnits_Gravities);
CHECK_ENUM_MATCH(PLDMSensorUnits::Ounces, nst::protocol::PLDMSensorUnits_Ounces);
CHECK_ENUM_MATCH(PLDMSensorUnits::Pounds, nst::protocol::PLDMSensorUnits_Pounds);
CHECK_ENUM_MATCH(PLDMSensorUnits::FootPounds, nst::protocol::PLDMSensorUnits_FootPounds);
CHECK_ENUM_MATCH(PLDMSensorUnits::OunceInches, nst::protocol::PLDMSensorUnits_OunceInches);
CHECK_ENUM_MATCH(PLDMSensorUnits::Gauss, nst::protocol::PLDMSensorUnits_Gauss);
CHECK_ENUM_MATCH(PLDMSensorUnits::Gilberts, nst::protocol::PLDMSensorUnits_Gilberts);
CHECK_ENUM_MATCH(PLDMSensorUnits::Henries, nst::protocol::PLDMSensorUnits_Henries);
CHECK_ENUM_MATCH(PLDMSensorUnits::Farads, nst::protocol::PLDMSensorUnits_Farads);
CHECK_ENUM_MATCH(PLDMSensorUnits::Ohms, nst::protocol::PLDMSensorUnits_Ohms);
CHECK_ENUM_MATCH(PLDMSensorUnits::Siemens, nst::protocol::PLDMSensorUnits_Siemens);
CHECK_ENUM_MATCH(PLDMSensorUnits::Moles, nst::protocol::PLDMSensorUnits_Moles);
CHECK_ENUM_MATCH(PLDMSensorUnits::Becquerels, nst::protocol::PLDMSensorUnits_Becquerels);
CHECK_ENUM_MATCH(PLDMSensorUnits::PPM, nst::protocol::PLDMSensorUnits_PPM);
CHECK_ENUM_MATCH(PLDMSensorUnits::Decibels, nst::protocol::PLDMSensorUnits_Decibels);
CHECK_ENUM_MATCH(PLDMSensorUnits::DbA, nst::protocol::PLDMSensorUnits_DbA);
CHECK_ENUM_MATCH(PLDMSensorUnits::DbC, nst::protocol::PLDMSensorUnits_DbC);
CHECK_ENUM_MATCH(PLDMSensorUnits::Grays, nst::protocol::PLDMSensorUnits_Grays);
CHECK_ENUM_MATCH(PLDMSensorUnits::Sieverts, nst::protocol::PLDMSensorUnits_Sieverts);
CHECK_ENUM_MATCH(PLDMSensorUnits::ColorTemperatureDegreesK, nst::protocol::PLDMSensorUnits_ColorTemperatureDegreesK);
CHECK_ENUM_MATCH(PLDMSensorUnits::Bits, nst::protocol::PLDMSensorUnits_Bits);
CHECK_ENUM_MATCH(PLDMSensorUnits::Bytes, nst::protocol::PLDMSensorUnits_Bytes);
CHECK_ENUM_MATCH(PLDMSensorUnits::Words, nst::protocol::PLDMSensorUnits_Words);
CHECK_ENUM_MATCH(PLDMSensorUnits::DoubleWords, nst::protocol::PLDMSensorUnits_DoubleWords);
CHECK_ENUM_MATCH(PLDMSensorUnits::QuadWords, nst::protocol::PLDMSensorUnits_QuadWords);
CHECK_ENUM_MATCH(PLDMSensorUnits::Percentage, nst::protocol::PLDMSensorUnits_Percentage);
CHECK_ENUM_MATCH(PLDMSensorUnits::Pascals, nst::protocol::PLDMSensorUnits_Pascals);
CHECK_ENUM_MATCH(PLDMSensorUnits::Counts, nst::protocol::PLDMSensorUnits_Counts);
CHECK_ENUM_MATCH(PLDMSensorUnits::Grams, nst::protocol::PLDMSensorUnits_Grams);
CHECK_ENUM_MATCH(PLDMSensorUnits::NewtonMeters, nst::protocol::PLDMSensorUnits_NewtonMeters);
CHECK_ENUM_MATCH(PLDMSensorUnits::Hits, nst::protocol::PLDMSensorUnits_Hits);
CHECK_ENUM_MATCH(PLDMSensorUnits::Misses, nst::protocol::PLDMSensorUnits_Misses);
CHECK_ENUM_MATCH(PLDMSensorUnits::Retries, nst::protocol::PLDMSensorUnits_Retries);
CHECK_ENUM_MATCH(PLDMSensorUnits::OverrunsOverflows, nst::protocol::PLDMSensorUnits_OverrunsOverflows);
CHECK_ENUM_MATCH(PLDMSensorUnits::Underruns, nst::protocol::PLDMSensorUnits_Underruns);
CHECK_ENUM_MATCH(PLDMSensorUnits::Collisions, nst::protocol::PLDMSensorUnits_Collisions);
CHECK_ENUM_MATCH(PLDMSensorUnits::Packets, nst::protocol::PLDMSensorUnits_Packets);
CHECK_ENUM_MATCH(PLDMSensorUnits::Messages, nst::protocol::PLDMSensorUnits_Messages);
CHECK_ENUM_MATCH(PLDMSensorUnits::Characters, nst::protocol::PLDMSensorUnits_Characters);
CHECK_ENUM_MATCH(PLDMSensorUnits::Errors, nst::protocol::PLDMSensorUnits_Errors);
CHECK_ENUM_MATCH(PLDMSensorUnits::CorrectedErrors, nst::protocol::PLDMSensorUnits_CorrectedErrors);
CHECK_ENUM_MATCH(PLDMSensorUnits::UncorrectableErrors, nst::protocol::PLDMSensorUnits_UncorrectableErrors);
CHECK_ENUM_MATCH(PLDMSensorUnits::SquareMils, nst::protocol::PLDMSensorUnits_SquareMils);
CHECK_ENUM_MATCH(PLDMSensorUnits::SquareInches, nst::protocol::PLDMSensorUnits_SquareInches);
CHECK_ENUM_MATCH(PLDMSensorUnits::SquareFeet, nst::protocol::PLDMSensorUnits_SquareFeet);
CHECK_ENUM_MATCH(PLDMSensorUnits::SquareCentimeters, nst::protocol::PLDMSensorUnits_SquareCentimeters);
CHECK_ENUM_MATCH(PLDMSensorUnits::SquareMeters, nst::protocol::PLDMSensorUnits_SquareMeters);
CHECK_ENUM_MATCH(PLDMSensorUnits::OEMUnit, nst::protocol::PLDMSensorUnits_OEMUnit);

// Static assert checks: public GPUMgmtUnits must match the FlatBuffer GPUMgmtUnits enum
CHECK_ENUM_MATCH(GPUMgmtUnits::None, nst::protocol::GPUMgmtUnits_None);
CHECK_ENUM_MATCH(GPUMgmtUnits::AbsoluteHumidity, nst::protocol::GPUMgmtUnits_AbsoluteHumidity);
CHECK_ENUM_MATCH(GPUMgmtUnits::LinearVelocity, nst::protocol::GPUMgmtUnits_LinearVelocity);
CHECK_ENUM_MATCH(GPUMgmtUnits::RotationalAcceleration, nst::protocol::GPUMgmtUnits_RotationalAcceleration);

}


namespace nst
{

NstPtr Nst::Create()
{
    return NstPtr(std::make_unique<NstP>().release(), [](Nst *nst) noexcept { std::unique_ptr<Nst> owned(nst); });
}


std::string_view Nst::Version()
{
    // NST_VERSION_* arrive as CMake compile definitions, so cppcheck's
    // standalone preprocessor cannot expand this STR(...) stringize chain.
    // cppcheck-suppress unknownMacro
    return STR(NST_VERSION_MAJOR) "." STR(NST_VERSION_MINOR) "." STR(NST_VERSION_PATCH);
}

}
