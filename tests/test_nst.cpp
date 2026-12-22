// SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include <arpa/inet.h>
#include <atomic>
#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>
#include <cerrno>
#include <chrono>
#include <climits>
#include <cmath>
#include <condition_variable>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <exception>
#include <initializer_list>
#include <iterator>
#include <limits>
#include <memory>
#include <mutex>
#include <numeric>
#include <set>
#include <stdexcept>
#include <string>
#include <sys/resource.h>
#include <sys/syscall.h>
#include <thread>
#include <unistd.h>
#include <utility>
#include <variant>
#include <vector>
#include "../tools/uuid.h"
#include "network/network_transport.h"
#include "network/network_transport_tcp.h"
#include "network/network_transport_udp.h"
#include "nst_api.h"
#include "nst_c.h"
#include "nst_defs.h"
#include "private/nst.h"
#include "private/nst_c_context.h"
#include "support/tcp_port.h"
#include "utils/misc.h"
#include "utils/raii.h"

using namespace nst;

namespace
{
constexpr uint32_t kTestDeviceIanaId = 5703;
constexpr uint32_t kTestDeviceSchemaId = 1;
constexpr uint64_t kTestDeviceId = 1;

std::mutex timestamp_overrides_mutex;
std::deque<uint64_t> timestamp_overrides;
std::atomic<bool> short_next_send{ false };

uint64_t current_timestamp_fallback_ms()
{
    return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch()).count();
}

struct NonStdSendFailure
{
};

struct FakeTransportState
{
    uint64_t packet_size = 4096;
    std::string endpoint_url;
    std::vector<std::vector<uint8_t>> packets;
    std::exception_ptr send_exception;
    std::atomic<size_t> send_attempts{ 0 };
    std::atomic<size_t> successful_sends{ 0 };
    std::atomic<int> sends_in_progress{ 0 };
    std::atomic<int> maximum_concurrent_sends{ 0 };
    std::chrono::milliseconds send_delay{ 0 };
};

class FakeTransport final : public NetworkTransport
{
public:
    explicit FakeTransport(std::shared_ptr<FakeTransportState> state)
        : _state(std::move(state))
    {
    }

    uint64_t GetPacketSize() const override
    {
        return _state->packet_size;
    }

    void SetPacketSize(uint64_t packet_size) override
    {
        _state->packet_size = packet_size;
    }

protected:
    bool SendContainer(const NetworkPeer *peer, const uint8_t *data, uint64_t size) override
    {
        if(peer != nullptr)
            return false;
        _state->send_attempts.fetch_add(1);
        const int sends_in_progress = _state->sends_in_progress.fetch_add(1) + 1;
        int observed_maximum = _state->maximum_concurrent_sends.load();
        while(sends_in_progress > observed_maximum && !_state->maximum_concurrent_sends.compare_exchange_weak(observed_maximum, sends_in_progress))
        {
        }

        const auto finish_send = [this] { _state->sends_in_progress.fetch_sub(1); };
        if(_state->send_delay.count() > 0)
            std::this_thread::sleep_for(_state->send_delay);
        if(_state->send_exception)
        {
            finish_send();
            std::rethrow_exception(_state->send_exception);
        }

        if(size == 0)
            _state->packets.emplace_back();
        else
            _state->packets.emplace_back(data, data + size);
        _state->successful_sends.fetch_add(1);
        finish_send();
        return true;
    }

private:
    std::shared_ptr<FakeTransportState> _state;
};

// Records the container a dispatch would send.
class PacketCapture final : public NetworkTransport
{
public:
    explicit PacketCapture(uint64_t packet_size)
        : _packetSize(packet_size)
    {
    }

    uint64_t GetPacketSize() const override
    {
        return _packetSize;
    }

    void SetPacketSize(uint64_t packet_size) override
    {
        _packetSize = packet_size;
    }

    std::vector<uint8_t> packet;

protected:
    bool SendContainer(const NetworkPeer *, const uint8_t *data, uint64_t size) override
    {
        packet.assign(data, data + size);
        return true;
    }

private:
    uint64_t _packetSize;
};

NstP::TransportFactory MakeFakeTransportFactory(std::shared_ptr<FakeTransportState> state)
{
    return [state](const std::string &uri)
    {
        state->endpoint_url = uri;
        return std::make_unique<FakeTransport>(state);
    };
}

NstPtr MakeOwnedNst(std::unique_ptr<NstP> nst)
{
    return NstPtr(nst.release(), [](Nst *nst) noexcept { std::unique_ptr<Nst> owned(nst); });
}

struct UseFakeTransport
{
};

constexpr UseFakeTransport use_fake_transport;

template<typename Predicate>
bool WaitUntil(Predicate predicate, std::chrono::milliseconds timeout = std::chrono::milliseconds(500))
{
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    while(std::chrono::steady_clock::now() < deadline)
    {
        if(predicate())
            return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    return predicate();
}

}

namespace nst
{
uint64_t get_current_timestamp_ms()
{
    {
        std::scoped_lock lock(timestamp_overrides_mutex);
        if(!timestamp_overrides.empty())
        {
            const uint64_t timestamp = timestamp_overrides.front();
            timestamp_overrides.pop_front();
            return timestamp;
        }
    }

    return current_timestamp_fallback_ms();
}
}

extern "C" ssize_t sendto(int socket, const void *message, size_t length, int flags, const struct sockaddr *dest_addr, socklen_t dest_len)
{
    if(short_next_send.exchange(false))
        return length == 0 ? 0 : static_cast<ssize_t>(length - 1);

    return static_cast<ssize_t>(syscall(SYS_sendto, socket, message, length, flags, dest_addr, dest_len));
}

class NstUnitTest
{
public:
    static std::string_view CallConfigKeyToString(ConfigKey key)
    {
        return NstP::ConfigKeyToString(key);
    }

    // Returns the container the next dispatch would send, without sending it.
    static std::vector<uint8_t> CallBuildPacket(Nst *nst)
    {
        auto *p = static_cast<NstP *>(nst);
        std::scoped_lock lock(p->_state_mutex);
        if(!p->_transport)
            p->BufferPacketLocked();
        std::unique_ptr<NetworkTransport> transport = std::make_unique<PacketCapture>(p->_transport->GetPacketSize());
        const auto *capture = static_cast<const PacketCapture *>(transport.get());
        p->_transport.swap(transport);
        try
        {
            p->BufferPacketLocked();
            p->_transport->DispatchPayloads();
        }
        catch(...)
        {
            p->_transport.swap(transport);
            throw;
        }
        p->_transport.swap(transport);
        return capture->packet;
    }

    // Devices the next dispatch visits, in visiting order.
    static std::vector<const Device *> PendingDevices(Nst *nst)
    {
        auto *p = static_cast<NstP *>(nst);
        std::scoped_lock lock(p->_state_mutex);
        return std::vector<const Device *>(p->_pending_devices.begin(), p->_pending_devices.end());
    }

    // The Timeseries payload of a device, built from every reading and snapshot it owns; empty when
    // nothing is buffered. Does not use what the library tracks about buffered values.
    static std::vector<uint8_t> ReferencePayload(const DeviceP &device)
    {
        flatbuffers::FlatBufferBuilder builder;
        std::vector<flatbuffers::Offset<nst::protocol::Reading>> reading_offsets;
        for(const auto &reading : device._readings)
        {
            if(!reading->IsEmpty())
                reading_offsets.push_back(reading->BuildFB(builder));
        }
        std::vector<flatbuffers::Offset<nst::protocol::Snapshot>> snapshot_offsets;
        const auto readings = builder.CreateVector(reading_offsets);
        for(const auto &snapshot : device._snapshots)
        {
            if(!snapshot->IsEmpty())
                snapshot_offsets.push_back(snapshot->BuildFB(builder));
        }
        if(reading_offsets.empty() && snapshot_offsets.empty())
            return {};
        flatbuffers::Offset<flatbuffers::Vector<flatbuffers::Offset<nst::protocol::Snapshot>>> snapshots = 0;
        if(!snapshot_offsets.empty())
            snapshots = builder.CreateVector(snapshot_offsets);
        const nst::protocol::Namespace device_namespace(device._urn.iana_id, device._urn.schema_id);
        const nst::protocol::DeviceURN device_urn(device_namespace, device._urn.device_id);
        builder.Finish(nst::protocol::CreateTimeseries(builder, &device_urn, readings, snapshots));
        return std::vector<uint8_t>(builder.GetBufferPointer(), builder.GetBufferPointer() + builder.GetSize());
    }

    // Readings the next build of the device visits, in visiting order, each as its position among
    // the readings of the device.
    static std::vector<size_t> PendingReadings(Nst *nst, Device *device)
    {
        auto *p = static_cast<NstP *>(nst);
        std::scoped_lock lock(p->_state_mutex);
        const auto &readings = static_cast<DeviceP *>(device)->_readings;
        std::vector<size_t> positions;
        for(const auto *pending : static_cast<DeviceP *>(device)->_pending_readings)
        {
            const auto found = std::find_if(readings.begin(), readings.end(), [pending](const std::unique_ptr<ReadingP> &reading) { return reading.get() == pending; });
            positions.push_back(static_cast<size_t>(found - readings.begin()));
        }
        return positions;
    }

    // Devices that keep a payload, and those among them whose payload differs from one built anew.
    struct KeptPayloads
    {
        size_t kept = 0;
        size_t stale = 0;
    };

    static KeptPayloads CheckKeptPayloads(Nst *nst)
    {
        auto *p = static_cast<NstP *>(nst);
        std::scoped_lock lock(p->_state_mutex);
        KeptPayloads result;
        for(const auto &device : p->_devices)
        {
            if(!device->_payload_valid)
                continue;
            ++result.kept;
            if(device->_payload != ReferencePayload(*device))
                ++result.stale;
        }
        return result;
    }

    // Times the worker was asked to wake because a deadline changed.
    static uint64_t WorkerWakeups(Nst *nst)
    {
        auto *p = static_cast<NstP *>(nst);
        std::scoped_lock lock(p->_state_mutex);
        return p->_worker_wakeups;
    }

    // The deadline the worker thread sleeps towards; empty while it runs or waits without one.
    static std::optional<std::chrono::steady_clock::time_point> WorkerSleepDeadline(Nst *nst)
    {
        auto *p = static_cast<NstP *>(nst);
        std::scoped_lock lock(p->_state_mutex);
        return p->_worker_sleep_deadline;
    }

    static void CallBuildSensorManifestFB(Nst *)
    {
        flatbuffers::FlatBufferBuilder builder(256);

        auto model_name = builder.CreateString("test_model");
        auto device = nst::protocol::CreateDeviceDetail(builder, 0, 0, 0, model_name);
        auto pldm_unit = nst::protocol::CreatePLDMUnit(builder, nst::protocol::PLDMSensorUnits_DegreesC);
        auto sensor = nst::protocol::CreateSensor(builder, 1, nullptr, 0, nst::protocol::Unit_PLDMUnit, pldm_unit.Union(), device);

        auto sensors = builder.CreateVector(std::vector<flatbuffers::Offset<nst::protocol::Sensor>>{ sensor });
        auto manifest = nst::protocol::CreateSensorManifest(builder, sensors);
        builder.Finish(manifest);
    }

    static void ResetManifestDeadline(Nst *nst, bool value)
    {
        auto *p = static_cast<NstP *>(nst);
        std::scoped_lock lock(p->_state_mutex);
        p->RefreshManifestDeadlineLocked(value);
    }

    static std::optional<std::chrono::steady_clock::time_point> ManifestDeadline(Nst *nst)
    {
        auto *p = static_cast<NstP *>(nst);
        std::scoped_lock lock(p->_state_mutex);
        return p->_manifest_deadline;
    }

    static void SetTimestampOverrides(std::initializer_list<uint64_t> timestamps)
    {
        std::scoped_lock lock(timestamp_overrides_mutex);
        timestamp_overrides.assign(timestamps.begin(), timestamps.end());
    }

    static void ResetTimestampOverrides()
    {
        std::scoped_lock lock(timestamp_overrides_mutex);
        timestamp_overrides.clear();
    }

    static std::optional<std::chrono::steady_clock::time_point> TelemetryDeadline(Nst *nst)
    {
        auto *p = static_cast<NstP *>(nst);
        std::scoped_lock lock(p->_state_mutex);
        return p->_telemetry_deadline;
    }

    static void MakeBothDeadlinesDue(Nst *nst)
    {
        auto *p = static_cast<NstP *>(nst);
        {
            std::scoped_lock lock(p->_state_mutex);
            const auto now = NstP::Clock::now();
            p->_manifest_deadline = now;
            p->_telemetry_deadline = now;
        }
        p->_worker_cv.notify_one();
    }
};

// Test fixture for Nst tests
class NstTestFixture
{
public:
    NstTestFixture()
        : owned_nst(Nst::Create())
        , nst(owned_nst.get())
        , device(nst->AddDevice(kTestDeviceIanaId, kTestDeviceSchemaId, kTestDeviceId))
    {
    }

    explicit NstTestFixture(UseFakeTransport, uint64_t packet_size = 4096)
        : fake_transport(std::make_shared<FakeTransportState>())
        , owned_nst(MakeOwnedNst(std::make_unique<NstP>(MakeFakeTransportFactory(fake_transport))))
        , nst(owned_nst.get())
        , device(nst->AddDevice(kTestDeviceIanaId, kTestDeviceSchemaId, kTestDeviceId))
    {
        fake_transport->packet_size = packet_size;
    }

    std::shared_ptr<FakeTransportState> fake_transport;
    NstPtr owned_nst;
    Nst *nst = nullptr;
    Device *device = nullptr;
};

class CNstView
{
public:
    explicit CNstView(Nst *nst)
        : _context(NstPtr(nst, [](Nst *) noexcept {}))
        , _device(nst->AddDevice(kTestDeviceIanaId, kTestDeviceSchemaId, kTestDeviceId))
    {
    }

    operator nst_t *()
    {
        return &_context;
    }

    operator const nst_t *() const
    {
        return &_context;
    }

    nst_device_t *Device()
    {
        return &_device;
    }

private:
    nst_context _context;
    nst_device _device;
};

// Port for the UDP listener
const int port = 19119;

static UdpEndpoint UdpRemote(const std::string &host, uint16_t remote_port)
{
    return UdpEndpoint{
        network::Role::CONNECT, network::Endpoint{ host, remote_port },
         UdpOptions()
    };
}

class NoFileLimitGuard
{
public:
    NoFileLimitGuard()
        : _active(getrlimit(RLIMIT_NOFILE, &_saved) == 0)
    {
    }

    ~NoFileLimitGuard()
    {
        if(_active)
            setrlimit(RLIMIT_NOFILE, &_saved);
    }

    bool LimitToStandardStreams()
    {
        if(!_active)
            return false;

        rlimit limited = _saved;
        limited.rlim_cur = 3;
        return setrlimit(RLIMIT_NOFILE, &limited) == 0;
    }

private:
    rlimit _saved{};
    bool _active = false;
};

class ShortSendGuard
{
public:
    ShortSendGuard()
    {
        short_next_send.store(true);
    }

    ~ShortSendGuard()
    {
        short_next_send.store(false);
    }
};

class TimestampOverrideGuard
{
public:
    explicit TimestampOverrideGuard(std::initializer_list<uint64_t> timestamps)
    {
        NstUnitTest::SetTimestampOverrides(timestamps);
    }

    ~TimestampOverrideGuard()
    {
        NstUnitTest::ResetTimestampOverrides();
    }
};

// ============================================================================
// C API Tests
// ============================================================================

TEST_CASE("Nst - static create and destroy", "[nst]")
{
    SECTION("Create and destroy Nst instance")
    {
        auto bus = Nst::Create();
        REQUIRE(bus != nullptr);
    }

    SECTION("Multiple instances can be created")
    {
        auto bus1 = Nst::Create();
        auto bus2 = Nst::Create();

        REQUIRE(bus1 != nullptr);
        REQUIRE(bus2 != nullptr);
        REQUIRE(bus1 != bus2);
    }
}

TEST_CASE("C API - nst_version", "[c-api]")
{
    SECTION("Version string is not null and not empty")
    {
        const char *version = nst_version();
        REQUIRE(version != nullptr);
        std::string version_str(version);
        REQUIRE_THAT(version_str, Catch::Matchers::Matches("[0-9]+\\.[0-9]+\\.[0-9]+"));
    }
}

TEST_CASE("C wrapper API - lifecycle and status strings", "[c-api][wrapper]")
{
    REQUIRE(std::string(nst_status_string(NST_STATUS_OK)) == "ok");
    REQUIRE(std::string(nst_status_string(NST_STATUS_INVALID_ARGUMENT)) == "invalid argument");
    REQUIRE(std::string(nst_status_string(NST_STATUS_BUFFER_TOO_SMALL)) == "buffer too small");
    REQUIRE(std::string(nst_status_string(NST_STATUS_OUT_OF_MEMORY)) == "out of memory");
    REQUIRE(std::string(nst_status_string(NST_STATUS_RUNTIME_ERROR)) == "runtime error");
    REQUIRE(std::string(nst_status_string(NST_STATUS_UNKNOWN_ERROR)) == "unknown error");
    REQUIRE(std::string(nst_status_string(static_cast<nst_status_t>(999))) == "unknown status");

    REQUIRE(nst_create(nullptr) == NST_STATUS_INVALID_ARGUMENT);

    nst_t *c_nst = nullptr;
    REQUIRE(nst_create(&c_nst) == NST_STATUS_OK);
    REQUIRE(c_nst != nullptr);
    nst_destroy(c_nst);

    nst_destroy(nullptr);
}

TEST_CASE("C wrapper API - configuration", "[c-api][wrapper][config]")
{
    NstTestFixture fixture(use_fake_transport);
    CNstView c_nst(fixture.nst);

    REQUIRE(nst_config_set_active(nullptr, true) == NST_STATUS_INVALID_ARGUMENT);
    REQUIRE(nst_config_get_active(c_nst, nullptr) == NST_STATUS_INVALID_ARGUMENT);

    bool active = true;
    REQUIRE(nst_config_get_active(c_nst, &active) == NST_STATUS_OK);
    REQUIRE(active == false);
    REQUIRE(nst_config_set_active(c_nst, true) == NST_STATUS_OK);
    REQUIRE(nst_config_get_active(c_nst, &active) == NST_STATUS_OK);
    REQUIRE(active == true);

    REQUIRE(nst_config_set_endpoint_url(nullptr, "fake://config") == NST_STATUS_INVALID_ARGUMENT);
    REQUIRE(nst_config_set_endpoint_url(c_nst, nullptr) == NST_STATUS_INVALID_ARGUMENT);
    REQUIRE(nst_config_get_endpoint_url(nullptr, nullptr, 0, nullptr) == NST_STATUS_INVALID_ARGUMENT);
    REQUIRE(nst_config_get_endpoint_url(c_nst, nullptr, 0, nullptr) == NST_STATUS_INVALID_ARGUMENT);

    REQUIRE(nst_config_set_endpoint_url(c_nst, "fake://config") == NST_STATUS_OK);
    size_t required_size = 0;
    REQUIRE(nst_config_get_endpoint_url(c_nst, nullptr, 0, &required_size) == NST_STATUS_BUFFER_TOO_SMALL);
    REQUIRE(required_size == std::string("fake://config").size() + 1);
    char endpoint_url[4] = {};
    REQUIRE(nst_config_get_endpoint_url(c_nst, endpoint_url, sizeof(endpoint_url), &required_size) == NST_STATUS_BUFFER_TOO_SMALL);
    std::vector<char> endpoint_buffer(required_size);
    REQUIRE(nst_config_get_endpoint_url(c_nst, endpoint_buffer.data(), endpoint_buffer.size(), &required_size) == NST_STATUS_OK);
    REQUIRE(std::string(endpoint_buffer.data()) == "fake://config");

    REQUIRE(nst_config_set_transport_packet_size(nullptr, 1024) == NST_STATUS_INVALID_ARGUMENT);
    REQUIRE(nst_config_get_transport_packet_size(c_nst, nullptr) == NST_STATUS_INVALID_ARGUMENT);
    REQUIRE(nst_config_set_transport_packet_size(c_nst, 2048) == NST_STATUS_OK);
    uint64_t packet_size = 0;
    REQUIRE(nst_config_get_transport_packet_size(c_nst, &packet_size) == NST_STATUS_OK);
    REQUIRE(packet_size == 2048);

    REQUIRE(nst_config_set_manifest_interval_ms(nullptr, 10) == NST_STATUS_INVALID_ARGUMENT);
    REQUIRE(nst_config_get_manifest_interval_ms(c_nst, nullptr) == NST_STATUS_INVALID_ARGUMENT);
    uint64_t interval_ms = 0;
    REQUIRE(nst_config_get_manifest_interval_ms(c_nst, &interval_ms) == NST_STATUS_OK);
    REQUIRE(interval_ms == 5000);
    REQUIRE(nst_config_set_manifest_interval_ms(c_nst, 1234) == NST_STATUS_OK);
    REQUIRE(nst_config_get_manifest_interval_ms(c_nst, &interval_ms) == NST_STATUS_OK);
    REQUIRE(interval_ms == 1234);

    REQUIRE(nst_config_set_manifest_auto_send(nullptr, true) == NST_STATUS_INVALID_ARGUMENT);
    REQUIRE(nst_config_get_manifest_auto_send(c_nst, nullptr) == NST_STATUS_INVALID_ARGUMENT);
    bool auto_send = false;
    REQUIRE(nst_config_get_manifest_auto_send(c_nst, &auto_send) == NST_STATUS_OK);
    REQUIRE_FALSE(auto_send);
    REQUIRE(nst_config_set_manifest_auto_send(c_nst, true) == NST_STATUS_OK);
    REQUIRE(nst_config_get_manifest_auto_send(c_nst, &auto_send) == NST_STATUS_OK);
    REQUIRE(auto_send == true);

    REQUIRE(nst_config_set_telemetry_auto_send(nullptr, true) == NST_STATUS_INVALID_ARGUMENT);
    REQUIRE(nst_config_get_telemetry_auto_send(c_nst, nullptr) == NST_STATUS_INVALID_ARGUMENT);
    REQUIRE(nst_config_get_telemetry_auto_send(c_nst, &auto_send) == NST_STATUS_OK);
    REQUIRE_FALSE(auto_send);
    REQUIRE(nst_config_set_telemetry_auto_send(c_nst, true) == NST_STATUS_OK);
    REQUIRE(nst_config_get_telemetry_auto_send(c_nst, &auto_send) == NST_STATUS_OK);
    REQUIRE(auto_send);

    REQUIRE(nst_config_set_telemetry_interval_ms(nullptr, 10) == NST_STATUS_INVALID_ARGUMENT);
    REQUIRE(nst_config_get_telemetry_interval_ms(c_nst, nullptr) == NST_STATUS_INVALID_ARGUMENT);
    REQUIRE(nst_config_get_telemetry_interval_ms(c_nst, &interval_ms) == NST_STATUS_OK);
    REQUIRE(interval_ms == 1000);
    REQUIRE(nst_config_set_telemetry_interval_ms(c_nst, 0) == NST_STATUS_RUNTIME_ERROR);
    REQUIRE(nst_config_set_telemetry_interval_ms(c_nst, 321) == NST_STATUS_OK);
    REQUIRE(nst_config_get_telemetry_interval_ms(c_nst, &interval_ms) == NST_STATUS_OK);
    REQUIRE(interval_ms == 321);

    nst_dispatch_failure_policy_t policy = NST_DISPATCH_FAILURE_RETAIN_BUFFERED;
    REQUIRE(nst_config_set_dispatch_failure_policy(nullptr, policy) == NST_STATUS_INVALID_ARGUMENT);
    REQUIRE(nst_config_get_dispatch_failure_policy(c_nst, nullptr) == NST_STATUS_INVALID_ARGUMENT);
    REQUIRE(nst_config_set_dispatch_failure_policy(c_nst, static_cast<nst_dispatch_failure_policy_t>(99)) == NST_STATUS_INVALID_ARGUMENT);
    REQUIRE(nst_config_get_dispatch_failure_policy(c_nst, &policy) == NST_STATUS_OK);
    REQUIRE(policy == NST_DISPATCH_FAILURE_DISCARD_BUFFERED);
    REQUIRE(nst_config_set_dispatch_failure_policy(c_nst, NST_DISPATCH_FAILURE_RETAIN_BUFFERED) == NST_STATUS_OK);
    REQUIRE(nst_config_get_dispatch_failure_policy(c_nst, &policy) == NST_STATUS_OK);
    REQUIRE(policy == NST_DISPATCH_FAILURE_RETAIN_BUFFERED);

    REQUIRE(nst_config_set_manifest_interval_ms(c_nst, 0) == NST_STATUS_RUNTIME_ERROR);
}

TEST_CASE("C wrapper API - runtime exceptions become status codes", "[c-api][wrapper][errors]")
{
    nst_t *c_nst = nullptr;
    REQUIRE(nst_create(&c_nst) == NST_STATUS_OK);

    REQUIRE(nst_config_set_transport_packet_size(c_nst, 1024) == NST_STATUS_RUNTIME_ERROR);
    REQUIRE(nst_config_set_endpoint_url(c_nst, "sctp://127.0.0.1:9091") == NST_STATUS_RUNTIME_ERROR);

    nst_destroy(c_nst);
}

// ============================================================================
// Nst Class Tests
// ============================================================================

TEST_CASE("Nst - Version method", "[nst]")
{
    SECTION("Static version method returns same as C API")
    {
        auto cpp_version = Nst::Version();
        auto c_version = nst_version();

        REQUIRE(cpp_version == c_version);
        REQUIRE(!cpp_version.empty());
    }
}

TEST_CASE("Nst - Configuration management", "[nst][config]")
{
    NstTestFixture fixture;

    SECTION("ACTIVE configuration")
    {
        // Test setting and getting boolean value
        fixture.nst->SetConfig(ConfigKey::ACTIVE, true);
        auto value = fixture.nst->GetConfig(ConfigKey::ACTIVE);
        REQUIRE(std::get<bool>(value) == true);

        fixture.nst->SetConfig(ConfigKey::ACTIVE, false);
        value = fixture.nst->GetConfig(ConfigKey::ACTIVE);
        REQUIRE(std::get<bool>(value) == false);
    }

    SECTION("ENDPOINT_URL configuration")
    {
        std::string test_url = "udp://localhost:" + std::to_string(port);
        fixture.nst->SetConfig(ConfigKey::ENDPOINT_URL, test_url);

        auto value = fixture.nst->GetConfig(ConfigKey::ENDPOINT_URL);
        REQUIRE(std::get<std::string>(value) == test_url);
    }

    SECTION("TRANSPORT_PACKET_SIZE configuration")
    {
        uint64_t packet_size = 1024;

        // First set endpoint URL to create transport
        fixture.nst->SetConfig(ConfigKey::ENDPOINT_URL, std::string("udp://localhost:" + std::to_string(port)));

        fixture.nst->SetConfig(ConfigKey::TRANSPORT_PACKET_SIZE, packet_size);
        auto value = fixture.nst->GetConfig(ConfigKey::TRANSPORT_PACKET_SIZE);
        REQUIRE(std::get<uint64_t>(value) == packet_size);
    }

    SECTION("TRANSPORT_PACKET_SIZE configuration without endpoint")
    {
        uint64_t packet_size = 1024;

        REQUIRE_THROWS(fixture.nst->SetConfig(ConfigKey::TRANSPORT_PACKET_SIZE, packet_size));
        REQUIRE_THROWS(fixture.nst->GetConfig(ConfigKey::TRANSPORT_PACKET_SIZE));
    }

    SECTION("TRANSPORT_PACKET_SIZE invalid value throws error")
    {
        // First set endpoint URL to create transport
        fixture.nst->SetConfig(ConfigKey::ENDPOINT_URL, std::string("udp://localhost:" + std::to_string(port)));

        // Try to set invalid packet size (exceeds UDP maximum)
        uint64_t invalid_packet_size = 65535;
        REQUIRE_THROWS(fixture.nst->SetConfig(ConfigKey::TRANSPORT_PACKET_SIZE, invalid_packet_size));
    }

    SECTION("Invalid configuration key throws error")
    {
        REQUIRE_THROWS(fixture.nst->SetConfig(ConfigKey::COUNT, true));
        REQUIRE_THROWS(fixture.nst->GetConfig(ConfigKey::COUNT));
    }

    SECTION("Invalid endpoints throw error")
    {
        // Invalid protocol
        REQUIRE_THROWS(fixture.nst->SetConfig(ConfigKey::ENDPOINT_URL, std::string("sctp://localhost:" + std::to_string(port))));
        // Unimplemented protocols
        REQUIRE_THROWS(fixture.nst->SetConfig(ConfigKey::ENDPOINT_URL, std::string("grpc://localhost:" + std::to_string(port))));
        REQUIRE_THROWS(fixture.nst->SetConfig(ConfigKey::ENDPOINT_URL, std::string("mqtt://localhost:" + std::to_string(port))));
#ifdef NST_DISABLE_QUIC
        // A build without QUIC knows no quic:// scheme
        REQUIRE_THROWS_WITH(fixture.nst->SetConfig(ConfigKey::ENDPOINT_URL, std::string("quic://localhost:" + std::to_string(port))), Catch::Matchers::ContainsSubstring("unsupported protocol: quic"));
#endif
        // Invalid ports
        REQUIRE_THROWS(fixture.nst->SetConfig(ConfigKey::ENDPOINT_URL, std::string("udp://localhost")));
        REQUIRE_THROWS(fixture.nst->SetConfig(ConfigKey::ENDPOINT_URL, std::string("udp://localhost:")));
        REQUIRE_THROWS(fixture.nst->SetConfig(ConfigKey::ENDPOINT_URL, std::string("udp://localhost:123abc")));
        REQUIRE_THROWS(fixture.nst->SetConfig(ConfigKey::ENDPOINT_URL, std::string("udp://localhost:0")));
        REQUIRE_THROWS(fixture.nst->SetConfig(ConfigKey::ENDPOINT_URL, std::string("udp://localhost:65536")));
        REQUIRE_THROWS(fixture.nst->SetConfig(ConfigKey::ENDPOINT_URL, std::string("udp://localhost:-1")));
        REQUIRE_THROWS(fixture.nst->SetConfig(ConfigKey::ENDPOINT_URL, std::string("udp://2001:db8::1:9091")));
        // Invalid host
        REQUIRE_THROWS(fixture.nst->SetConfig(ConfigKey::ENDPOINT_URL, std::string("udp://:" + std::to_string(port))));
        // Missing protocol separator
        REQUIRE_THROWS(fixture.nst->SetConfig(ConfigKey::ENDPOINT_URL, std::string("localhost:" + std::to_string(port))));
    }
}

TEST_CASE("Endpoint construction does not block other configuration", "[nst][config][worker]")
{
    auto state = std::make_shared<FakeTransportState>();
    std::mutex gate_mutex;
    std::condition_variable gate_cv;
    bool release_factory = false;
    std::atomic<bool> factory_entered{ false };
    std::atomic<bool> config_finished{ false };
    NstP nst(
        [&](const std::string &) -> std::unique_ptr<NetworkTransport>
        {
            factory_entered.store(true);
            std::unique_lock lock(gate_mutex);
            gate_cv.wait(lock, [&] { return release_factory; });
            return std::make_unique<FakeTransport>(state);
        });

    std::thread endpoint_thread([&] { nst.SetConfig(ConfigKey::ENDPOINT_URL, std::string("fake://slow")); });
    const bool factory_started = WaitUntil([&] { return factory_entered.load(); });
    std::thread config_thread(
        [&]
        {
            nst.SetConfig(ConfigKey::ACTIVE, true);
            config_finished.store(true);
        });
    const bool completed_while_factory_blocked = WaitUntil([&] { return config_finished.load(); });
    {
        std::scoped_lock lock(gate_mutex);
        release_factory = true;
    }
    gate_cv.notify_one();
    endpoint_thread.join();
    config_thread.join();

    REQUIRE(factory_started);
    REQUIRE(completed_while_factory_blocked);
    REQUIRE(std::get<std::string>(nst.GetConfig(ConfigKey::ENDPOINT_URL)) == "fake://slow");
    REQUIRE(std::get<bool>(nst.GetConfig(ConfigKey::ACTIVE)));
}

TEST_CASE("Concurrent endpoint updates commit in request order", "[nst][config][worker]")
{
    auto first_state = std::make_shared<FakeTransportState>();
    auto second_state = std::make_shared<FakeTransportState>();
    std::mutex gate_mutex;
    std::condition_variable gate_cv;
    bool release_first = false;
    std::atomic<bool> first_factory_entered{ false };
    std::atomic<bool> second_started{ false };
    std::atomic<bool> second_factory_entered{ false };
    NstP nst(
        [&](const std::string &uri) -> std::unique_ptr<NetworkTransport>
        {
            if(uri == "fake://first")
            {
                first_factory_entered.store(true);
                std::unique_lock lock(gate_mutex);
                gate_cv.wait(lock, [&] { return release_first; });
            }
            else
                second_factory_entered.store(true);
            return std::make_unique<FakeTransport>(uri == "fake://first" ? first_state : second_state);
        });

    std::thread first([&] { nst.SetConfig(ConfigKey::ENDPOINT_URL, std::string("fake://first")); });
    const bool first_started = WaitUntil([&] { return first_factory_entered.load(); });
    std::thread second(
        [&]
        {
            second_started.store(true);
            nst.SetConfig(ConfigKey::ENDPOINT_URL, std::string("fake://second"));
        });
    const bool second_call_started = WaitUntil([&] { return second_started.load(); });
    const bool second_ran_before_first_completed = WaitUntil([&] { return second_factory_entered.load(); }, std::chrono::milliseconds(50));
    {
        std::scoped_lock lock(gate_mutex);
        release_first = true;
    }
    gate_cv.notify_one();
    first.join();
    second.join();

    REQUIRE(first_started);
    REQUIRE(second_call_started);
    REQUIRE_FALSE(second_ran_before_first_completed);
    REQUIRE(second_factory_entered.load());
    REQUIRE(std::get<std::string>(nst.GetConfig(ConfigKey::ENDPOINT_URL)) == "fake://second");
    nst.SetConfig(ConfigKey::ACTIVE, true);
    const uint8_t data[] = { 1 };
    nst.AddRawPayload(1, 1, data, sizeof(data));
    REQUIRE(nst.Dispatch());
    REQUIRE(first_state->successful_sends.load() == 0);
    REQUIRE(second_state->successful_sends.load() == 1);
}

TEST_CASE("ConfigValue variant types", "[nst][config]")
{
    NstTestFixture fixture;

    SECTION("ConfigValue supports all expected types")
    {
        // Test bool
        ConfigValue bool_val = true;
        REQUIRE(std::get<bool>(bool_val) == true);

        // Test int64_t
        ConfigValue int_val = static_cast<int64_t>(42);
        REQUIRE(std::get<int64_t>(int_val) == 42);

        // Test uint64_t
        ConfigValue uint_val = static_cast<uint64_t>(1024);
        REQUIRE(std::get<uint64_t>(uint_val) == 1024);

        // Test double
        ConfigValue double_val = 3.14159;
        REQUIRE(std::get<double>(double_val) == Catch::Approx(3.14159));

        // Test string
        ConfigValue string_val = std::string("test_string");
        REQUIRE(std::get<std::string>(string_val) == "test_string");

        ConfigValue policy_val = DispatchFailurePolicy::RETAIN_BUFFERED;
        REQUIRE(std::get<DispatchFailurePolicy>(policy_val) == DispatchFailurePolicy::RETAIN_BUFFERED);
    }
}

TEST_CASE("Auto-dispatch configuration defaults and validation", "[nst][config][auto-dispatch]")
{
    NstTestFixture fixture(use_fake_transport);

    REQUIRE_FALSE(std::get<bool>(fixture.nst->GetConfig(ConfigKey::MANIFEST_AUTO_SEND)));
    REQUIRE(std::get<uint64_t>(fixture.nst->GetConfig(ConfigKey::MANIFEST_INTERVAL_MS)) == 5000);
    REQUIRE_FALSE(std::get<bool>(fixture.nst->GetConfig(ConfigKey::TELEMETRY_AUTO_SEND)));
    REQUIRE(std::get<uint64_t>(fixture.nst->GetConfig(ConfigKey::TELEMETRY_INTERVAL_MS)) == 1000);
    REQUIRE(std::get<DispatchFailurePolicy>(fixture.nst->GetConfig(ConfigKey::DISPATCH_FAILURE_POLICY)) == DispatchFailurePolicy::DISCARD_BUFFERED);

    REQUIRE_THROWS(fixture.nst->SetConfig(ConfigKey::MANIFEST_INTERVAL_MS, 0ULL));
    REQUIRE_THROWS(fixture.nst->SetConfig(ConfigKey::TELEMETRY_INTERVAL_MS, 0ULL));
    fixture.nst->SetConfig(ConfigKey::TELEMETRY_INTERVAL_MS, 250ULL);
    fixture.nst->SetConfig(ConfigKey::TELEMETRY_AUTO_SEND, true);
    fixture.nst->SetConfig(ConfigKey::DISPATCH_FAILURE_POLICY, DispatchFailurePolicy::RETAIN_BUFFERED);
    REQUIRE(std::get<uint64_t>(fixture.nst->GetConfig(ConfigKey::TELEMETRY_INTERVAL_MS)) == 250);
    REQUIRE(std::get<bool>(fixture.nst->GetConfig(ConfigKey::TELEMETRY_AUTO_SEND)));
    REQUIRE(std::get<DispatchFailurePolicy>(fixture.nst->GetConfig(ConfigKey::DISPATCH_FAILURE_POLICY)) == DispatchFailurePolicy::RETAIN_BUFFERED);
    REQUIRE_THROWS(fixture.nst->SetConfig(ConfigKey::DISPATCH_FAILURE_POLICY, static_cast<DispatchFailurePolicy>(99)));
}

// ============================================================================
// Reading Management Tests
// ============================================================================

TEST_CASE("Reading - Acquire and release management", "[nst][reading]")
{
    NstTestFixture fixture;

    SECTION("Acquire and release reading with different precisions")
    {
        // Test INT16 precision
        int32_t sensor_id = 0x0001;
        Reading *reading = fixture.device->AcquireReading(sensor_id, Nst::Precision::INT16);
        REQUIRE(reading != nullptr);
        fixture.device->ReleaseReading(reading);

        // Test FLOAT32 precision
        sensor_id = 0x0002;
        reading = fixture.device->AcquireReading(sensor_id, Nst::Precision::FLOAT32);
        REQUIRE(reading != nullptr);
        fixture.device->ReleaseReading(reading);

        // Test FLOAT64 precision
        sensor_id = 0x0003;
        reading = fixture.device->AcquireReading(sensor_id, Nst::Precision::FLOAT64);
        REQUIRE(reading != nullptr);
        fixture.device->ReleaseReading(reading);
    }

    SECTION("Acquire same reading twice returns same instance")
    {
        int32_t sensor_id = 0x0002;
        Reading *reading1 = fixture.device->AcquireReading(sensor_id, Nst::Precision::FLOAT32);
        Reading *reading2 = fixture.device->AcquireReading(sensor_id, Nst::Precision::FLOAT32);

        REQUIRE(reading1 == reading2);
        fixture.device->ReleaseReading(reading1);
    }

    SECTION("Different sensor IDs create different readings")
    {
        Reading *reading1 = fixture.device->AcquireReading(0x0004, Nst::Precision::FLOAT32);
        Reading *reading2 = fixture.device->AcquireReading(0x0005, Nst::Precision::FLOAT32);

        REQUIRE(reading1 != reading2);

        fixture.device->ReleaseReading(reading1);
        fixture.device->ReleaseReading(reading2);
    }
}

// ============================================================================
// Reading Value Tests
// ============================================================================

TEST_CASE("Reading - Adding values with different precisions", "[nst][reading][values]")
{
    NstTestFixture fixture;
    fixture.nst->SetConfig(ConfigKey::ENDPOINT_URL, std::string("udp://localhost:" + std::to_string(port)));

    SECTION("Add INT16 values")
    {
        Reading *reading = fixture.device->AcquireReading(0x0006, Nst::Precision::INT16);

        // Add some values
        reading->AddValue(static_cast<int16_t>(25));
        reading->AddValue(static_cast<int16_t>(30));
        reading->AddValue(static_cast<int16_t>(-10));

        fixture.device->ReleaseReading(reading);
    }

    SECTION("Add FLOAT32 values")
    {
        Reading *reading = fixture.device->AcquireReading(0x0007, Nst::Precision::FLOAT32);

        // Add some values
        reading->AddValue(123.45f);
        reading->AddValue(678.90f);
        reading->AddValue(0.001f);

        fixture.device->ReleaseReading(reading);
    }

    SECTION("Add FLOAT64 values")
    {
        Reading *reading = fixture.device->AcquireReading(0x0008, Nst::Precision::FLOAT64);

        // Add some values
        reading->AddValue(3.141592653589793);
        reading->AddValue(2.718281828459045);
        reading->AddValue(1.414213562373095);

        fixture.device->ReleaseReading(reading);
    }
}

TEST_CASE("Reading - Error conditions", "[nst][reading][error]")
{
    NstTestFixture fixture;

    SECTION("AddValue without configured endpoint throws exception")
    {
        // Don't configure endpoint URL - transport should be null
        Reading *reading = fixture.device->AcquireReading(0x0007, Nst::Precision::FLOAT32);

        // Adding a value should throw an exception because transport is not initialized
        REQUIRE_THROWS(reading->AddValue(25.5f));

        fixture.device->ReleaseReading(reading);
    }

    SECTION("AddValue with incompatible type throws exception")
    {
        // Configure endpoint so transport is initialized
        fixture.nst->SetConfig(ConfigKey::ENDPOINT_URL, std::string("udp://localhost:" + std::to_string(port)));

        // Create INT16 reading but try to add float value
        Reading *int16_reading = fixture.device->AcquireReading(0x0006, Nst::Precision::INT16);
        REQUIRE_THROWS(int16_reading->AddValue(25.5f)); // float to INT16 reading
        fixture.device->ReleaseReading(int16_reading);

        // Create FLOAT32 reading but try to add int16 value
        Reading *float32_reading = fixture.device->AcquireReading(0x0007, Nst::Precision::FLOAT32);
        REQUIRE_THROWS(float32_reading->AddValue(static_cast<int16_t>(25))); // int16 to FLOAT32 reading
        fixture.device->ReleaseReading(float32_reading);

        // Create FLOAT64 reading but try to add int16 value
        Reading *float64_reading = fixture.device->AcquireReading(0x0008, Nst::Precision::FLOAT64);
        REQUIRE_THROWS(float64_reading->AddValue(static_cast<int16_t>(25))); // int16 to FLOAT64 reading
        fixture.device->ReleaseReading(float64_reading);
    }
}

// ============================================================================
// WindowReading Tests
// ============================================================================

TEST_CASE("Reading - WindowReading functionality", "[nst][reading][window]")
{
    NstTestFixture fixture;
    fixture.nst->SetConfig(ConfigKey::ENDPOINT_URL, std::string("udp://localhost:" + std::to_string(port)));

    SECTION("Add single window reading")
    {
        Reading *reading = fixture.device->AcquireReading(0x0007, Nst::Precision::FLOAT32);

        WindowReading window;
        window.start_ms = 1000;
        window.end_ms = 2000;
        window.nsamples = 100;
        window.min = -5.0;
        window.max = 35.0;
        window.average = 22.5;

        // Should not throw
        reading->AddWindowReading(window);

        fixture.device->ReleaseReading(reading);
    }

    SECTION("Add multiple window readings")
    {
        Reading *reading = fixture.device->AcquireReading(0x0007, Nst::Precision::FLOAT32);

        WindowReading window1;
        window1.start_ms = 1000;
        window1.end_ms = 2000;
        window1.nsamples = 100;
        window1.min = -5.0;
        window1.max = 35.0;
        window1.average = 22.5;

        WindowReading window2;
        window2.start_ms = 2000;
        window2.end_ms = 3000;
        window2.nsamples = 100;
        window2.min = -5.0;
        window2.max = 35.0;
        window2.average = 22.5;

        // Should not throw
        reading->AddWindowReading(window1);
        reading->AddWindowReading(window2);

        fixture.device->ReleaseReading(reading);
    }
}

// ============================================================================
// Raw Payload Tests
// ============================================================================

TEST_CASE("Nst - Raw payload functionality", "[nst][payload]")
{
    NstTestFixture fixture;
    fixture.nst->SetConfig(ConfigKey::ENDPOINT_URL, std::string("udp://localhost:" + std::to_string(port)));

    SECTION("Add valid raw payload")
    {
        uint32_t iana_id = 12345;
        uint32_t payload_type_id = 67890;
        const size_t data_size = 5;
        auto data = std::make_unique<uint8_t[]>(data_size);
        std::vector<uint8_t> data_vector = { 0x01, 0x02, 0x03, 0x04, 0x05 };
        memcpy(data.get(), data_vector.data(), data_size);

        // Should not throw
        fixture.nst->AddRawPayload(iana_id, payload_type_id, data.get(), static_cast<uint16_t>(data_size));
    }

    SECTION("Add multiple raw payloads")
    {
        const size_t data1_size = 2;
        auto data1 = std::make_unique<uint8_t[]>(data1_size);
        std::vector<uint8_t> data1_vector = { 0xAA, 0xBB };
        memcpy(data1.get(), data1_vector.data(), data1_size);
        const size_t data2_size = 3;
        auto data2 = std::make_unique<uint8_t[]>(data2_size);
        std::vector<uint8_t> data2_vector = { 0xCC, 0xDD, 0xEE };
        memcpy(data2.get(), data2_vector.data(), data2_size);

        fixture.nst->AddRawPayload(1, 10, data1.get(), static_cast<uint16_t>(data1_size));
        fixture.nst->AddRawPayload(2, 20, data2.get(), static_cast<uint16_t>(data2_size));
    }

    SECTION("Add zero-size payload throws error")
    {
        const size_t data_size = 3;
        auto data = std::make_unique<uint8_t[]>(data_size);
        std::vector<uint8_t> data_vector = { 0x01, 0x02, 0x03 };
        memcpy(data.get(), data_vector.data(), data_size);
        REQUIRE_THROWS_AS(fixture.nst->AddRawPayload(1, 1, data.get(), 0), std::runtime_error);
    }

    SECTION("Add null data throws error")
    {
        REQUIRE_THROWS_AS(fixture.nst->AddRawPayload(1, 1, nullptr, 10), std::runtime_error);
    }
}

TEST_CASE("Nst - AddRawPayload copies data for the next dispatch", "[nst][payload]")
{
    NstTestFixture fixture(use_fake_transport);
    fixture.nst->SetConfig(ConfigKey::ACTIVE, true);
    fixture.nst->SetConfig(ConfigKey::ENDPOINT_URL, std::string("fake://raw-copy"));

    uint8_t payload[4] = { 0x10, 0x20, 0x30, 0x40 };
    fixture.nst->AddRawPayload(1, 1, payload, sizeof(payload));
    memset(payload, 0xEE, sizeof(payload));

    REQUIRE(fixture.fake_transport->packets.empty());
    REQUIRE(fixture.nst->Dispatch());
    REQUIRE(fixture.fake_transport->packets.size() == 1);

    const auto &packet = fixture.fake_transport->packets[0];
    const size_t raw_payload_offset = sizeof(ContainerHeader) + sizeof(PayloadHeader);
    REQUIRE(packet.size() == raw_payload_offset + sizeof(payload));
    REQUIRE(packet[raw_payload_offset + 0] == 0x10);
    REQUIRE(packet[raw_payload_offset + 1] == 0x20);
    REQUIRE(packet[raw_payload_offset + 2] == 0x30);
    REQUIRE(packet[raw_payload_offset + 3] == 0x40);
}

// ============================================================================
// Dispatch Tests
// ============================================================================

TEST_CASE("Nst - Dispatch functionality", "[nst][dispatch]")
{
    NstTestFixture fixture;

    SECTION("Dispatch when inactive does nothing")
    {
        fixture.nst->SetConfig(ConfigKey::ACTIVE, false);

        // Returns false without endpoint
        REQUIRE(fixture.nst->Dispatch() == false);
    }

    SECTION("Dispatch when active but empty does nothing")
    {
        fixture.nst->SetConfig(ConfigKey::ACTIVE, true);
        fixture.nst->SetConfig(ConfigKey::ENDPOINT_URL, std::string("udp://localhost:" + std::to_string(port)));

        // Returns false with no data
        REQUIRE(fixture.nst->Dispatch() == false);
    }

    SECTION("Dispatch with data")
    {
        fixture.nst->SetConfig(ConfigKey::ACTIVE, true);
        fixture.nst->SetConfig(ConfigKey::ENDPOINT_URL, std::string("udp://localhost:" + std::to_string(port)));

        // Add some data
        Reading *reading = fixture.device->AcquireReading(0x0007, Nst::Precision::FLOAT32);
        reading->AddValue(25.5f);

        // Returns true if data was sent
        REQUIRE(fixture.nst->Dispatch() == true);

        fixture.device->ReleaseReading(reading);
    }
}

// ============================================================================
// Enum Tests
// ============================================================================

TEST_CASE("Enum values and ranges", "[nst][enums]")
{
    SECTION("ConfigKey enum values")
    {
        REQUIRE(static_cast<int>(ConfigKey::ACTIVE) == 0);
        REQUIRE(static_cast<int>(ConfigKey::ENDPOINT_URL) == 1);
        REQUIRE(static_cast<int>(ConfigKey::TRANSPORT_PACKET_SIZE) == 2);
        REQUIRE(static_cast<int>(ConfigKey::MANIFEST_AUTO_SEND) == 3);
        REQUIRE(static_cast<int>(ConfigKey::MANIFEST_INTERVAL_MS) == 4);
        REQUIRE(static_cast<int>(ConfigKey::TELEMETRY_AUTO_SEND) == 5);
        REQUIRE(static_cast<int>(ConfigKey::TELEMETRY_INTERVAL_MS) == 6);
        REQUIRE(static_cast<int>(ConfigKey::DISPATCH_FAILURE_POLICY) == 7);
        REQUIRE(static_cast<int>(ConfigKey::SYSTEM_UUID) == 8);
        REQUIRE(static_cast<int>(ConfigKey::ACTUATION_ENDPOINT_URL) == 9);
        REQUIRE(static_cast<int>(ConfigKey::COUNT) == 10);
    }

    SECTION("Nst Precision enum values")
    {
        REQUIRE(static_cast<int>(Nst::Precision::INT16) == 0);
        REQUIRE(static_cast<int>(Nst::Precision::UINT16) == 1);
        REQUIRE(static_cast<int>(Nst::Precision::INT32) == 2);
        REQUIRE(static_cast<int>(Nst::Precision::UINT32) == 3);
        REQUIRE(static_cast<int>(Nst::Precision::FLOAT32) == 4);
        REQUIRE(static_cast<int>(Nst::Precision::FLOAT64) == 5);
        REQUIRE(static_cast<int>(Nst::Precision::BYTE) == 6);
        REQUIRE(static_cast<int>(Nst::Precision::BOOL) == 7);
        REQUIRE(static_cast<int>(Nst::Precision::INT64) == 8);
        REQUIRE(static_cast<int>(Nst::Precision::UINT64) == 9);
        REQUIRE(static_cast<int>(Nst::Precision::COUNT) == 10);
    }

    SECTION("Dispatch failure policy enum mappings")
    {
        REQUIRE(static_cast<int>(DispatchFailurePolicy::DISCARD_BUFFERED) == NST_DISPATCH_FAILURE_DISCARD_BUFFERED);
        REQUIRE(static_cast<int>(DispatchFailurePolicy::RETAIN_BUFFERED) == NST_DISPATCH_FAILURE_RETAIN_BUFFERED);
    }
}

// ============================================================================
// Integration Tests
// ============================================================================

TEST_CASE("Nst - Complete workflow integration test", "[nst][integration]")
{
    NstTestFixture fixture;

    SECTION("Full timeseries workflow")
    {
        // Configure the system
        fixture.nst->SetConfig(ConfigKey::ACTIVE, true);
        // Use explicit IPv4 loopback to avoid intermittent localhost->IPv6 (::1) resolution mismatching the IPv4 UDP listener used by other tests.
        fixture.nst->SetConfig(ConfigKey::ENDPOINT_URL, std::string("udp://127.0.0.1:" + std::to_string(port)));

        // Create multiple readings with different types
        Reading *temp_reading = fixture.device->AcquireReading(0x0009, Nst::Precision::FLOAT32);
        REQUIRE(temp_reading != nullptr);
        Reading *power_reading = fixture.device->AcquireReading(0x000A, Nst::Precision::FLOAT64);
        REQUIRE(power_reading != nullptr);
        Reading *voltage_reading = fixture.device->AcquireReading(0x000B, Nst::Precision::INT16);
        REQUIRE(voltage_reading != nullptr);

        // Add some measurement values
        temp_reading->AddValue(23.5f);
        temp_reading->AddValue(24.1f);
        temp_reading->AddValue(23.8f);

        power_reading->AddValue(150.75);
        power_reading->AddValue(148.32);

        voltage_reading->AddValue(static_cast<int16_t>(230));
        voltage_reading->AddValue(static_cast<int16_t>(232));

        // Add window reading to one sensor
        WindowReading window;
        window.start_ms = 1000000;
        window.end_ms = 1001000;
        window.nsamples = 1000;
        window.min = 22.0;
        window.max = 25.0;
        window.average = 23.8;
        temp_reading->AddWindowReading(window);

        // Capture a point-in-time snapshot across multiple sensors; emitted in the same timeseries payload
        Snapshot *snapshot = fixture.device->AcquireSnapshot();
        snapshot->AddValue(0x0009, 24.0f);
        snapshot->AddValue(0x000A, 149.5);
        snapshot->AddValue(0x000B, static_cast<int16_t>(231));

        // Add raw payload
        uint32_t iana_id = 12345;
        uint32_t payload_type_id = 67890;
        const size_t data_size = 6;
        auto custom_data = std::make_unique<uint8_t[]>(data_size);
        std::vector<uint8_t> custom_data_vector = { 0xDE, 0xAD, 0xBE, 0xEF, 0xCA, 0xFE };
        memcpy(custom_data.get(), custom_data_vector.data(), data_size);
        fixture.nst->AddRawPayload(iana_id, payload_type_id, custom_data.get(), static_cast<uint16_t>(data_size));

        // Dispatch
        REQUIRE(fixture.nst->Dispatch() == true);

        // Clean up
        fixture.device->ReleaseReading(temp_reading);
        fixture.device->ReleaseReading(power_reading);
        fixture.device->ReleaseReading(voltage_reading);
        fixture.device->ReleaseSnapshot(snapshot);
    }
}

void udp_listener(int port, std::vector<uint8_t> &data, std::mutex &mtx, std::condition_variable &cv, bool &ready, std::string &error)
{
    int sockfd;
    char buffer[1024];
    struct sockaddr_in server_addr, client_addr;
    // Reset error string
    error = "";
    // Create a socket
    if((sockfd = socket(AF_INET, SOCK_DGRAM, 0)) < 0)
    {
        error = "UDP Listener: socket creation failed";
        return;
    }
    // Set socket timeout to 2 seconds, just in case the test hangs
    struct timeval timeout;
    timeout.tv_sec = 2;
    timeout.tv_usec = 0;
    if(setsockopt(sockfd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout)) < 0)
    {
        close(sockfd);
        error = "UDP Listener: setsockopt failed";
        return;
    }
    // Set up server address
    memset(&server_addr, 0, sizeof(server_addr));
    memset(&client_addr, 0, sizeof(client_addr));
    server_addr.sin_family = AF_INET;
    server_addr.sin_port = htons(port);
    server_addr.sin_addr.s_addr = INADDR_ANY;
    // Bind the socket
    if(bind(sockfd, (const struct sockaddr *)&server_addr, sizeof(server_addr)) < 0)
    {
        close(sockfd);
        error = "UDP Listener: bind failed";
        return;
    }
    // Signal that the listener is ready
    {
        std::scoped_lock lock(mtx);
        ready = true;
    }
    cv.notify_one();
    // Receive data
    socklen_t addrlen = sizeof(client_addr);
    int retries = 0;
    int n;
    do
    {
        n = recvfrom(sockfd, buffer, sizeof(buffer), 0, (struct sockaddr *)&client_addr, &addrlen);
        retries++;
    } while(n < 0 && retries < 10);
    // Copy data to the output vector
    if(n > 0)
    {
        data.assign(buffer, buffer + n);
    }
    else if(n < 0)
    {
        error = "UDP Listener: recvfrom failed: error(" + std::to_string(errno) + ") - " + std::string(strerror(errno));
        return;
    }
    else
    {
        error = "UDP Listener: recvfrom zero length packet";
        return;
    }
    // Close the socket
    close(sockfd);
}

struct TimeseriesCapture
{
    std::vector<uint8_t> packet;
    uint64_t before_add_ms = 0;
    uint64_t after_add_ms = 0;
};

static TimeseriesCapture capture_timeseries_packet(Nst *nst, Device *device, FakeTransportState &transport, Nst::Precision precision)
{
    transport.packets.clear();
    Reading *reading = device->AcquireReading(0x000C, precision);

    const uint64_t before_add_ms = get_current_timestamp_ms();
    if(precision == Nst::Precision::INT16)
    {
        reading->AddValue(static_cast<int16_t>(10));
        reading->AddValue(static_cast<int16_t>(20));
        reading->AddValue(static_cast<int16_t>(30));
    }
    else if(precision == Nst::Precision::FLOAT32)
    {
        reading->AddValue(1.5f);
        reading->AddValue(2.5f);
        reading->AddValue(3.5f);
    }
    else
    {
        reading->AddValue(1.25);
        reading->AddValue(2.25);
        reading->AddValue(3.25);
    }
    const uint64_t after_add_ms = get_current_timestamp_ms();

    nst->Dispatch();
    device->ReleaseReading(reading);

    REQUIRE(transport.packets.size() == 1);

    return TimeseriesCapture{ transport.packets[0], before_add_ms, after_add_ms };
}

struct PayloadView
{
    PayloadHeader header;
    const uint8_t *data;
};

static std::vector<PayloadView> parse_payloads(const std::vector<uint8_t> &packet)
{
    REQUIRE(packet.size() >= sizeof(ContainerHeader));
    std::vector<PayloadView> payloads;
    size_t offset = sizeof(ContainerHeader);
    while(offset < packet.size())
    {
        REQUIRE(packet.size() - offset >= sizeof(PayloadHeader));
        PayloadHeader header{};
        memcpy(&header, packet.data() + offset, sizeof(header));
        offset += sizeof(header);
        REQUIRE(packet.size() - offset >= header.payload_size);
        payloads.push_back(PayloadView{ header, packet.data() + offset });
        offset += header.payload_size;
    }
    REQUIRE(offset == packet.size());
    return payloads;
}

static const nst::protocol::Timeseries *parse_timeseries_payload(const std::vector<uint8_t> &packet)
{
    const auto payloads = parse_payloads(packet);
    REQUIRE(payloads.size() == 1);
    REQUIRE(payloads[0].header.iana_id == IANA_OCP_ID);
    REQUIRE(payloads[0].header.payload_type_id == PAYLOAD_TYPE_TIMESERIES_V1);

    flatbuffers::Verifier verifier(payloads[0].data, payloads[0].header.payload_size);
    REQUIRE(verifier.VerifyBuffer<nst::protocol::Timeseries>(nullptr));
    const auto *timeseries = flatbuffers::GetRoot<nst::protocol::Timeseries>(payloads[0].data);
    REQUIRE(timeseries->device_uuidv8() != nullptr);
    return timeseries;
}

static const nst::protocol::SensorManifest *parse_sensor_manifest_payload(const std::vector<uint8_t> &packet)
{
    const size_t header_size = sizeof(ContainerHeader) + sizeof(PayloadHeader);
    REQUIRE(packet.size() >= header_size);
    return flatbuffers::GetRoot<nst::protocol::SensorManifest>(packet.data() + header_size);
}

TEST_CASE("Telemetry worker uses first-data deadlines and stays idle without data", "[nst][worker][auto-dispatch]")
{
    NstTestFixture fixture(use_fake_transport);
    fixture.nst->SetConfig(ConfigKey::ACTIVE, true);
    fixture.nst->SetConfig(ConfigKey::ENDPOINT_URL, std::string("fake://telemetry-deadline"));
    fixture.nst->SetConfig(ConfigKey::TELEMETRY_INTERVAL_MS, 40ULL);
    fixture.nst->SetConfig(ConfigKey::TELEMETRY_AUTO_SEND, true);

    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    REQUIRE(fixture.fake_transport->successful_sends.load() == 0);

    Reading *reading = fixture.device->AcquireReading(1, Nst::Precision::INT32);
    reading->AddValue(static_cast<int32_t>(1));
    const auto first_deadline = NstUnitTest::TelemetryDeadline(fixture.nst);
    REQUIRE(first_deadline.has_value());
    reading->AddValue(static_cast<int32_t>(2));
    REQUIRE(NstUnitTest::TelemetryDeadline(fixture.nst) == first_deadline);

    REQUIRE(WaitUntil([&] { return fixture.fake_transport->successful_sends.load() == 1; }));
    fixture.nst->SetConfig(ConfigKey::TELEMETRY_AUTO_SEND, false);
    REQUIRE_FALSE(NstUnitTest::TelemetryDeadline(fixture.nst).has_value());
    REQUIRE_FALSE(fixture.nst->Dispatch());
    fixture.device->ReleaseReading(reading);
}


TEST_CASE("Telemetry deadlines reset on eligibility and interval changes", "[nst][worker][auto-dispatch]")
{
    NstTestFixture fixture(use_fake_transport);
    fixture.nst->SetConfig(ConfigKey::ENDPOINT_URL, std::string("fake://telemetry-suspension"));
    Reading *reading = fixture.device->AcquireReading(2, Nst::Precision::INT32);
    reading->AddValue(static_cast<int32_t>(1));

    fixture.nst->SetConfig(ConfigKey::TELEMETRY_INTERVAL_MS, 200ULL);
    fixture.nst->SetConfig(ConfigKey::TELEMETRY_AUTO_SEND, true);
    REQUIRE_FALSE(NstUnitTest::TelemetryDeadline(fixture.nst).has_value());
    fixture.nst->SetConfig(ConfigKey::ACTIVE, true);
    const auto active_deadline = NstUnitTest::TelemetryDeadline(fixture.nst);
    REQUIRE(active_deadline.has_value());

    fixture.nst->SetConfig(ConfigKey::TELEMETRY_INTERVAL_MS, 400ULL);
    const auto changed_deadline = NstUnitTest::TelemetryDeadline(fixture.nst);
    REQUIRE(changed_deadline.has_value());
    REQUIRE(*changed_deadline > *active_deadline);

    fixture.nst->SetConfig(ConfigKey::ACTIVE, false);
    REQUIRE_FALSE(NstUnitTest::TelemetryDeadline(fixture.nst).has_value());
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    REQUIRE(fixture.fake_transport->successful_sends.load() == 0);
    fixture.nst->SetConfig(ConfigKey::ACTIVE, true);
    REQUIRE(NstUnitTest::TelemetryDeadline(fixture.nst).has_value());

    fixture.nst->SetConfig(ConfigKey::TELEMETRY_AUTO_SEND, false);
    REQUIRE_FALSE(NstUnitTest::TelemetryDeadline(fixture.nst).has_value());
    fixture.nst->SetConfig(ConfigKey::TELEMETRY_AUTO_SEND, true);
    REQUIRE(NstUnitTest::TelemetryDeadline(fixture.nst).has_value());
    fixture.nst->SetConfig(ConfigKey::TELEMETRY_AUTO_SEND, false);
    REQUIRE(fixture.nst->Dispatch());
    fixture.device->ReleaseReading(reading);
}

TEST_CASE("Telemetry deadline is suspended without a transport", "[nst][worker][auto-dispatch]")
{
    auto state = std::make_shared<FakeTransportState>();
    NstP::TransportFactory factory = [state](const std::string &uri) -> std::unique_ptr<NetworkTransport>
    {
        state->endpoint_url = uri;
        if(uri == "fake://none")
            return nullptr;
        return std::make_unique<FakeTransport>(state);
    };
    auto owned = MakeOwnedNst(std::make_unique<NstP>(std::move(factory)));
    owned->SetConfig(ConfigKey::ACTIVE, true);
    owned->SetConfig(ConfigKey::ENDPOINT_URL, std::string("fake://configured"));
    owned->SetConfig(ConfigKey::TELEMETRY_INTERVAL_MS, 200ULL);
    owned->SetConfig(ConfigKey::TELEMETRY_AUTO_SEND, true);
    Device *device = owned->AddDevice(kTestDeviceIanaId, kTestDeviceSchemaId, kTestDeviceId);
    Reading *reading = device->AcquireReading(1, Nst::Precision::INT32);
    reading->AddValue(static_cast<int32_t>(1));
    REQUIRE(NstUnitTest::TelemetryDeadline(owned.get()).has_value());

    owned->SetConfig(ConfigKey::DISPATCH_FAILURE_POLICY, DispatchFailurePolicy::RETAIN_BUFFERED);
    owned->SetConfig(ConfigKey::ENDPOINT_URL, std::string("fake://none"));
    REQUIRE_FALSE(NstUnitTest::TelemetryDeadline(owned.get()).has_value());
    REQUIRE_FALSE(owned->Dispatch());
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    REQUIRE(state->successful_sends.load() == 0);

    owned->SetConfig(ConfigKey::ENDPOINT_URL, std::string("fake://restored"));
    REQUIRE(NstUnitTest::TelemetryDeadline(owned.get()).has_value());
    owned->SetConfig(ConfigKey::TELEMETRY_AUTO_SEND, false);
    REQUIRE(owned->Dispatch());
    device->ReleaseReading(reading);
}

TEST_CASE("Worker sends manifest before telemetry when both are due", "[nst][worker][manifest][auto-dispatch]")
{
    NstTestFixture fixture(use_fake_transport);
    fixture.nst->SetConfig(ConfigKey::ACTIVE, true);
    fixture.nst->SetConfig(ConfigKey::ENDPOINT_URL, std::string("fake://worker-order"));
    fixture.nst->SetConfig(ConfigKey::MANIFEST_INTERVAL_MS, 10000ULL);
    fixture.nst->SetConfig(ConfigKey::TELEMETRY_INTERVAL_MS, 10000ULL);
    fixture.nst->SetConfig(ConfigKey::MANIFEST_AUTO_SEND, true);
    fixture.nst->SetConfig(ConfigKey::TELEMETRY_AUTO_SEND, true);

    SensorInfo sensor;
    sensor.sensor_id = 1;
    sensor.unit = PLDMSensorUnits::Watts;
    fixture.device->AddSensor(std::move(sensor));
    Reading *reading = fixture.device->AcquireReading(1, Nst::Precision::INT32);
    reading->AddValue(static_cast<int32_t>(1));

    NstUnitTest::MakeBothDeadlinesDue(fixture.nst);
    REQUIRE(WaitUntil([&] { return fixture.fake_transport->successful_sends.load() == 2; }));
    fixture.nst->SetConfig(ConfigKey::MANIFEST_AUTO_SEND, false);
    fixture.nst->SetConfig(ConfigKey::TELEMETRY_AUTO_SEND, false);

    REQUIRE(parse_payloads(fixture.fake_transport->packets[0])[0].header.payload_type_id == PAYLOAD_TYPE_SENSOR_MANIFEST_V1);
    REQUIRE(parse_payloads(fixture.fake_transport->packets[1])[0].header.payload_type_id == PAYLOAD_TYPE_TIMESERIES_V1);
#ifdef NST_ENABLE_STATISTICS
    CHECK(fixture.nst->GetStatisticsCounter(NST_STATISTICS_PACKETS_SENT) == 2);
    CHECK(fixture.nst->GetStatisticsCounter(NST_STATISTICS_BYTES_SENT) == fixture.fake_transport->packets[0].size() + fixture.fake_transport->packets[1].size());
#endif
    fixture.device->ReleaseReading(reading);
}

TEST_CASE("Worker shutdown does not wait for pending telemetry or flush it", "[nst][worker][shutdown]")
{
    auto state = std::make_shared<FakeTransportState>();
    const auto start = std::chrono::steady_clock::now();
    {
        auto owned = MakeOwnedNst(std::make_unique<NstP>(MakeFakeTransportFactory(state)));
        owned->SetConfig(ConfigKey::ACTIVE, true);
        owned->SetConfig(ConfigKey::ENDPOINT_URL, std::string("fake://shutdown"));
        owned->SetConfig(ConfigKey::TELEMETRY_INTERVAL_MS, 10000ULL);
        owned->SetConfig(ConfigKey::TELEMETRY_AUTO_SEND, true);
        Device *device = owned->AddDevice(kTestDeviceIanaId, kTestDeviceSchemaId, kTestDeviceId);
        Reading *reading = device->AcquireReading(1, Nst::Precision::INT32);
        reading->AddValue(static_cast<int32_t>(1));
    }
    REQUIRE(std::chrono::steady_clock::now() - start < std::chrono::seconds(1));
    REQUIRE(state->successful_sends.load() == 0);
}

TEST_CASE("Dispatch failure policies control direct and automatic retries", "[nst][dispatch][failure-policy][auto-dispatch]")
{
    SECTION("inactive dispatch applies the policy")
    {
        NstTestFixture discard_fixture(use_fake_transport);
        discard_fixture.nst->SetConfig(ConfigKey::ACTIVE, true);
        discard_fixture.nst->SetConfig(ConfigKey::ENDPOINT_URL, std::string("fake://inactive-discard"));
        Reading *discard_reading = discard_fixture.device->AcquireReading(1, Nst::Precision::INT32);
        discard_reading->AddValue(static_cast<int32_t>(1));
        discard_fixture.nst->SetConfig(ConfigKey::ACTIVE, false);
        REQUIRE_FALSE(discard_fixture.nst->Dispatch());
        discard_fixture.nst->SetConfig(ConfigKey::ACTIVE, true);
        REQUIRE_FALSE(discard_fixture.nst->Dispatch());
        discard_fixture.device->ReleaseReading(discard_reading);

        NstTestFixture retain_fixture(use_fake_transport);
        retain_fixture.nst->SetConfig(ConfigKey::ACTIVE, true);
        retain_fixture.nst->SetConfig(ConfigKey::ENDPOINT_URL, std::string("fake://inactive-retain"));
        retain_fixture.nst->SetConfig(ConfigKey::DISPATCH_FAILURE_POLICY, DispatchFailurePolicy::RETAIN_BUFFERED);
        Reading *retain_reading = retain_fixture.device->AcquireReading(1, Nst::Precision::INT32);
        retain_reading->AddValue(static_cast<int32_t>(1));
        retain_fixture.nst->SetConfig(ConfigKey::ACTIVE, false);
        REQUIRE_FALSE(retain_fixture.nst->Dispatch());
        retain_fixture.nst->SetConfig(ConfigKey::ACTIVE, true);
        REQUIRE(retain_fixture.nst->Dispatch());
        retain_fixture.device->ReleaseReading(retain_reading);
    }

    SECTION("direct discard clears the batch")
    {
        NstTestFixture fixture(use_fake_transport);
        fixture.nst->SetConfig(ConfigKey::ACTIVE, true);
        fixture.nst->SetConfig(ConfigKey::ENDPOINT_URL, std::string("fake://direct-discard"));
        Reading *reading = fixture.device->AcquireReading(1, Nst::Precision::INT32);
        reading->AddValue(static_cast<int32_t>(1));
        fixture.fake_transport->send_exception = std::make_exception_ptr(std::runtime_error("send failed"));
        REQUIRE_FALSE(fixture.nst->Dispatch());
        fixture.fake_transport->send_exception = nullptr;
        REQUIRE_FALSE(fixture.nst->Dispatch());
        fixture.device->ReleaseReading(reading);
    }

    SECTION("direct retain preserves the batch")
    {
        NstTestFixture fixture(use_fake_transport);
        fixture.nst->SetConfig(ConfigKey::ACTIVE, true);
        fixture.nst->SetConfig(ConfigKey::ENDPOINT_URL, std::string("fake://direct-retain"));
        fixture.nst->SetConfig(ConfigKey::DISPATCH_FAILURE_POLICY, DispatchFailurePolicy::RETAIN_BUFFERED);
        Reading *reading = fixture.device->AcquireReading(1, Nst::Precision::INT32);
        reading->AddValue(static_cast<int32_t>(1));
        fixture.fake_transport->send_exception = std::make_exception_ptr(std::runtime_error("send failed"));
        REQUIRE_FALSE(fixture.nst->Dispatch());
        fixture.fake_transport->send_exception = nullptr;
        REQUIRE(fixture.nst->Dispatch());
        fixture.device->ReleaseReading(reading);
    }

    SECTION("automatic discard waits for new telemetry")
    {
        NstTestFixture fixture(use_fake_transport);
        fixture.nst->SetConfig(ConfigKey::ACTIVE, true);
        fixture.nst->SetConfig(ConfigKey::ENDPOINT_URL, std::string("fake://automatic-discard"));
        fixture.nst->SetConfig(ConfigKey::TELEMETRY_INTERVAL_MS, 5ULL);
        fixture.nst->SetConfig(ConfigKey::TELEMETRY_AUTO_SEND, true);
        fixture.fake_transport->send_exception = std::make_exception_ptr(std::runtime_error("send failed"));
        Reading *reading = fixture.device->AcquireReading(1, Nst::Precision::INT32);
        reading->AddValue(static_cast<int32_t>(1));
        REQUIRE(WaitUntil([&] { return fixture.fake_transport->send_attempts.load() == 1; }));
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
        fixture.nst->SetConfig(ConfigKey::TELEMETRY_AUTO_SEND, false);
        REQUIRE(fixture.fake_transport->send_attempts.load() == 1);
        fixture.fake_transport->send_exception = nullptr;
        REQUIRE_FALSE(fixture.nst->Dispatch());
        fixture.device->ReleaseReading(reading);
    }

    SECTION("automatic retain retries")
    {
        NstTestFixture fixture(use_fake_transport);
        fixture.nst->SetConfig(ConfigKey::ACTIVE, true);
        fixture.nst->SetConfig(ConfigKey::ENDPOINT_URL, std::string("fake://automatic-retain"));
        fixture.nst->SetConfig(ConfigKey::DISPATCH_FAILURE_POLICY, DispatchFailurePolicy::RETAIN_BUFFERED);
        fixture.nst->SetConfig(ConfigKey::TELEMETRY_INTERVAL_MS, 5ULL);
        fixture.nst->SetConfig(ConfigKey::TELEMETRY_AUTO_SEND, true);
        fixture.fake_transport->send_exception = std::make_exception_ptr(std::runtime_error("send failed"));
        Reading *reading = fixture.device->AcquireReading(1, Nst::Precision::INT32);
        reading->AddValue(static_cast<int32_t>(1));
        REQUIRE(WaitUntil([&] { return fixture.fake_transport->send_attempts.load() >= 2; }));
        fixture.nst->SetConfig(ConfigKey::TELEMETRY_AUTO_SEND, false);
        fixture.fake_transport->send_exception = nullptr;
        REQUIRE(fixture.nst->Dispatch());
        fixture.device->ReleaseReading(reading);
    }

    SECTION("worker contains unexpected telemetry send exceptions")
    {
        NstTestFixture fixture(use_fake_transport);
        fixture.nst->SetConfig(ConfigKey::ACTIVE, true);
        fixture.nst->SetConfig(ConfigKey::ENDPOINT_URL, std::string("fake://automatic-nonstd"));
        fixture.nst->SetConfig(ConfigKey::TELEMETRY_INTERVAL_MS, 5ULL);
        fixture.nst->SetConfig(ConfigKey::TELEMETRY_AUTO_SEND, true);
        fixture.fake_transport->send_exception = std::make_exception_ptr(NonStdSendFailure{});
        Reading *reading = fixture.device->AcquireReading(1, Nst::Precision::INT32);
        reading->AddValue(static_cast<int32_t>(1));
        REQUIRE(WaitUntil([&] { return fixture.fake_transport->send_attempts.load() == 1; }));
        REQUIRE(WaitUntil([&] { return !NstUnitTest::TelemetryDeadline(fixture.nst).has_value(); }));
        fixture.nst->SetConfig(ConfigKey::TELEMETRY_AUTO_SEND, false);
        fixture.fake_transport->send_exception = nullptr;
        REQUIRE_FALSE(fixture.nst->Dispatch());
        fixture.device->ReleaseReading(reading);
    }

    SECTION("construction exceptions discard or retain according to policy")
    {
        const uint8_t data[] = { 1, 2, 3, 4 };

        NstTestFixture discard_fixture(use_fake_transport);
        discard_fixture.nst->SetConfig(ConfigKey::ACTIVE, true);
        discard_fixture.nst->SetConfig(ConfigKey::ENDPOINT_URL, std::string("fake://construction-discard"));
        discard_fixture.nst->AddRawPayload(1, 1, data, sizeof(data));
        discard_fixture.nst->SetConfig(ConfigKey::TRANSPORT_PACKET_SIZE, static_cast<uint64_t>(sizeof(ContainerHeader) + sizeof(PayloadHeader)));
        REQUIRE_THROWS(discard_fixture.nst->Dispatch());
        discard_fixture.nst->SetConfig(ConfigKey::TRANSPORT_PACKET_SIZE, 4096ULL);
        REQUIRE_FALSE(discard_fixture.nst->Dispatch());

        NstTestFixture retain_fixture(use_fake_transport);
        retain_fixture.nst->SetConfig(ConfigKey::ACTIVE, true);
        retain_fixture.nst->SetConfig(ConfigKey::ENDPOINT_URL, std::string("fake://construction-retain"));
        retain_fixture.nst->SetConfig(ConfigKey::DISPATCH_FAILURE_POLICY, DispatchFailurePolicy::RETAIN_BUFFERED);
        retain_fixture.nst->AddRawPayload(1, 1, data, sizeof(data));
        retain_fixture.nst->SetConfig(ConfigKey::TRANSPORT_PACKET_SIZE, static_cast<uint64_t>(sizeof(ContainerHeader) + sizeof(PayloadHeader)));
        REQUIRE_THROWS(retain_fixture.nst->Dispatch());
        retain_fixture.nst->SetConfig(ConfigKey::TRANSPORT_PACKET_SIZE, 4096ULL);
        REQUIRE(retain_fixture.nst->Dispatch());
    }

    SECTION("worker contains construction exceptions and retries retained data")
    {
        const uint8_t data[] = { 1, 2, 3, 4 };

        NstTestFixture discard_fixture(use_fake_transport);
        discard_fixture.nst->SetConfig(ConfigKey::ACTIVE, true);
        discard_fixture.nst->SetConfig(ConfigKey::ENDPOINT_URL, std::string("fake://automatic-construction-discard"));
        discard_fixture.nst->AddRawPayload(1, 1, data, sizeof(data));
        discard_fixture.nst->SetConfig(ConfigKey::TRANSPORT_PACKET_SIZE, static_cast<uint64_t>(sizeof(ContainerHeader) + sizeof(PayloadHeader)));
        discard_fixture.nst->SetConfig(ConfigKey::TELEMETRY_INTERVAL_MS, 5ULL);
        discard_fixture.nst->SetConfig(ConfigKey::TELEMETRY_AUTO_SEND, true);
        REQUIRE(WaitUntil([&] { return !NstUnitTest::TelemetryDeadline(discard_fixture.nst).has_value(); }));
        discard_fixture.nst->SetConfig(ConfigKey::TELEMETRY_AUTO_SEND, false);
        discard_fixture.nst->SetConfig(ConfigKey::TRANSPORT_PACKET_SIZE, 4096ULL);
        REQUIRE_FALSE(discard_fixture.nst->Dispatch());

        NstTestFixture retain_fixture(use_fake_transport);
        retain_fixture.nst->SetConfig(ConfigKey::ACTIVE, true);
        retain_fixture.nst->SetConfig(ConfigKey::ENDPOINT_URL, std::string("fake://automatic-construction-retain"));
        retain_fixture.nst->SetConfig(ConfigKey::DISPATCH_FAILURE_POLICY, DispatchFailurePolicy::RETAIN_BUFFERED);
        retain_fixture.nst->AddRawPayload(1, 1, data, sizeof(data));
        retain_fixture.nst->SetConfig(ConfigKey::TRANSPORT_PACKET_SIZE, static_cast<uint64_t>(sizeof(ContainerHeader) + sizeof(PayloadHeader)));
        retain_fixture.nst->SetConfig(ConfigKey::TELEMETRY_INTERVAL_MS, 5ULL);
        retain_fixture.nst->SetConfig(ConfigKey::TELEMETRY_AUTO_SEND, true);
        std::this_thread::sleep_for(std::chrono::milliseconds(15));
        REQUIRE(retain_fixture.fake_transport->send_attempts.load() == 0);
        retain_fixture.nst->SetConfig(ConfigKey::TRANSPORT_PACKET_SIZE, 4096ULL);
        REQUIRE(WaitUntil([&] { return retain_fixture.fake_transport->successful_sends.load() == 1; }));
        retain_fixture.nst->SetConfig(ConfigKey::TELEMETRY_AUTO_SEND, false);
    }
}

TEST_CASE("Overflow dispatch applies failure policy transactionally", "[nst][dispatch][failure-policy][overflow]")
{
    auto prepare = [](NstTestFixture &fixture)
    {
        fixture.nst->SetConfig(ConfigKey::ACTIVE, true);
        fixture.nst->SetConfig(ConfigKey::ENDPOINT_URL, std::string("fake://overflow-policy"));
        const uint8_t first[] = { 0xAA };
        fixture.nst->AddRawPayload(1, 1, first, sizeof(first));
        fixture.nst->SetConfig(ConfigKey::TRANSPORT_PACKET_SIZE, static_cast<uint64_t>(NstUnitTest::CallBuildPacket(fixture.nst).size()));
        fixture.fake_transport->send_exception = std::make_exception_ptr(std::runtime_error("send failed"));
    };

    SECTION("discard accepts the new candidate after dropping the failed batch")
    {
        NstTestFixture fixture(use_fake_transport);
        prepare(fixture);
        const uint8_t second[] = { 0xBB };
        REQUIRE_NOTHROW(fixture.nst->AddRawPayload(2, 2, second, sizeof(second)));
        fixture.fake_transport->send_exception = nullptr;
        REQUIRE(fixture.nst->Dispatch());
        const auto payloads = parse_payloads(fixture.fake_transport->packets[0]);
        REQUIRE(payloads.size() == 1);
        REQUIRE(payloads[0].header.payload_type_id == 2);
    }

    SECTION("retain rejects the new candidate and preserves the old batch")
    {
        NstTestFixture fixture(use_fake_transport);
        prepare(fixture);
        fixture.nst->SetConfig(ConfigKey::DISPATCH_FAILURE_POLICY, DispatchFailurePolicy::RETAIN_BUFFERED);
        const uint8_t second[] = { 0xBB };
        REQUIRE_THROWS(fixture.nst->AddRawPayload(2, 2, second, sizeof(second)));
        fixture.fake_transport->send_exception = nullptr;
        REQUIRE(fixture.nst->Dispatch());
        const auto payloads = parse_payloads(fixture.fake_transport->packets[0]);
        REQUIRE(payloads.size() == 1);
        REQUIRE(payloads[0].header.payload_type_id == 1);
    }
}

TEST_CASE("Each telemetry candidate must fit by itself", "[nst][overflow][transaction]")
{
    constexpr uint64_t kHeadersOnly = sizeof(ContainerHeader) + sizeof(PayloadHeader);

    SECTION("scalar")
    {
        NstTestFixture fixture(use_fake_transport);
        fixture.nst->SetConfig(ConfigKey::ACTIVE, true);
        fixture.nst->SetConfig(ConfigKey::ENDPOINT_URL, std::string("fake://oversize-scalar"));
        fixture.nst->SetConfig(ConfigKey::TRANSPORT_PACKET_SIZE, kHeadersOnly);
        Reading *reading = fixture.device->AcquireReading(1, Nst::Precision::INT32);
        REQUIRE_THROWS(reading->AddValue(static_cast<int32_t>(1)));
        REQUIRE_FALSE(fixture.nst->Dispatch());
        fixture.device->ReleaseReading(reading);
    }

    SECTION("window")
    {
        NstTestFixture fixture(use_fake_transport);
        fixture.nst->SetConfig(ConfigKey::ACTIVE, true);
        fixture.nst->SetConfig(ConfigKey::ENDPOINT_URL, std::string("fake://oversize-window"));
        fixture.nst->SetConfig(ConfigKey::TRANSPORT_PACKET_SIZE, kHeadersOnly);
        Reading *reading = fixture.device->AcquireReading(1, Nst::Precision::INT32);
        REQUIRE_THROWS(reading->AddWindowReading(WindowReading{}));
        REQUIRE_FALSE(fixture.nst->Dispatch());
        fixture.device->ReleaseReading(reading);
    }

    SECTION("snapshot")
    {
        NstTestFixture fixture(use_fake_transport);
        fixture.nst->SetConfig(ConfigKey::ACTIVE, true);
        fixture.nst->SetConfig(ConfigKey::ENDPOINT_URL, std::string("fake://oversize-snapshot"));
        fixture.nst->SetConfig(ConfigKey::TRANSPORT_PACKET_SIZE, kHeadersOnly);
        Snapshot *snapshot = fixture.device->AcquireSnapshot();
        REQUIRE_THROWS(snapshot->AddValue(1, static_cast<int32_t>(1)));
        REQUIRE_FALSE(fixture.nst->Dispatch());
        fixture.device->ReleaseSnapshot(snapshot);
    }

    SECTION("raw payload")
    {
        NstTestFixture fixture(use_fake_transport);
        fixture.nst->SetConfig(ConfigKey::ACTIVE, true);
        fixture.nst->SetConfig(ConfigKey::ENDPOINT_URL, std::string("fake://oversize-raw"));
        fixture.nst->SetConfig(ConfigKey::TRANSPORT_PACKET_SIZE, kHeadersOnly);
        const uint8_t data[] = { 1 };
        REQUIRE_THROWS(fixture.nst->AddRawPayload(1, 1, data, sizeof(data)));
        REQUIRE_FALSE(fixture.nst->Dispatch());
    }
}

TEST_CASE("Retain policy reports an oversized first payload", "[nst][overflow][failure-policy]")
{
    NstTestFixture fixture(use_fake_transport);
    fixture.nst->SetConfig(ConfigKey::ACTIVE, true);
    fixture.nst->SetConfig(ConfigKey::ENDPOINT_URL, std::string("fake://oversize-retain"));
    fixture.nst->SetConfig(ConfigKey::DISPATCH_FAILURE_POLICY, DispatchFailurePolicy::RETAIN_BUFFERED);
    fixture.nst->SetConfig(ConfigKey::TRANSPORT_PACKET_SIZE, static_cast<uint64_t>(sizeof(ContainerHeader) + sizeof(PayloadHeader)));
    const uint8_t data[] = { 1 };
    REQUIRE_THROWS_WITH(fixture.nst->AddRawPayload(1, 1, data, sizeof(data)), Catch::Matchers::ContainsSubstring("raw payload cannot fit in one packet"));
    REQUIRE(fixture.fake_transport->send_attempts.load() == 0);
    REQUIRE_FALSE(fixture.nst->Dispatch());
}

TEST_CASE("Window and snapshot overflow flushes preserve the candidate", "[nst][overflow][transaction]")
{
    SECTION("window")
    {
        NstTestFixture fixture(use_fake_transport);
        fixture.nst->SetConfig(ConfigKey::ACTIVE, true);
        fixture.nst->SetConfig(ConfigKey::ENDPOINT_URL, std::string("fake://window-overflow"));
        Reading *reading = fixture.device->AcquireReading(1, Nst::Precision::INT32);
        reading->AddWindowReading(WindowReading{ .start_ms = 1, .end_ms = 2, .nsamples = 1, .min = 1, .max = 1, .average = 1 });
        fixture.nst->SetConfig(ConfigKey::TRANSPORT_PACKET_SIZE, static_cast<uint64_t>(NstUnitTest::CallBuildPacket(fixture.nst).size()));
        reading->AddWindowReading(WindowReading{ .start_ms = 3, .end_ms = 4, .nsamples = 1, .min = 2, .max = 2, .average = 2 });
        REQUIRE(fixture.fake_transport->successful_sends.load() == 1);
        REQUIRE(fixture.nst->Dispatch());
        REQUIRE(fixture.fake_transport->successful_sends.load() == 2);
        fixture.device->ReleaseReading(reading);
    }

    SECTION("snapshot")
    {
        NstTestFixture fixture(use_fake_transport);
        fixture.nst->SetConfig(ConfigKey::ACTIVE, true);
        fixture.nst->SetConfig(ConfigKey::ENDPOINT_URL, std::string("fake://snapshot-overflow"));
        Snapshot *snapshot = fixture.device->AcquireSnapshot();
        snapshot->AddValue(1, static_cast<int32_t>(1));
        fixture.nst->SetConfig(ConfigKey::TRANSPORT_PACKET_SIZE, static_cast<uint64_t>(NstUnitTest::CallBuildPacket(fixture.nst).size()));
        snapshot->AddValue(2, static_cast<int32_t>(2));
        REQUIRE(fixture.fake_transport->successful_sends.load() == 1);
        REQUIRE(fixture.nst->Dispatch());
        REQUIRE(fixture.fake_transport->successful_sends.load() == 2);
        fixture.device->ReleaseSnapshot(snapshot);
    }
}

TEST_CASE("Manual and automatic sends are serialized", "[nst][worker][concurrency]")
{
    NstTestFixture fixture(use_fake_transport);
    fixture.fake_transport->send_delay = std::chrono::milliseconds(30);
    fixture.nst->SetConfig(ConfigKey::ACTIVE, true);
    fixture.nst->SetConfig(ConfigKey::ENDPOINT_URL, std::string("fake://serialized-send"));
    fixture.nst->SetConfig(ConfigKey::TELEMETRY_INTERVAL_MS, 1ULL);
    fixture.nst->SetConfig(ConfigKey::TELEMETRY_AUTO_SEND, true);
    Reading *reading = fixture.device->AcquireReading(1, Nst::Precision::INT32);
    reading->AddValue(static_cast<int32_t>(1));
    REQUIRE(WaitUntil([&] { return fixture.fake_transport->sends_in_progress.load() == 1; }));

    bool manual_result = true;
    std::thread manual([&] { manual_result = fixture.nst->Dispatch(); });
    manual.join();
    fixture.nst->SetConfig(ConfigKey::TELEMETRY_AUTO_SEND, false);
    REQUIRE_FALSE(manual_result);
    REQUIRE(fixture.fake_transport->maximum_concurrent_sends.load() == 1);
    fixture.device->ReleaseReading(reading);
}

TEST_CASE("Concurrent telemetry producers do not race dispatch or clearing", "[nst][worker][concurrency]")
{
    constexpr int kThreads = 4;
    constexpr int kValuesPerThread = 25;
    NstTestFixture fixture(use_fake_transport, 65535);
    fixture.nst->SetConfig(ConfigKey::ACTIVE, true);
    fixture.nst->SetConfig(ConfigKey::ENDPOINT_URL, std::string("fake://concurrent-producers"));
    fixture.nst->SetConfig(ConfigKey::TELEMETRY_INTERVAL_MS, 2ULL);
    fixture.nst->SetConfig(ConfigKey::TELEMETRY_AUTO_SEND, true);
    Reading *reading = fixture.device->AcquireReading(1, Nst::Precision::INT32);

    std::vector<std::thread> producers;
    for(int thread_index = 0; thread_index < kThreads; ++thread_index)
    {
        producers.emplace_back(
            [=]
            {
                for(int value_index = 0; value_index < kValuesPerThread; ++value_index)
                    reading->AddValue(static_cast<int32_t>(thread_index * kValuesPerThread + value_index));
            });
    }
    for(auto &producer : producers)
        producer.join();

    fixture.nst->SetConfig(ConfigKey::TELEMETRY_AUTO_SEND, false);
    fixture.nst->Dispatch();
    size_t value_count = 0;
    for(const auto &packet : fixture.fake_transport->packets)
    {
        const auto *timeseries = parse_timeseries_payload(packet);
        const auto *items = timeseries->readings()->Get(0)->instances_as_InstanceReadingsArrayInt32()->items();
        for(const auto *item : *items)
            value_count += item->values()->size();
    }
    REQUIRE(value_count == kThreads * kValuesPerThread);
    REQUIRE(fixture.fake_transport->maximum_concurrent_sends.load() == 1);
    fixture.device->ReleaseReading(reading);
}

TEST_CASE("Interval mode - interval_ms round-trips the uint16 wire field", "[nst][interval]")
{
    NstTestFixture fixture(use_fake_transport);
    fixture.nst->SetConfig(ConfigKey::ACTIVE, true);
    fixture.nst->SetConfig(ConfigKey::ENDPOINT_URL, std::string("fake://interval-round-trip"));

    auto dispatched_interval = [&](int32_t sensor_id, uint16_t interval_ms)
    {
        Reading *reading = fixture.device->AcquireReading(sensor_id, Nst::Precision::INT16, interval_ms);
        reading->AddValue(static_cast<int16_t>(1));
        reading->AddValue(static_cast<int16_t>(2));
        REQUIRE(fixture.nst->Dispatch());

        const auto *payload = parse_timeseries_payload(fixture.fake_transport->packets.back());
        const auto *items = payload->readings()->Get(0)->instances_as_InstanceReadingsArrayInt16()->items();
        REQUIRE(items->size() == 1);
        const auto interval = items->Get(0)->interval_ms();
        fixture.device->ReleaseReading(reading);
        return interval;
    };

    CHECK(dispatched_interval(1, 1) == 1);
    CHECK(dispatched_interval(2, std::numeric_limits<uint16_t>::max()) == std::numeric_limits<uint16_t>::max());
}

TEST_CASE("Device URNs use UUIDv8 field packing", "[nst][device][urn]")
{
    NstTestFixture fixture(use_fake_transport);
    fixture.nst->SetConfig(ConfigKey::ACTIVE, true);
    fixture.nst->SetConfig(ConfigKey::ENDPOINT_URL, std::string("fake://device-urn"));

    auto verify = [&](uint32_t iana_id, uint32_t schema_id, uint64_t device_id, uint32_t packed_schema_id, uint64_t packed_device_id)
    {
        Device *device = fixture.nst->AddDevice(iana_id, schema_id, device_id);
        Reading *reading = device->AcquireReading(-1, Nst::Precision::INT16);
        reading->AddValue(static_cast<int16_t>(1));
        REQUIRE(fixture.nst->Dispatch());

        const auto *payload = parse_timeseries_payload(fixture.fake_transport->packets.back());
        REQUIRE(payload->device_uuidv8()->namespace_().iana_id() == iana_id);
        REQUIRE(payload->device_uuidv8()->namespace_().schema_id() == packed_schema_id);
        REQUIRE(payload->device_uuidv8()->device_id() == packed_device_id);
        // The wire bytes taken as they are form a UUIDv8: version 8 in byte 6, variant 10b in byte 8
        std::array<uint8_t, 16> bytes{};
        static_assert(sizeof(*payload->device_uuidv8()) == bytes.size());
        memcpy(bytes.data(), payload->device_uuidv8(), bytes.size());
        CHECK(bytes[6] >> 4U == 8);
        CHECK(bytes[8] >> 6U == 2);
        device->ReleaseReading(reading);
    };

    verify(0, 0, 0, 0x00800000U, 0x0000000000000080ULL);
    verify(0x12345678U, 0x01234567U, 0x0123456789ABCDEFULL, 0x12834567U, 0x048D159E26AF37AFULL);
    verify(0xFFFFFFFFU, 0x0FFFFFFFU, 0x3FFFFFFFFFFFFFFFULL, 0xFF8FFFFFU, 0xFFFFFFFFFFFFFFBFULL);
}

TEST_CASE("Device creation validates identity and is idempotent", "[nst][device][urn]")
{
    auto nst = Nst::Create();
    Device *device = nst->AddDevice(5703, 1, 1);
    REQUIRE(nst->AddDevice(5703, 1, 1) == device);
    REQUIRE(nst->AddDevice(5703, 2, 1) != device);
    REQUIRE_THROWS_AS(nst->AddDevice(5703, 0x10000000U, 1), std::runtime_error);
    REQUIRE_THROWS_AS(nst->AddDevice(5703, 1, 0x4000000000000000ULL), std::runtime_error);

    nst_t *c_nst = nullptr;
    REQUIRE(nst_create(&c_nst) == NST_STATUS_OK);
    nst_device_t *c_device = nullptr;
    nst_device_t *duplicate = nullptr;
    REQUIRE(nst_add_device(c_nst, 5703, 1, 1, &c_device) == NST_STATUS_OK);
    REQUIRE(nst_add_device(c_nst, 5703, 1, 1, &duplicate) == NST_STATUS_OK);
    REQUIRE(duplicate == c_device);
    REQUIRE(nst_add_device(c_nst, 5703, 0x10000000U, 1, &duplicate) == NST_STATUS_RUNTIME_ERROR);
    REQUIRE(nst_add_device(c_nst, 5703, 1, 0x4000000000000000ULL, &duplicate) == NST_STATUS_RUNTIME_ERROR);
    REQUIRE(nst_remove_device(c_nst, c_device) == NST_STATUS_OK);
    REQUIRE(nst_remove_device(c_nst, c_device) == NST_STATUS_INVALID_ARGUMENT);
    nst_destroy(c_nst);
}

TEST_CASE("Devices isolate telemetry and share a composite global manifest", "[nst][device][manifest]")
{
    NstTestFixture fixture(use_fake_transport);
    fixture.nst->SetConfig(ConfigKey::ACTIVE, true);
    fixture.nst->SetConfig(ConfigKey::ENDPOINT_URL, std::string("fake://multi-device"));
    Device *other = fixture.nst->AddDevice(kTestDeviceIanaId, 2, 2);
    fixture.nst->AddDevice(kTestDeviceIanaId, 3, 3);
    constexpr int32_t sensor_id = -77;

    Reading *first_reading = fixture.device->AcquireReading(sensor_id, Nst::Precision::INT32);
    Reading *second_reading = other->AcquireReading(sensor_id, Nst::Precision::INT32);
    Snapshot *first_snapshot = fixture.device->AcquireSnapshot();
    Snapshot *second_snapshot = other->AcquireSnapshot();
    first_reading->AddValue(static_cast<int32_t>(11));
    second_reading->AddValue(static_cast<int32_t>(22));
    first_snapshot->AddValue(sensor_id, static_cast<int32_t>(111));
    second_snapshot->AddValue(sensor_id, static_cast<int32_t>(222));
    const uint8_t raw_data[] = { 0xA1, 0xB2, 0xC3 };
    const uint8_t other_raw_data[] = { 0xD4 };
    fixture.nst->AddRawPayload(12345, 67890, raw_data, sizeof(raw_data));
    fixture.nst->AddRawPayload(54321, 9876, other_raw_data, sizeof(other_raw_data));

    REQUIRE(fixture.nst->Dispatch());
    REQUIRE(fixture.fake_transport->packets.size() == 1);
    const auto payloads = parse_payloads(fixture.fake_transport->packets[0]);
    REQUIRE(payloads.size() == 4);
    REQUIRE(payloads[0].header.iana_id == IANA_OCP_ID);
    REQUIRE(payloads[0].header.payload_type_id == PAYLOAD_TYPE_TIMESERIES_V1);
    REQUIRE(payloads[1].header.iana_id == IANA_OCP_ID);
    REQUIRE(payloads[1].header.payload_type_id == PAYLOAD_TYPE_TIMESERIES_V1);
    REQUIRE(payloads[2].header.iana_id == 12345);
    REQUIRE(payloads[2].header.payload_type_id == 67890);
    REQUIRE(payloads[2].header.payload_size == sizeof(raw_data));
    REQUIRE(std::equal(std::begin(raw_data), std::end(raw_data), payloads[2].data));
    REQUIRE(payloads[3].header.iana_id == 54321);
    REQUIRE(payloads[3].header.payload_type_id == 9876);
    REQUIRE(payloads[3].header.payload_size == sizeof(other_raw_data));
    REQUIRE(std::equal(std::begin(other_raw_data), std::end(other_raw_data), payloads[3].data));
    const auto *first_payload = flatbuffers::GetRoot<nst::protocol::Timeseries>(payloads[0].data);
    const auto *second_payload = flatbuffers::GetRoot<nst::protocol::Timeseries>(payloads[1].data);
    REQUIRE(first_payload->device_uuidv8()->namespace_().schema_id() == 0x00800001U);
    REQUIRE(second_payload->device_uuidv8()->namespace_().schema_id() == 0x00800002U);
    REQUIRE(first_payload->readings()->Get(0)->sensor_id() == sensor_id);
    REQUIRE(second_payload->readings()->Get(0)->sensor_id() == sensor_id);
    REQUIRE(first_payload->snapshots()->Get(0)->readings()->Get(0)->sensor_id() == sensor_id);
    REQUIRE(second_payload->snapshots()->Get(0)->readings()->Get(0)->sensor_id() == sensor_id);
    REQUIRE_FALSE(fixture.nst->Dispatch());
    REQUIRE(fixture.fake_transport->packets.size() == 1);

    SensorInfo first_sensor;
    first_sensor.sensor_id = sensor_id;
    first_sensor.unit = PLDMSensorUnits::Watts;
    fixture.device->AddSensor(first_sensor);
    SensorInfo second_sensor;
    second_sensor.sensor_id = sensor_id;
    second_sensor.unit = PLDMSensorUnits::DegreesC;
    other->AddSensor(second_sensor);
    fixture.fake_transport->packets.clear();
    fixture.nst->DispatchManifest();
    REQUIRE(fixture.fake_transport->packets.size() == 1);
    const auto *manifest = parse_sensor_manifest_payload(fixture.fake_transport->packets[0]);
    REQUIRE(manifest->sensors()->size() == 2);
    REQUIRE(manifest->sensors()->Get(0)->device_uuidv8()->namespace_().schema_id() == 0x00800001U);
    REQUIRE(manifest->sensors()->Get(1)->device_uuidv8()->namespace_().schema_id() == 0x00800002U);

    second_sensor.unit = PLDMSensorUnits::RPM;
    other->AddSensor(second_sensor);
    fixture.device->RemoveSensor(sensor_id);
    fixture.fake_transport->packets.clear();
    fixture.nst->DispatchManifest();
    manifest = parse_sensor_manifest_payload(fixture.fake_transport->packets[0]);
    REQUIRE(manifest->sensors()->size() == 1);
    REQUIRE(manifest->sensors()->Get(0)->unit_as_PLDMUnit()->unit() == nst::protocol::PLDMSensorUnits_RPM);

    fixture.nst->RemoveDevice(other);
    fixture.fake_transport->packets.clear();
    fixture.nst->DispatchManifest();
    REQUIRE(fixture.fake_transport->packets.empty());
}

TEST_CASE("Signed sensor IDs round-trip through libnst payloads", "[nst][sensor-id]")
{
    NstTestFixture fixture(use_fake_transport);
    fixture.nst->SetConfig(ConfigKey::ACTIVE, true);
    fixture.nst->SetConfig(ConfigKey::ENDPOINT_URL, std::string("fake://signed-sensor-ids"));

    const std::vector<int32_t> sensor_ids = { std::numeric_limits<int32_t>::min(), -1, std::numeric_limits<int32_t>::max() };

    SECTION("Readings preserve the full signed range")
    {
        for(int32_t sensor_id : sensor_ids)
        {
            fixture.fake_transport->packets.clear();
            Reading *reading = fixture.device->AcquireReading(sensor_id, Nst::Precision::INT16);
            reading->AddValue(static_cast<int16_t>(1));

            REQUIRE(fixture.nst->Dispatch());
            REQUIRE(fixture.fake_transport->packets.size() == 1);

            const nst::protocol::Timeseries *timeseries = parse_timeseries_payload(fixture.fake_transport->packets[0]);
            REQUIRE(timeseries->readings()->size() == 1);
            REQUIRE(timeseries->readings()->Get(0)->sensor_id() == sensor_id);
            fixture.device->ReleaseReading(reading);
        }
    }

    SECTION("Snapshots preserve signed IDs and overwrite duplicate IDs")
    {
        Snapshot *snapshot = fixture.device->AcquireSnapshot();
        snapshot->AddValue(sensor_ids[0], static_cast<int16_t>(1));
        snapshot->AddValue(sensor_ids[1], static_cast<int16_t>(2));
        snapshot->AddValue(sensor_ids[2], static_cast<int16_t>(3));
        snapshot->AddValue(sensor_ids[1], static_cast<int32_t>(4));

        REQUIRE(fixture.nst->Dispatch());
        REQUIRE(fixture.fake_transport->packets.size() == 1);

        const nst::protocol::Timeseries *timeseries = parse_timeseries_payload(fixture.fake_transport->packets[0]);
        const nst::protocol::Snapshot *parsed = timeseries->snapshots()->Get(0);
        REQUIRE(parsed->readings()->size() == sensor_ids.size());
        REQUIRE(parsed->readings()->Get(0)->sensor_id() == sensor_ids[0]);
        REQUIRE(parsed->readings()->Get(1)->sensor_id() == sensor_ids[1]);
        REQUIRE(parsed->readings()->Get(1)->value_type() == nst::protocol::SnapshotValue_SnapshotValueInt32);
        REQUIRE(parsed->readings()->Get(1)->value_as_SnapshotValueInt32()->value() == 4);
        REQUIRE(parsed->readings()->Get(2)->sensor_id() == sensor_ids[2]);
        fixture.device->ReleaseSnapshot(snapshot);
    }

    SECTION("Manifests preserve signed IDs, replace duplicates, and include device URNs")
    {
        for(int32_t sensor_id : sensor_ids)
        {
            SensorInfo sensor;
            sensor.sensor_id = sensor_id;
            sensor.unit = PLDMSensorUnits::Watts;
            fixture.device->AddSensor(std::move(sensor));
        }

        SensorInfo replacement;
        replacement.sensor_id = sensor_ids[1];
        replacement.unit = PLDMSensorUnits::DegreesC;
        fixture.device->AddSensor(std::move(replacement));

        fixture.nst->DispatchManifest();
        REQUIRE(fixture.fake_transport->packets.size() == 1);

        const nst::protocol::SensorManifest *manifest = parse_sensor_manifest_payload(fixture.fake_transport->packets[0]);
        REQUIRE(manifest->sensors()->size() == sensor_ids.size());
        for(size_t index = 0; index < sensor_ids.size(); ++index)
        {
            const nst::protocol::Sensor *sensor = manifest->sensors()->Get(index);
            REQUIRE(sensor->sensor_id() == sensor_ids[index]);
            REQUIRE(sensor->device_uuidv8() != nullptr);
        }
        REQUIRE(manifest->sensors()->Get(1)->unit_as_PLDMUnit()->unit() == nst::protocol::PLDMSensorUnits_DegreesC);

        fixture.fake_transport->packets.clear();
        for(int32_t sensor_id : sensor_ids)
            fixture.device->RemoveSensor(sensor_id);
        fixture.nst->DispatchManifest();
        REQUIRE(fixture.fake_transport->packets.empty());
    }
}

template<typename TArray>
static void verify_aligned_start_ms_and_offsets(const TArray *array, uint64_t before_add_ms, uint64_t after_add_ms)
{
    REQUIRE(array->items()->size() > 0);

    for(size_t item_index = 0; item_index < array->items()->size(); ++item_index)
    {
        const auto *item = array->items()->Get(item_index);
        REQUIRE((item->start_ms() & 0xFFFFULL) == 0);
        REQUIRE(item->interval_ms() == 0);
        REQUIRE(item->time_offsets()->size() == item->values()->size());

        for(size_t i = 0; i < item->time_offsets()->size(); ++i)
        {
            const uint64_t reconstructed_ts = item->start_ms() + item->time_offsets()->Get(i);
            REQUIRE(reconstructed_ts >= before_add_ms);
            REQUIRE(reconstructed_ts <= after_add_ms);
        }
    }
}

TEST_CASE("C wrapper API - typed readings", "[c-api][wrapper][readings]")
{
    NstTestFixture fixture(use_fake_transport);
    CNstView c_nst(fixture.nst);
    REQUIRE(nst_config_set_active(c_nst, true) == NST_STATUS_OK);
    REQUIRE(nst_config_set_endpoint_url(c_nst, "fake://c-readings") == NST_STATUS_OK);

    constexpr int32_t sensor_id = -123456789;
    auto round_trip = [&](nst_precision_t precision, auto add_value, nst::protocol::InstanceReadings expected_type)
    {
        fixture.fake_transport->packets.clear();
        nst_reading_t *reading = nullptr;
        REQUIRE(nst_device_acquire_reading(c_nst.Device(), sensor_id, precision, 0, &reading) == NST_STATUS_OK);
        REQUIRE(reading != nullptr);
        REQUIRE(add_value(reading) == NST_STATUS_OK);

        bool sent = false;
        REQUIRE(nst_dispatch(c_nst, &sent) == NST_STATUS_OK);
        REQUIRE(sent == true);
        REQUIRE(fixture.fake_transport->packets.size() == 1);

        const nst::protocol::Timeseries *timeseries = parse_timeseries_payload(fixture.fake_transport->packets[0]);
        REQUIRE(timeseries->readings() != nullptr);
        REQUIRE(timeseries->readings()->size() == 1);
        REQUIRE(timeseries->readings()->Get(0)->sensor_id() == sensor_id);
        REQUIRE(timeseries->readings()->Get(0)->instances_type() == expected_type);

        REQUIRE(nst_device_release_reading(c_nst.Device(), reading) == NST_STATUS_OK);
    };

    SECTION("INT16")
    round_trip(NST_PRECISION_INT16, [](nst_reading_t *r) { return nst_reading_add_int16(r, static_cast<int16_t>(-5)); }, nst::protocol::InstanceReadings_InstanceReadingsArrayInt16);
    SECTION("UINT16")
    round_trip(NST_PRECISION_UINT16, [](nst_reading_t *r) { return nst_reading_add_uint16(r, static_cast<uint16_t>(5)); }, nst::protocol::InstanceReadings_InstanceReadingsArrayUint16);
    SECTION("INT32")
    round_trip(NST_PRECISION_INT32, [](nst_reading_t *r) { return nst_reading_add_int32(r, static_cast<int32_t>(-100000)); }, nst::protocol::InstanceReadings_InstanceReadingsArrayInt32);
    SECTION("UINT32")
    round_trip(NST_PRECISION_UINT32, [](nst_reading_t *r) { return nst_reading_add_uint32(r, static_cast<uint32_t>(100000)); }, nst::protocol::InstanceReadings_InstanceReadingsArrayUint32);
    SECTION("FLOAT32")
    round_trip(NST_PRECISION_FLOAT32, [](nst_reading_t *r) { return nst_reading_add_float32(r, 1.5f); }, nst::protocol::InstanceReadings_InstanceReadingsArrayFloat32);
    SECTION("FLOAT64")
    round_trip(NST_PRECISION_FLOAT64, [](nst_reading_t *r) { return nst_reading_add_float64(r, 2.5); }, nst::protocol::InstanceReadings_InstanceReadingsArrayFloat64);
    SECTION("BYTE")
    round_trip(NST_PRECISION_BYTE, [](nst_reading_t *r) { return nst_reading_add_byte(r, static_cast<uint8_t>(200)); }, nst::protocol::InstanceReadings_InstanceReadingsArrayByte);
    SECTION("BOOL")
    round_trip(NST_PRECISION_BOOL, [](nst_reading_t *r) { return nst_reading_add_bool(r, true); }, nst::protocol::InstanceReadings_InstanceReadingsArrayBool);
    SECTION("INT64")
    round_trip(NST_PRECISION_INT64, [](nst_reading_t *r) { return nst_reading_add_int64(r, INT64_C(-5000000000)); }, nst::protocol::InstanceReadings_InstanceReadingsArrayInt64);
    SECTION("UINT64")
    round_trip(NST_PRECISION_UINT64, [](nst_reading_t *r) { return nst_reading_add_uint64(r, UINT64_C(5000000000)); }, nst::protocol::InstanceReadings_InstanceReadingsArrayUint64);
}

TEST_CASE("Readings - 64-bit values and windows round-trip", "[nst][reading][precision]")
{
    NstTestFixture fixture(use_fake_transport);
    fixture.nst->SetConfig(ConfigKey::ACTIVE, true);
    fixture.nst->SetConfig(ConfigKey::ENDPOINT_URL, std::string("fake://readings-64"));

    // Window min/max travel as double, so stay within 2^53 to keep them exact.
    constexpr int64_t window_bound = int64_t{ 1 } << 52;
    const WindowReading window{ 1000, 2000, 10, static_cast<double>(-window_bound), static_cast<double>(window_bound), 0.5 };

    SECTION("INT64")
    {
        Reading *reading = fixture.device->AcquireReading(1, Nst::Precision::INT64);
        reading->AddValue(std::numeric_limits<int64_t>::min());
        reading->AddValue(std::numeric_limits<int64_t>::max());
        reading->AddWindowReading(window);
        REQUIRE(fixture.nst->Dispatch());

        const nst::protocol::Reading *parsed = parse_timeseries_payload(fixture.fake_transport->packets[0])->readings()->Get(0);
        const auto *values = parsed->instances_as_InstanceReadingsArrayInt64()->items()->Get(0)->values();
        REQUIRE(values->size() == 2);
        REQUIRE(values->Get(0) == std::numeric_limits<int64_t>::min());
        REQUIRE(values->Get(1) == std::numeric_limits<int64_t>::max());
        const auto *parsed_window = parsed->windows_as_WindowReadingsArrayInt64()->items()->Get(0);
        REQUIRE(parsed_window->min() == -window_bound);
        REQUIRE(parsed_window->max() == window_bound);
        fixture.device->ReleaseReading(reading);
    }

    SECTION("UINT64")
    {
        Reading *reading = fixture.device->AcquireReading(2, Nst::Precision::UINT64);
        reading->AddValue(std::numeric_limits<uint64_t>::max());
        reading->AddWindowReading(WindowReading{ 1000, 2000, 10, 0.0, static_cast<double>(window_bound), 0.5 });
        REQUIRE(fixture.nst->Dispatch());

        const nst::protocol::Reading *parsed = parse_timeseries_payload(fixture.fake_transport->packets[0])->readings()->Get(0);
        const auto *values = parsed->instances_as_InstanceReadingsArrayUint64()->items()->Get(0)->values();
        REQUIRE(values->size() == 1);
        REQUIRE(values->Get(0) == std::numeric_limits<uint64_t>::max());
        const auto *parsed_window = parsed->windows_as_WindowReadingsArrayUint64()->items()->Get(0);
        REQUIRE(parsed_window->min() == 0);
        REQUIRE(parsed_window->max() == static_cast<uint64_t>(window_bound));
        fixture.device->ReleaseReading(reading);
    }
}

TEST_CASE("C wrapper API - 64-bit window extrema are validated before buffering", "[c-api][reading][window][precision]")
{
    NstTestFixture fixture(use_fake_transport);
    CNstView c_nst(fixture.nst);
    REQUIRE(nst_config_set_active(c_nst, true) == NST_STATUS_OK);
    REQUIRE(nst_config_set_endpoint_url(c_nst, "fake://window-bounds") == NST_STATUS_OK);

    auto precision = NST_PRECISION_INT64;
    double lower = -0x1p63;
    double upper = 0x1p63;
    SECTION("INT64") {}
    SECTION("UINT64")
    {
        precision = NST_PRECISION_UINT64;
        lower = 0.0;
        upper = 0x1p64;
    }

    nst_reading_t *reading = nullptr;
    REQUIRE(nst_device_acquire_reading(c_nst.Device(), 1, precision, 0, &reading) == NST_STATUS_OK);
    for(double invalid : { std::nextafter(lower, -std::numeric_limits<double>::infinity()), upper, std::numeric_limits<double>::infinity(), -std::numeric_limits<double>::infinity(),
            std::numeric_limits<double>::quiet_NaN() })
    {
        for(bool invalid_min : { false, true })
        {
            CAPTURE(precision, invalid, invalid_min);
            WindowReading window{ 1000, 2000, 10, 0.0, 0.0, 0.0 };
            (invalid_min ? window.min : window.max) = invalid;
            REQUIRE(nst_reading_add_window(reading, &window) == NST_STATUS_RUNTIME_ERROR);
        }
    }
    WindowReading valid{ 1000, 2000, 10, lower, std::nextafter(upper, 0.0), 0.0 };
    REQUIRE(nst_reading_add_window(reading, &valid) == NST_STATUS_OK);
    REQUIRE(fixture.nst->Dispatch());
    const auto *parsed = parse_timeseries_payload(fixture.fake_transport->packets.back())->readings()->Get(0);
    if(precision == NST_PRECISION_INT64)
    {
        const auto *items = parsed->windows_as_WindowReadingsArrayInt64()->items();
        REQUIRE(items->size() == 1);
        REQUIRE(items->Get(0)->min() == std::numeric_limits<int64_t>::min());
        REQUIRE(items->Get(0)->max() == static_cast<int64_t>(valid.max));
    }
    else
    {
        const auto *items = parsed->windows_as_WindowReadingsArrayUint64()->items();
        REQUIRE(items->size() == 1);
        REQUIRE(items->Get(0)->min() == 0);
        REQUIRE(items->Get(0)->max() == static_cast<uint64_t>(valid.max));
    }
    REQUIRE(nst_device_release_reading(c_nst.Device(), reading) == NST_STATUS_OK);
}

TEST_CASE("C wrapper API - reading error paths and windows", "[c-api][wrapper][readings]")
{
    NstTestFixture fixture(use_fake_transport);
    CNstView c_nst(fixture.nst);
    REQUIRE(nst_config_set_endpoint_url(c_nst, "fake://c-reading-errors") == NST_STATUS_OK);

    nst_reading_t *reading = nullptr;
    REQUIRE(nst_device_acquire_reading(nullptr, 1, NST_PRECISION_INT16, 0, &reading) == NST_STATUS_INVALID_ARGUMENT);
    REQUIRE(nst_device_acquire_reading(c_nst.Device(), 1, NST_PRECISION_COUNT, 0, &reading) == NST_STATUS_INVALID_ARGUMENT);
    REQUIRE(nst_device_acquire_reading(c_nst.Device(), 1, NST_PRECISION_INT16, 0, nullptr) == NST_STATUS_INVALID_ARGUMENT);
    REQUIRE(nst_device_release_reading(c_nst.Device(), nullptr) == NST_STATUS_INVALID_ARGUMENT);
    REQUIRE(nst_reading_add_int16(nullptr, 1) == NST_STATUS_INVALID_ARGUMENT);
    REQUIRE(nst_reading_add_window(nullptr, nullptr) == NST_STATUS_INVALID_ARGUMENT);

    REQUIRE(nst_device_acquire_reading(c_nst.Device(), 1, NST_PRECISION_INT16, 0, &reading) == NST_STATUS_OK);
    REQUIRE(nst_reading_add_float64(reading, 1.0) == NST_STATUS_RUNTIME_ERROR);
    nst_window_reading_t window{ 1000, 2000, 10, 1.0, 9.0, 5.0 };
    REQUIRE(nst_reading_add_window(reading, &window) == NST_STATUS_OK);
    REQUIRE(nst_device_release_reading(c_nst.Device(), reading) == NST_STATUS_OK);

    REQUIRE(nst_device_acquire_reading(c_nst.Device(), 2, NST_PRECISION_BOOL, 0, &reading) == NST_STATUS_OK);
    REQUIRE(nst_reading_add_window(reading, &window) == NST_STATUS_RUNTIME_ERROR);
    REQUIRE(nst_device_release_reading(c_nst.Device(), reading) == NST_STATUS_OK);
}

TEST_CASE("C wrapper API - raw payloads are copied", "[c-api][wrapper][payload]")
{
    NstTestFixture fixture(use_fake_transport);
    CNstView c_nst(fixture.nst);
    REQUIRE(nst_config_set_active(c_nst, true) == NST_STATUS_OK);
    REQUIRE(nst_config_set_endpoint_url(c_nst, "fake://c-raw") == NST_STATUS_OK);

    bool sent = false;
    REQUIRE(nst_add_raw_payload(nullptr, 1, 1, reinterpret_cast<const uint8_t *>("x"), 1) == NST_STATUS_INVALID_ARGUMENT);
    REQUIRE(nst_add_raw_payload(c_nst, 1, 1, nullptr, 1) == NST_STATUS_INVALID_ARGUMENT);
    REQUIRE(nst_add_raw_payload(c_nst, 1, 1, reinterpret_cast<const uint8_t *>("x"), 0) == NST_STATUS_INVALID_ARGUMENT);

    uint8_t payload[4] = { 1, 2, 3, 4 };
    REQUIRE(nst_add_raw_payload(c_nst, 0x12345678, 0x90ABCDEF, payload, sizeof(payload)) == NST_STATUS_OK);
    std::fill(payload, payload + sizeof(payload), static_cast<uint8_t>(0xEE));

    REQUIRE(fixture.fake_transport->packets.empty());
    REQUIRE(nst_dispatch(c_nst, &sent) == NST_STATUS_OK);
    REQUIRE(sent == true);
    REQUIRE(fixture.fake_transport->packets.size() == 1);

    const auto &packet = fixture.fake_transport->packets[0];
    const size_t raw_payload_offset = sizeof(ContainerHeader) + sizeof(PayloadHeader);
    REQUIRE(packet.size() == raw_payload_offset + 4);
    REQUIRE(packet[raw_payload_offset + 0] == 1);
    REQUIRE(packet[raw_payload_offset + 1] == 2);
    REQUIRE(packet[raw_payload_offset + 2] == 3);
    REQUIRE(packet[raw_payload_offset + 3] == 4);
}

TEST_CASE("C wrapper API - snapshots", "[c-api][wrapper][snapshots]")
{
    NstTestFixture fixture(use_fake_transport);
    CNstView c_nst(fixture.nst);
    REQUIRE(nst_config_set_active(c_nst, true) == NST_STATUS_OK);
    REQUIRE(nst_config_set_endpoint_url(c_nst, "fake://c-snapshots") == NST_STATUS_OK);

    REQUIRE(nst_device_acquire_snapshot(nullptr, nullptr) == NST_STATUS_INVALID_ARGUMENT);
    REQUIRE(nst_device_release_snapshot(c_nst.Device(), nullptr) == NST_STATUS_INVALID_ARGUMENT);
    REQUIRE(nst_snapshot_add_int16(nullptr, 1, 1) == NST_STATUS_INVALID_ARGUMENT);

    nst_snapshot_t *snapshot = nullptr;
    REQUIRE(nst_device_acquire_snapshot(c_nst.Device(), &snapshot) == NST_STATUS_OK);
    REQUIRE(snapshot != nullptr);
    REQUIRE(nst_snapshot_add_int16(snapshot, 1, static_cast<int16_t>(-1)) == NST_STATUS_OK);
    REQUIRE(nst_snapshot_add_uint16(snapshot, 2, static_cast<uint16_t>(2)) == NST_STATUS_OK);
    REQUIRE(nst_snapshot_add_int32(snapshot, 3, static_cast<int32_t>(-3)) == NST_STATUS_OK);
    REQUIRE(nst_snapshot_add_uint32(snapshot, 4, static_cast<uint32_t>(4)) == NST_STATUS_OK);
    REQUIRE(nst_snapshot_add_float32(snapshot, 5, 5.5f) == NST_STATUS_OK);
    REQUIRE(nst_snapshot_add_float64(snapshot, 6, 6.5) == NST_STATUS_OK);
    REQUIRE(nst_snapshot_add_byte(snapshot, 7, static_cast<uint8_t>(7)) == NST_STATUS_OK);
    REQUIRE(nst_snapshot_add_bool(snapshot, 8, true) == NST_STATUS_OK);
    REQUIRE(nst_snapshot_add_int64(snapshot, 9, INT64_C(-5000000000)) == NST_STATUS_OK);
    REQUIRE(nst_snapshot_add_uint64(snapshot, 10, UINT64_C(5000000000)) == NST_STATUS_OK);
    REQUIRE(nst_snapshot_add_int32(snapshot, 3, static_cast<int32_t>(33)) == NST_STATUS_OK);

    bool sent = false;
    REQUIRE(nst_dispatch(c_nst, &sent) == NST_STATUS_OK);
    REQUIRE(sent == true);

    const nst::protocol::Timeseries *timeseries = parse_timeseries_payload(fixture.fake_transport->packets[0]);
    REQUIRE(timeseries->snapshots() != nullptr);
    REQUIRE(timeseries->snapshots()->size() == 1);
    const nst::protocol::Snapshot *parsed_snapshot = timeseries->snapshots()->Get(0);
    REQUIRE(parsed_snapshot->readings()->size() == 10);

    bool saw_int16 = false, saw_uint16 = false, saw_int32 = false, saw_uint32 = false;
    bool saw_float32 = false, saw_float64 = false, saw_byte = false, saw_bool = false;
    bool saw_int64 = false, saw_uint64 = false;
    for(size_t i = 0; i < parsed_snapshot->readings()->size(); ++i)
    {
        const auto *sr = parsed_snapshot->readings()->Get(i);
        switch(sr->sensor_id())
        {
        case 1:
            REQUIRE(sr->value_type() == nst::protocol::SnapshotValue_SnapshotValueInt16);
            saw_int16 = true;
            break;
        case 2:
            REQUIRE(sr->value_type() == nst::protocol::SnapshotValue_SnapshotValueUint16);
            saw_uint16 = true;
            break;
        case 3:
            REQUIRE(sr->value_type() == nst::protocol::SnapshotValue_SnapshotValueInt32);
            REQUIRE(sr->value_as_SnapshotValueInt32()->value() == 33);
            saw_int32 = true;
            break;
        case 4:
            REQUIRE(sr->value_type() == nst::protocol::SnapshotValue_SnapshotValueUint32);
            saw_uint32 = true;
            break;
        case 5:
            REQUIRE(sr->value_type() == nst::protocol::SnapshotValue_SnapshotValueFloat32);
            saw_float32 = true;
            break;
        case 6:
            REQUIRE(sr->value_type() == nst::protocol::SnapshotValue_SnapshotValueFloat64);
            saw_float64 = true;
            break;
        case 7:
            REQUIRE(sr->value_type() == nst::protocol::SnapshotValue_SnapshotValueByte);
            saw_byte = true;
            break;
        case 8:
            REQUIRE(sr->value_type() == nst::protocol::SnapshotValue_SnapshotValueBool);
            saw_bool = true;
            break;
        case 9:
            REQUIRE(sr->value_type() == nst::protocol::SnapshotValue_SnapshotValueInt64);
            REQUIRE(sr->value_as_SnapshotValueInt64()->value() == INT64_C(-5000000000));
            saw_int64 = true;
            break;
        case 10:
            REQUIRE(sr->value_type() == nst::protocol::SnapshotValue_SnapshotValueUint64);
            REQUIRE(sr->value_as_SnapshotValueUint64()->value() == UINT64_C(5000000000));
            saw_uint64 = true;
            break;
        default:
            FAIL("unexpected snapshot sensor id");
        }
    }
    REQUIRE((saw_int16 && saw_uint16 && saw_int32 && saw_uint32 && saw_float32 && saw_float64 && saw_byte && saw_bool && saw_int64 && saw_uint64));

    REQUIRE(nst_device_release_snapshot(c_nst.Device(), snapshot) == NST_STATUS_OK);
}

TEST_CASE("C wrapper API - sensor manifest", "[c-api][wrapper][manifest]")
{
    NstTestFixture fixture(use_fake_transport);
    CNstView c_nst(fixture.nst);
    REQUIRE(nst_config_set_active(c_nst, true) == NST_STATUS_OK);
    REQUIRE(nst_config_set_endpoint_url(c_nst, "fake://c-manifest") == NST_STATUS_OK);

    REQUIRE(nst_device_add_sensor(nullptr, nullptr) == NST_STATUS_INVALID_ARGUMENT);
    REQUIRE(nst_device_add_sensor(c_nst.Device(), nullptr) == NST_STATUS_INVALID_ARGUMENT);
    REQUIRE(nst_device_remove_sensor(nullptr, 1) == NST_STATUS_INVALID_ARGUMENT);
    REQUIRE(nst_dispatch_manifest(nullptr) == NST_STATUS_INVALID_ARGUMENT);

    nst_device_detail_t device{ "Node", "node-1", "NVIDIA", "PowerSensor", "1", "SN", "A0" };
    nst_sensor_info_t sensor{};
    sensor.sensor_id = std::numeric_limits<int32_t>::min();
    sensor.unit.kind = NST_SENSOR_UNIT_PLDM;
    sensor.unit.value.pldm = NST_PLDM_SENSOR_UNIT_WATTS;
    sensor.device_detail = &device;
    REQUIRE(nst_device_add_sensor(c_nst.Device(), &sensor) == NST_STATUS_OK);

    nst_redfish_sensor_metadata_t redfish_metadata{ "/redfish/v1/Chassis/1/Sensors/Temp" };
    nst_sensor_info_t redfish_sensor{};
    redfish_sensor.sensor_id = std::numeric_limits<int32_t>::max();
    redfish_sensor.unit.kind = NST_SENSOR_UNIT_GPU_MGMT;
    redfish_sensor.unit.value.gpu_mgmt = NST_GPU_MGMT_UNIT_LINEAR_VELOCITY;
    redfish_sensor.redfish_metadata = &redfish_metadata;
    REQUIRE(nst_device_add_sensor(c_nst.Device(), &redfish_sensor) == NST_STATUS_OK);

    REQUIRE(nst_dispatch_manifest(c_nst) == NST_STATUS_OK);
    REQUIRE(fixture.fake_transport->packets.size() == 1);

    const nst::protocol::SensorManifest *manifest = parse_sensor_manifest_payload(fixture.fake_transport->packets[0]);
    REQUIRE(manifest->sensors() != nullptr);
    REQUIRE(manifest->sensors()->size() == 2);
    REQUIRE(manifest->sensors()->Get(0)->sensor_id() == sensor.sensor_id);
    REQUIRE(manifest->sensors()->Get(0)->device_uuidv8() != nullptr);
    REQUIRE(manifest->sensors()->Get(0)->device_uuidv8()->namespace_().iana_id() == kTestDeviceIanaId);
    REQUIRE(manifest->sensors()->Get(0)->device_uuidv8()->namespace_().schema_id() == 0x00800001U);
    REQUIRE(manifest->sensors()->Get(0)->device_uuidv8()->device_id() == 0x0000000000000081ULL);
    REQUIRE(manifest->sensors()->Get(0)->unit_type() == nst::protocol::Unit_PLDMUnit);
    REQUIRE(manifest->sensors()->Get(0)->device_detail() != nullptr);
    REQUIRE(manifest->sensors()->Get(0)->device_detail()->model_name()->str() == "PowerSensor");
    REQUIRE(manifest->sensors()->Get(1)->sensor_id() == redfish_sensor.sensor_id);
    REQUIRE(manifest->sensors()->Get(1)->device_uuidv8() != nullptr);
    REQUIRE(manifest->sensors()->Get(1)->unit_type() == nst::protocol::Unit_GPUMgmtUnit);
    REQUIRE(manifest->sensors()->Get(1)->redfish_metadata() != nullptr);
    REQUIRE(manifest->sensors()->Get(1)->redfish_metadata()->path()->str() == "/redfish/v1/Chassis/1/Sensors/Temp");

    fixture.fake_transport->packets.clear();
    const int32_t unknown_ids[] = { redfish_sensor.sensor_id, 42 };
    REQUIRE(nst_device_dispatch_sensor_manifest(nullptr, &redfish_sensor.sensor_id, 1) == NST_STATUS_INVALID_ARGUMENT);
    REQUIRE(nst_device_dispatch_sensor_manifest(c_nst.Device(), nullptr, 1) == NST_STATUS_INVALID_ARGUMENT);
    REQUIRE(nst_device_dispatch_sensor_manifest(c_nst.Device(), unknown_ids, 2) == NST_STATUS_RUNTIME_ERROR);
    REQUIRE(fixture.fake_transport->packets.empty());
    REQUIRE(nst_device_dispatch_sensor_manifest(c_nst.Device(), &redfish_sensor.sensor_id, 1) == NST_STATUS_OK);
    REQUIRE(fixture.fake_transport->packets.size() == 1);
    manifest = parse_sensor_manifest_payload(fixture.fake_transport->packets[0]);
    REQUIRE(manifest->sensors()->size() == 1);
    REQUIRE(manifest->sensors()->Get(0)->sensor_id() == redfish_sensor.sensor_id);

    fixture.fake_transport->packets.clear();
    REQUIRE(nst_device_remove_sensor(c_nst.Device(), sensor.sensor_id) == NST_STATUS_OK);
    REQUIRE(nst_device_remove_sensor(c_nst.Device(), redfish_sensor.sensor_id) == NST_STATUS_OK);
    REQUIRE(nst_dispatch_manifest(c_nst) == NST_STATUS_OK);
    REQUIRE(fixture.fake_transport->packets.empty());
}

TEST_CASE("C wrapper API - sensor replacement and manifest errors", "[c-api][wrapper][manifest]")
{
    NstTestFixture fixture(use_fake_transport);
    CNstView c_nst(fixture.nst);
    REQUIRE(nst_config_set_active(c_nst, true) == NST_STATUS_OK);
    REQUIRE(nst_config_set_endpoint_url(c_nst, "fake://c-manifest-replace") == NST_STATUS_OK);

    nst_sensor_info_t sensor{};
    sensor.sensor_id = 7;
    sensor.unit.kind = NST_SENSOR_UNIT_PLDM;
    sensor.unit.value.pldm = NST_PLDM_SENSOR_UNIT_WATTS;
    REQUIRE(nst_device_add_sensor(c_nst.Device(), &sensor) == NST_STATUS_OK);

    sensor.unit.kind = NST_SENSOR_UNIT_GPU_MGMT;
    sensor.unit.value.gpu_mgmt = NST_GPU_MGMT_UNIT_ABSOLUTE_HUMIDITY;
    REQUIRE(nst_device_add_sensor(c_nst.Device(), &sensor) == NST_STATUS_OK);
    REQUIRE(nst_dispatch_manifest(c_nst) == NST_STATUS_OK);

    const nst::protocol::SensorManifest *manifest = parse_sensor_manifest_payload(fixture.fake_transport->packets[0]);
    REQUIRE(manifest->sensors()->size() == 1);
    REQUIRE(manifest->sensors()->Get(0)->unit_type() == nst::protocol::Unit_GPUMgmtUnit);
    REQUIRE(manifest->sensors()->Get(0)->unit_as_GPUMgmtUnit()->unit() == nst::protocol::GPUMgmtUnits_AbsoluteHumidity);

    NstTestFixture invalid_fixture(use_fake_transport);
    CNstView invalid_c_nst(invalid_fixture.nst);
    REQUIRE(nst_config_set_active(invalid_c_nst, true) == NST_STATUS_OK);
    REQUIRE(nst_config_set_endpoint_url(invalid_c_nst, "fake://c-manifest-invalid") == NST_STATUS_OK);
    nst_device_detail_t invalid_device{};
    invalid_device.type = "Node";
    nst_sensor_info_t invalid_sensor{};
    invalid_sensor.sensor_id = 8;
    invalid_sensor.unit.kind = NST_SENSOR_UNIT_PLDM;
    invalid_sensor.unit.value.pldm = NST_PLDM_SENSOR_UNIT_WATTS;
    invalid_sensor.device_detail = &invalid_device;
    REQUIRE(nst_device_add_sensor(invalid_c_nst.Device(), &invalid_sensor) == NST_STATUS_OK);
    REQUIRE(nst_dispatch_manifest(invalid_c_nst) == NST_STATUS_RUNTIME_ERROR);
}

TEST_CASE("C wrapper API - non-std exceptions become unknown status", "[c-api][wrapper][errors]")
{
    NstTestFixture fixture(use_fake_transport);
    CNstView c_nst(fixture.nst);
    REQUIRE(nst_config_set_active(c_nst, true) == NST_STATUS_OK);
    REQUIRE(nst_config_set_endpoint_url(c_nst, "fake://c-unknown") == NST_STATUS_OK);

    nst_reading_t *reading = nullptr;
    REQUIRE(nst_device_acquire_reading(c_nst.Device(), 1, NST_PRECISION_INT16, 0, &reading) == NST_STATUS_OK);
    REQUIRE(nst_reading_add_int16(reading, 1) == NST_STATUS_OK);
    fixture.fake_transport->send_exception = std::make_exception_ptr(NonStdSendFailure{});

    bool sent = false;
    REQUIRE(nst_dispatch(c_nst, &sent) == NST_STATUS_UNKNOWN_ERROR);

    fixture.fake_transport->send_exception = nullptr;
    REQUIRE(nst_device_release_reading(c_nst.Device(), reading) == NST_STATUS_OK);
}

TEST_CASE("C wrapper API - bad_alloc maps to out of memory", "[c-api][wrapper][errors]")
{
    NstTestFixture fixture(use_fake_transport);
    CNstView c_nst(fixture.nst);
    REQUIRE(nst_config_set_active(c_nst, true) == NST_STATUS_OK);
    REQUIRE(nst_config_set_endpoint_url(c_nst, "fake://c-oom") == NST_STATUS_OK);

    nst_reading_t *reading = nullptr;
    REQUIRE(nst_device_acquire_reading(c_nst.Device(), 1, NST_PRECISION_INT16, 0, &reading) == NST_STATUS_OK);
    REQUIRE(nst_reading_add_int16(reading, 1) == NST_STATUS_OK);
    fixture.fake_transport->send_exception = std::make_exception_ptr(std::bad_alloc{});

    bool sent = false;
    REQUIRE(nst_dispatch(c_nst, &sent) == NST_STATUS_OUT_OF_MEMORY);

    fixture.fake_transport->send_exception = nullptr;
    REQUIRE(nst_device_release_reading(c_nst.Device(), reading) == NST_STATUS_OK);
}

TEST_CASE("C wrapper API - null handle argument checks", "[c-api][wrapper][errors]")
{
    NstTestFixture fixture(use_fake_transport);
    CNstView c_nst(fixture.nst);
    REQUIRE(nst_config_set_active(c_nst, true) == NST_STATUS_OK);
    REQUIRE(nst_config_set_endpoint_url(c_nst, "fake://c-null-args") == NST_STATUS_OK);

    // Getters reject a null nst handle (exercises the !nst side of each guard).
    bool active = false;
    REQUIRE(nst_config_get_active(nullptr, &active) == NST_STATUS_INVALID_ARGUMENT);
    uint64_t packet_size = 0;
    REQUIRE(nst_config_get_transport_packet_size(nullptr, &packet_size) == NST_STATUS_INVALID_ARGUMENT);
    bool auto_send = false;
    REQUIRE(nst_config_get_manifest_auto_send(nullptr, &auto_send) == NST_STATUS_INVALID_ARGUMENT);
    uint64_t interval_ms = 0;
    REQUIRE(nst_config_get_manifest_interval_ms(nullptr, &interval_ms) == NST_STATUS_INVALID_ARGUMENT);

    // Dispatch rejects both a null handle and a null out-parameter.
    bool sent = false;
    REQUIRE(nst_dispatch(nullptr, &sent) == NST_STATUS_INVALID_ARGUMENT);
    REQUIRE(nst_dispatch(c_nst, nullptr) == NST_STATUS_INVALID_ARGUMENT);

    // Release helpers reject a null device handle even when the object is valid.
    nst_reading_t *reading = nullptr;
    REQUIRE(nst_device_acquire_reading(c_nst.Device(), 1, NST_PRECISION_INT16, 0, &reading) == NST_STATUS_OK);
    REQUIRE(nst_device_release_reading(nullptr, reading) == NST_STATUS_INVALID_ARGUMENT);
    // A valid reading with a null window is rejected (the !window_reading side).
    REQUIRE(nst_reading_add_window(reading, nullptr) == NST_STATUS_INVALID_ARGUMENT);
    REQUIRE(nst_device_release_reading(c_nst.Device(), reading) == NST_STATUS_OK);

    REQUIRE(nst_device_acquire_snapshot(c_nst.Device(), nullptr) == NST_STATUS_INVALID_ARGUMENT);
    nst_snapshot_t *snapshot = nullptr;
    REQUIRE(nst_device_acquire_snapshot(c_nst.Device(), &snapshot) == NST_STATUS_OK);
    REQUIRE(nst_device_release_snapshot(nullptr, snapshot) == NST_STATUS_INVALID_ARGUMENT);
    REQUIRE(nst_device_release_snapshot(c_nst.Device(), snapshot) == NST_STATUS_OK);
}

TEST_CASE("C wrapper API - sensor with invalid unit kind is rejected", "[c-api][wrapper][manifest]")
{
    NstTestFixture fixture(use_fake_transport);
    CNstView c_nst(fixture.nst);
    REQUIRE(nst_config_set_active(c_nst, true) == NST_STATUS_OK);
    REQUIRE(nst_config_set_endpoint_url(c_nst, "fake://c-bad-unit") == NST_STATUS_OK);

    nst_sensor_info_t sensor{};
    sensor.sensor_id = 42;
    sensor.unit.kind = static_cast<nst_sensor_unit_kind_t>(999);
    REQUIRE(nst_device_add_sensor(c_nst.Device(), &sensor) == NST_STATUS_INVALID_ARGUMENT);
}

TEST_CASE("get_current_timestamp_ms returns a nonzero timestamp", "[utils]")
{
    REQUIRE(nst::get_current_timestamp_ms() > 0);
}

TEST_CASE("Nst - Complete UDP workflow integration test", "[nst][integration]")
{
    NstTestFixture fixture;
    // Configure the system
    fixture.nst->SetConfig(ConfigKey::ACTIVE, true);
    // Use explicit IPv4 loopback to avoid intermittent localhost->IPv6 (::1) resolution mismatching the IPv4 UDP listener in this test.
    fixture.nst->SetConfig(ConfigKey::ENDPOINT_URL, std::string("udp://127.0.0.1:" + std::to_string(port)));
    // Error string
    std::string error;

    SECTION("Full UDP timeseries workflow with timeseries payload")
    {
        // Start the UDP listener thread
        std::vector<uint8_t> data;
        std::mutex mtx;
        std::condition_variable cv;
        bool ready = false;
        std::thread listener_thread(udp_listener, port, std::ref(data), std::ref(mtx), std::ref(cv), std::ref(ready), std::ref(error));
        // Wait for the listener to be ready
        {
            std::unique_lock lock(mtx);
            cv.wait(lock, [&ready] { return ready; });
        }

        // Create reading
        Reading *voltage_reading = fixture.device->AcquireReading(0x000B, Nst::Precision::INT16);

        // Add some measurement values
        voltage_reading->AddValue(static_cast<int16_t>(230));
        voltage_reading->AddValue(static_cast<int16_t>(232));
        voltage_reading->AddValue(static_cast<int16_t>(234));
        voltage_reading->AddValue(static_cast<int16_t>(236));

        // Capture a point-in-time snapshot; it rides in the same timeseries payload as the reading
        Snapshot *snapshot = fixture.device->AcquireSnapshot();
        snapshot->AddValue(0x000B, static_cast<int16_t>(238));
        snapshot->AddValue(0x000C, static_cast<int16_t>(240));

        // Dispatch
        REQUIRE(fixture.nst->Dispatch() == true);

        // Join the listener thread before validating the data
        listener_thread.join();

        // Release the reading and snapshot
        fixture.device->ReleaseReading(voltage_reading);
        fixture.device->ReleaseSnapshot(snapshot);

        // Check for errors
        if(!error.empty())
        {
            FAIL(error);
        }

        // Validate the data (timeseries payload now carries the reading plus the snapshot)
        REQUIRE(data.size() > sizeof(ContainerHeader) + sizeof(PayloadHeader));
        const auto data_size = data.size() - sizeof(ContainerHeader) - sizeof(PayloadHeader);
        REQUIRE(data_size <= std::numeric_limits<uint16_t>::max());
        int offset = 0;
        // Container header                               | TEL             | 1  |
        std::vector<uint8_t> expected_container_header = { 0x54, 0x45, 0x4C, 0x01 };
        for(size_t i = 0; i < expected_container_header.size(); ++i, ++offset)
        {
            REQUIRE(data[offset] == expected_container_header[i]);
        }
        // Payload header                               | IANA ID               | Type ID               | Size          |
        std::vector<uint8_t> expected_payload_header = { 0x7F, 0xA6, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, static_cast<uint8_t>(data_size), static_cast<uint8_t>(data_size >> 8) };
        for(size_t i = 0; i < expected_payload_header.size(); ++i, ++offset)
        {
            REQUIRE(data[offset] == expected_payload_header[i]);
        }
        // Payload size
        uint16_t payload_size = data[offset - 1] << 8 | data[offset - 2];
        REQUIRE(payload_size == data_size);
        const auto *timeseries = parse_timeseries_payload(data);
        REQUIRE(timeseries->readings()->size() == 1);
        const auto *reading = timeseries->readings()->Get(0);
        REQUIRE(reading->sensor_id() == 0x000B);
        const auto *values = reading->instances_as_InstanceReadingsArrayInt16()->items()->Get(0)->values();
        REQUIRE(values->size() == 4);
        for(flatbuffers::uoffset_t i = 0; i < values->size(); ++i)
            CHECK(values->Get(i) == static_cast<int16_t>(230 + 2 * i));
        REQUIRE(timeseries->snapshots()->size() == 1);
        const auto *snapshot_readings = timeseries->snapshots()->Get(0)->readings();
        REQUIRE(snapshot_readings->size() == 2);
        CHECK(snapshot_readings->Get(0)->sensor_id() == 0x000B);
        CHECK(snapshot_readings->Get(0)->value_as_SnapshotValueInt16()->value() == 238);
        CHECK(snapshot_readings->Get(1)->sensor_id() == 0x000C);
        CHECK(snapshot_readings->Get(1)->value_as_SnapshotValueInt16()->value() == 240);
    }

    SECTION("Full UDP timeseries workflow with raw payloads")
    {
        // Start the UDP listener thread
        std::vector<uint8_t> data;
        std::mutex mtx;
        std::condition_variable cv;
        bool ready = false;
        std::thread listener_thread(udp_listener, port, std::ref(data), std::ref(mtx), std::ref(cv), std::ref(ready), std::ref(error));
        // Wait for the listener to be ready
        {
            std::unique_lock lock(mtx);
            cv.wait(lock, [&ready] { return ready; });
        }

        // Create raw payload
        const uint8_t data_size = 100;
        std::string payload_data(data_size, 'A');
        std::unique_ptr<uint8_t[]> payload_data_ptr(new uint8_t[payload_data.size()]);
        memcpy(payload_data_ptr.get(), payload_data.c_str(), payload_data.size());

        // Sample values for iana_id and payload_type_id that are less than 256 so they fit in one byte
        uint8_t iana_id = 255;
        uint8_t payload_type_id = 187;

        // Add raw payload
        fixture.nst->AddRawPayload(iana_id, payload_type_id, payload_data_ptr.get(), static_cast<uint16_t>(data_size));
        REQUIRE(fixture.nst->Dispatch());

        // Join the listener thread before validating the data
        listener_thread.join();

        // Check for errors
        if(!error.empty())
        {
            FAIL(error);
        }

        // Validate the data
        size_t header_size = sizeof(ContainerHeader) + sizeof(PayloadHeader);
        REQUIRE(data.size() == data_size + header_size);
        int offset = 0;
        // Container header                               | TEL             | 1  |
        std::vector<uint8_t> expected_container_header = { 0x54, 0x45, 0x4C, 0x01 };
        for(size_t i = 0; i < expected_container_header.size(); ++i, ++offset)
        {
            REQUIRE(data[offset] == expected_container_header[i]);
        }
        // Payload header                               | IANA ID                  | Type ID                          | Size          |
        std::vector<uint8_t> expected_payload_header = { iana_id, 0x00, 0x00, 0x00, payload_type_id, 0x00, 0x00, 0x00, data_size, 0x00 };
        for(size_t i = 0; i < expected_payload_header.size(); ++i, ++offset)
        {
            REQUIRE(data[offset] == expected_payload_header[i]);
        }
        // Payload size
        uint16_t payload_size = data[offset - 1] << 8 | data[offset - 2];
        REQUIRE(payload_size == data_size);

        // Payload data
        std::vector<uint8_t> expected_payload_data(data_size, 'A');
        for(size_t i = 0; i < expected_payload_data.size(); ++i, ++offset)
        {
            REQUIRE(data[offset] == expected_payload_data[i]);
        }
    }
}

TEST_CASE("Timeseries non-uniform start_ms alignment", "[nst][timeseries][start_ms_alignment]")
{
    NstTestFixture fixture(use_fake_transport);
    fixture.nst->SetConfig(ConfigKey::ACTIVE, true);
    fixture.nst->SetConfig(ConfigKey::ENDPOINT_URL, std::string("fake://timeseries-alignment"));

    auto assert_alignment = [&](Nst::Precision precision, nst::protocol::InstanceReadings expected_type)
    {
        const TimeseriesCapture capture = capture_timeseries_packet(fixture.nst, fixture.device, *fixture.fake_transport, precision);
        const nst::protocol::Timeseries *timeseries = parse_timeseries_payload(capture.packet);

        REQUIRE(timeseries != nullptr);
        REQUIRE(timeseries->readings() != nullptr);
        REQUIRE(timeseries->readings()->size() == 1);

        const nst::protocol::Reading *reading = timeseries->readings()->Get(0);
        REQUIRE(reading != nullptr);
        REQUIRE(reading->instances_type() == expected_type);

        if(expected_type == nst::protocol::InstanceReadings_InstanceReadingsArrayInt16)
        {
            verify_aligned_start_ms_and_offsets(reading->instances_as_InstanceReadingsArrayInt16(), capture.before_add_ms, capture.after_add_ms);
        }
        else if(expected_type == nst::protocol::InstanceReadings_InstanceReadingsArrayFloat32)
        {
            verify_aligned_start_ms_and_offsets(reading->instances_as_InstanceReadingsArrayFloat32(), capture.before_add_ms, capture.after_add_ms);
        }
        else
        {
            verify_aligned_start_ms_and_offsets(reading->instances_as_InstanceReadingsArrayFloat64(), capture.before_add_ms, capture.after_add_ms);
        }
    };

    SECTION("INT16 non-uniform reading uses aligned start_ms")
    {
        assert_alignment(Nst::Precision::INT16, nst::protocol::InstanceReadings_InstanceReadingsArrayInt16);
    }

    SECTION("FLOAT32 non-uniform reading uses aligned start_ms")
    {
        assert_alignment(Nst::Precision::FLOAT32, nst::protocol::InstanceReadings_InstanceReadingsArrayFloat32);
    }

    SECTION("FLOAT64 non-uniform reading uses aligned start_ms")
    {
        assert_alignment(Nst::Precision::FLOAT64, nst::protocol::InstanceReadings_InstanceReadingsArrayFloat64);
    }
}

TEST_CASE("Coverage - Non-uniform readings split on 16-bit timestamp offset overflow", "[nst][coverage][timeseries]")
{
    NstTestFixture fixture(use_fake_transport);
    fixture.nst->SetConfig(ConfigKey::ENDPOINT_URL, std::string("fake://timeseries"));

    Reading *reading = fixture.device->AcquireReading(0x000D, Nst::Precision::FLOAT32);
    {
        TimestampOverrideGuard timestamps{ 0, std::numeric_limits<uint16_t>::max() + 1ULL };
        reading->AddValue(1.25f);
        reading->AddValue(2.5f);
    }

    const std::vector<uint8_t> packet = NstUnitTest::CallBuildPacket(fixture.nst);
    const nst::protocol::Timeseries *timeseries = parse_timeseries_payload(packet);

    REQUIRE(timeseries != nullptr);
    REQUIRE(timeseries->readings() != nullptr);
    REQUIRE(timeseries->readings()->size() == 1);

    const nst::protocol::Reading *parsed_reading = timeseries->readings()->Get(0);
    REQUIRE(parsed_reading != nullptr);
    REQUIRE(parsed_reading->instances_type() == nst::protocol::InstanceReadings_InstanceReadingsArrayFloat32);

    const auto *readings_array = parsed_reading->instances_as_InstanceReadingsArrayFloat32();
    REQUIRE(readings_array != nullptr);
    REQUIRE(readings_array->items() != nullptr);
    REQUIRE(readings_array->items()->size() == 2);

    const auto *first = readings_array->items()->Get(0);
    REQUIRE(first->start_ms() == 0);
    REQUIRE(first->interval_ms() == 0);
    REQUIRE(first->time_offsets()->size() == 1);
    REQUIRE(first->time_offsets()->Get(0) == 0);
    REQUIRE(first->values()->size() == 1);
    REQUIRE(first->values()->Get(0) == 1.25f);

    const auto *second = readings_array->items()->Get(1);
    REQUIRE(second->start_ms() == std::numeric_limits<uint16_t>::max() + 1ULL);
    REQUIRE(second->interval_ms() == 0);
    REQUIRE(second->time_offsets()->size() == 1);
    REQUIRE(second->time_offsets()->Get(0) == 0);
    REQUIRE(second->values()->size() == 1);
    REQUIRE(second->values()->Get(0) == 2.5f);

    fixture.device->ReleaseReading(reading);
}

// ============================================================================
// Negative Tests - Boundary Values
// ============================================================================

TEST_CASE("Negative - INT16 boundary values", "[nst][negative][boundary]")
{
    NstTestFixture fixture;
    fixture.nst->SetConfig(ConfigKey::ENDPOINT_URL, std::string("udp://127.0.0.1:" + std::to_string(port)));

    SECTION("INT16_MIN value")
    {
        Reading *reading = fixture.device->AcquireReading(0x000E, Nst::Precision::INT16);
        reading->AddValue(std::numeric_limits<int16_t>::min());
        fixture.device->ReleaseReading(reading);
    }

    SECTION("INT16_MAX value")
    {
        Reading *reading = fixture.device->AcquireReading(0x000E, Nst::Precision::INT16);
        reading->AddValue(std::numeric_limits<int16_t>::max());
        fixture.device->ReleaseReading(reading);
    }

    SECTION("INT16 zero value")
    {
        Reading *reading = fixture.device->AcquireReading(0x000E, Nst::Precision::INT16);
        reading->AddValue(static_cast<int16_t>(0));
        fixture.device->ReleaseReading(reading);
    }

    SECTION("INT16 negative one")
    {
        Reading *reading = fixture.device->AcquireReading(0x000E, Nst::Precision::INT16);
        reading->AddValue(static_cast<int16_t>(-1));
        fixture.device->ReleaseReading(reading);
    }
}

TEST_CASE("Negative - Float special values", "[nst][negative][boundary]")
{
    NstTestFixture fixture;
    fixture.nst->SetConfig(ConfigKey::ENDPOINT_URL, std::string("udp://127.0.0.1:" + std::to_string(port)));

    SECTION("FLOAT32 NaN")
    {
        Reading *reading = fixture.device->AcquireReading(0x000F, Nst::Precision::FLOAT32);
        reading->AddValue(std::numeric_limits<float>::quiet_NaN());
        fixture.device->ReleaseReading(reading);
    }

    SECTION("FLOAT32 positive infinity")
    {
        Reading *reading = fixture.device->AcquireReading(0x0010, Nst::Precision::FLOAT32);
        reading->AddValue(std::numeric_limits<float>::infinity());
        fixture.device->ReleaseReading(reading);
    }

    SECTION("FLOAT32 negative infinity")
    {
        Reading *reading = fixture.device->AcquireReading(0x0011, Nst::Precision::FLOAT32);
        reading->AddValue(-std::numeric_limits<float>::infinity());
        fixture.device->ReleaseReading(reading);
    }

    SECTION("FLOAT32 denormalized min")
    {
        Reading *reading = fixture.device->AcquireReading(0x0012, Nst::Precision::FLOAT32);
        reading->AddValue(std::numeric_limits<float>::denorm_min());
        fixture.device->ReleaseReading(reading);
    }

    SECTION("FLOAT64 NaN")
    {
        Reading *reading = fixture.device->AcquireReading(0x0013, Nst::Precision::FLOAT64);
        reading->AddValue(std::numeric_limits<double>::quiet_NaN());
        fixture.device->ReleaseReading(reading);
    }

    SECTION("FLOAT64 positive infinity")
    {
        Reading *reading = fixture.device->AcquireReading(0x0014, Nst::Precision::FLOAT64);
        reading->AddValue(std::numeric_limits<double>::infinity());
        fixture.device->ReleaseReading(reading);
    }

    SECTION("FLOAT64 negative infinity")
    {
        Reading *reading = fixture.device->AcquireReading(0x0015, Nst::Precision::FLOAT64);
        reading->AddValue(-std::numeric_limits<double>::infinity());
        fixture.device->ReleaseReading(reading);
    }

    SECTION("FLOAT64 denormalized min")
    {
        Reading *reading = fixture.device->AcquireReading(0x0016, Nst::Precision::FLOAT64);
        reading->AddValue(std::numeric_limits<double>::denorm_min());
        fixture.device->ReleaseReading(reading);
    }

    SECTION("FLOAT32 max and lowest values")
    {
        Reading *reading = fixture.device->AcquireReading(0x0017, Nst::Precision::FLOAT32);
        reading->AddValue(std::numeric_limits<float>::max());
        reading->AddValue(std::numeric_limits<float>::lowest());
        fixture.device->ReleaseReading(reading);
    }

    SECTION("FLOAT64 max and lowest values")
    {
        Reading *reading = fixture.device->AcquireReading(0x0018, Nst::Precision::FLOAT64);
        reading->AddValue(std::numeric_limits<double>::max());
        reading->AddValue(std::numeric_limits<double>::lowest());
        fixture.device->ReleaseReading(reading);
    }
}

// ============================================================================
// Negative Tests - Invalid Input
// ============================================================================

TEST_CASE("Boundary - Zero and maximum sensor IDs", "[nst][input]")
{
    NstTestFixture fixture;
    fixture.nst->SetConfig(ConfigKey::ENDPOINT_URL, std::string("udp://127.0.0.1:" + std::to_string(port)));

    SECTION("Zero sensor ID is accepted")
    {
        Reading *reading = fixture.device->AcquireReading(0, Nst::Precision::FLOAT32);
        REQUIRE(reading != nullptr);
        reading->AddValue(1.0f);
        fixture.device->ReleaseReading(reading);
    }

    SECTION("Maximum int32 sensor ID works")
    {
        Reading *reading = fixture.device->AcquireReading(std::numeric_limits<int32_t>::max(), Nst::Precision::FLOAT32);
        REQUIRE(reading != nullptr);
        reading->AddValue(1.0f);
        fixture.device->ReleaseReading(reading);
    }
}

TEST_CASE("Negative - Wrong variant type for SetConfig", "[nst][negative][config]")
{
    NstTestFixture fixture;

    SECTION("String value for ACTIVE key throws")
    {
        REQUIRE_THROWS(fixture.nst->SetConfig(ConfigKey::ACTIVE, std::string("not_a_bool")));
    }

    SECTION("Bool value for ENDPOINT_URL key throws")
    {
        REQUIRE_THROWS(fixture.nst->SetConfig(ConfigKey::ENDPOINT_URL, true));
    }

    SECTION("Double value for ACTIVE key throws")
    {
        REQUIRE_THROWS(fixture.nst->SetConfig(ConfigKey::ACTIVE, 3.14));
    }
}

TEST_CASE("Negative - Operations without endpoint", "[nst][negative][state]")
{
    NstTestFixture fixture;

    SECTION("Dispatch without endpoint when active")
    {
        fixture.nst->SetConfig(ConfigKey::ACTIVE, true);
        REQUIRE(fixture.nst->Dispatch() == false);
    }

    SECTION("Dispatch without endpoint when inactive")
    {
        fixture.nst->SetConfig(ConfigKey::ACTIVE, false);
        REQUIRE(fixture.nst->Dispatch() == false);
    }
}

TEST_CASE("Negative - Dispatch with data but no transport", "[nst][negative][dispatch]")
{
    NstTestFixture fixture;
    fixture.nst->SetConfig(ConfigKey::ACTIVE, true);

    Reading *reading = fixture.device->AcquireReading(0x0019, Nst::Precision::FLOAT32);
    WindowReading window{};
    window.start_ms = 1000;
    window.end_ms = 2000;
    window.nsamples = 1;
    window.min = 25.0;
    window.max = 25.0;
    window.average = 25.0;
    REQUIRE_THROWS(reading->AddWindowReading(window));

    REQUIRE(fixture.nst->Dispatch() == false);
    fixture.device->ReleaseReading(reading);
}

TEST_CASE("Negative - NetworkTransport payload exceeds packet size", "[nst][negative][transport]")
{
    auto transport = NetworkTransport::Create("udp://127.0.0.1:" + std::to_string(port));
    REQUIRE(transport != nullptr);

    transport->SetPacketSize(sizeof(ContainerHeader) + sizeof(PayloadHeader) + 1);
    uint8_t data[] = { 0x00, 0x00 };
    REQUIRE_FALSE(transport->AddPayload(1, 1, data, sizeof(data)));
    REQUIRE(transport->AddPayload(1, 1, data, 1));
}

TEST_CASE("NetworkTransport scheme matching is case-insensitive", "[nst][transport]")
{
    auto udp = NetworkTransport::Create("UdP://127.0.0.1:" + std::to_string(port));
    REQUIRE(udp != nullptr);

    REQUIRE_THROWS_WITH(NetworkTransport::Create("GrPc://127.0.0.1:" + std::to_string(port)), Catch::Matchers::ContainsSubstring("unimplemented"));
    REQUIRE_THROWS_WITH(NetworkTransport::Create("MqTt://127.0.0.1:" + std::to_string(port)), Catch::Matchers::ContainsSubstring("unimplemented"));
#ifdef NST_DISABLE_QUIC
    REQUIRE_THROWS_WITH(NetworkTransport::Create("QuIc://127.0.0.1:" + std::to_string(port)), Catch::Matchers::ContainsSubstring("unsupported protocol: quic"));
#endif
}

TEST_CASE("Coverage - UDP transport constructor failure paths", "[nst][coverage][transport]")
{
    SECTION("Name resolution failure throws")
    {
        REQUIRE_THROWS_WITH(NetworkTransportUDP(UdpRemote("", port), {}), Catch::Matchers::ContainsSubstring("failed to resolve address"));
    }

    SECTION("Socket creation failure throws")
    {
        const std::string uri = "udp://127.0.0.1:" + std::to_string(port);
        std::unique_ptr<NetworkTransport> transport;
        std::string message;
        {
            NoFileLimitGuard guard;
            REQUIRE(guard.LimitToStandardStreams());

            try
            {
                transport = NetworkTransport::Create(uri);
            }
            catch(const std::exception &e)
            {
                message = e.what();
            }
        }
        REQUIRE_THAT(message, Catch::Matchers::ContainsSubstring("failed to create socket"));
    }
}

TEST_CASE("Coverage - UDP send failure path", "[nst][coverage][transport]")
{
    NetworkTransportUDP transport(UdpRemote("255.255.255.255", port), {});
    const uint8_t byte = 0x42;

    REQUIRE(transport.AddPayload(1, 1, &byte, sizeof(byte)));
    REQUIRE_THROWS_WITH(transport.DispatchPayloads(), Catch::Matchers::ContainsSubstring("failed to send data"));
}

TEST_CASE("Coverage - UDP incomplete send path", "[nst][coverage][transport]")
{
    NetworkTransportUDP transport(UdpRemote("127.0.0.1", port), {});
    const uint8_t data[] = { 0x42, 0x24 };

    REQUIRE(transport.AddPayload(1, 1, data, sizeof(data)));
    ShortSendGuard short_send;
    REQUIRE_THROWS_WITH(transport.DispatchPayloads(), Catch::Matchers::ContainsSubstring("incomplete send"));
}

TEST_CASE("Coverage - Dispatch reports raw payloads that exceed packet size", "[nst][coverage]")
{
    NstTestFixture fixture(use_fake_transport);
    fixture.nst->SetConfig(ConfigKey::ACTIVE, true);
    fixture.nst->SetConfig(ConfigKey::ENDPOINT_URL, std::string("fake://raw-payload"));
    constexpr uint64_t kPacketSize = 20;
    fixture.nst->SetConfig(ConfigKey::TRANSPORT_PACKET_SIZE, kPacketSize);

    const uint16_t payload_size = 10;
    auto data = std::make_unique<uint8_t[]>(payload_size);
    memset(data.get(), 0xAB, payload_size);
    REQUIRE_THROWS_WITH(fixture.nst->AddRawPayload(1, 1, data.get(), payload_size), Catch::Matchers::ContainsSubstring("raw payload cannot fit in one packet"));
    REQUIRE_FALSE(fixture.nst->Dispatch());
}

TEST_CASE("Negative - Raw payload edge cases", "[nst][negative][payload]")
{
    NstTestFixture fixture;
    fixture.nst->SetConfig(ConfigKey::ENDPOINT_URL, std::string("udp://127.0.0.1:" + std::to_string(port)));

    SECTION("Payload size 1 byte")
    {
        auto data = std::make_unique<uint8_t[]>(1);
        data[0] = 0xFF;
        fixture.nst->AddRawPayload(1, 1, data.get(), 1);
    }

    SECTION("Max uint32 IANA ID")
    {
        auto data = std::make_unique<uint8_t[]>(1);
        data[0] = 0x01;
        fixture.nst->AddRawPayload(std::numeric_limits<uint32_t>::max(), 1, data.get(), 1);
    }

    SECTION("Max uint32 payload type ID")
    {
        auto data = std::make_unique<uint8_t[]>(1);
        data[0] = 0x01;
        fixture.nst->AddRawPayload(1, std::numeric_limits<uint32_t>::max(), data.get(), 1);
    }
}

TEST_CASE("Negative - Double release of reading", "[nst][negative][lifecycle]")
{
    NstTestFixture fixture;

    SECTION("Release same reading twice throws exception")
    {
        Reading *reading = fixture.device->AcquireReading(0x001A, Nst::Precision::FLOAT32);
        REQUIRE(reading != nullptr);
        fixture.device->ReleaseReading(reading);
        REQUIRE_THROWS(fixture.device->ReleaseReading(reading));
    }
}

TEST_CASE("Negative - Operations after deactivation", "[nst][negative][state]")
{
    NstTestFixture fixture;
    fixture.nst->SetConfig(ConfigKey::ENDPOINT_URL, std::string("udp://127.0.0.1:" + std::to_string(port)));

    SECTION("Dispatch after deactivation does not send")
    {
        fixture.nst->SetConfig(ConfigKey::ACTIVE, true);

        Reading *reading = fixture.device->AcquireReading(0x001B, Nst::Precision::FLOAT32);
        reading->AddValue(42.0f);

        fixture.nst->SetConfig(ConfigKey::ACTIVE, false);
        fixture.nst->Dispatch();

        fixture.device->ReleaseReading(reading);
    }
}

// ============================================================================
// Positive Tests - Full Lifecycle
// ============================================================================

TEST_CASE("Positive - Sequential dispatches", "[nst][positive][lifecycle]")
{
    NstTestFixture fixture;
    fixture.nst->SetConfig(ConfigKey::ACTIVE, true);
    fixture.nst->SetConfig(ConfigKey::ENDPOINT_URL, std::string("udp://127.0.0.1:" + std::to_string(port)));

    SECTION("Multiple dispatches in sequence")
    {
        Reading *reading = fixture.device->AcquireReading(0x001C, Nst::Precision::FLOAT32);

        reading->AddValue(1.0f);
        fixture.nst->Dispatch();

        reading->AddValue(2.0f);
        fixture.nst->Dispatch();

        reading->AddValue(3.0f);
        fixture.nst->Dispatch();

        fixture.device->ReleaseReading(reading);
    }
}

TEST_CASE("Positive - Window readings with all precision types", "[nst][positive][window]")
{
    NstTestFixture fixture;
    fixture.nst->SetConfig(ConfigKey::ENDPOINT_URL, std::string("udp://127.0.0.1:" + std::to_string(port)));

    WindowReading window;
    window.start_ms = 5000;
    window.end_ms = 6000;
    window.nsamples = 50;
    window.min = -10.0;
    window.max = 100.0;
    window.average = 45.0;

    SECTION("Window reading with INT16 precision")
    {
        Reading *reading = fixture.device->AcquireReading(0x001D, Nst::Precision::INT16);
        reading->AddValue(static_cast<int16_t>(42));
        reading->AddWindowReading(window);
        fixture.device->ReleaseReading(reading);
    }

    SECTION("Window reading with UINT16 precision")
    {
        Reading *reading = fixture.device->AcquireReading(0x0020, Nst::Precision::UINT16);
        reading->AddValue(static_cast<uint16_t>(42));
        reading->AddWindowReading(window);
        fixture.device->ReleaseReading(reading);
    }

    SECTION("Window reading with FLOAT32 precision")
    {
        Reading *reading = fixture.device->AcquireReading(0x001E, Nst::Precision::FLOAT32);
        reading->AddValue(42.0f);
        reading->AddWindowReading(window);
        fixture.device->ReleaseReading(reading);
    }

    SECTION("Window reading with FLOAT64 precision")
    {
        Reading *reading = fixture.device->AcquireReading(0x001F, Nst::Precision::FLOAT64);
        reading->AddValue(42.0);
        reading->AddWindowReading(window);
        fixture.device->ReleaseReading(reading);
    }
}

TEST_CASE("Positive - Mixed timeseries and raw payloads", "[nst][positive][mixed]")
{
    NstTestFixture fixture;
    fixture.nst->SetConfig(ConfigKey::ACTIVE, true);
    fixture.nst->SetConfig(ConfigKey::ENDPOINT_URL, std::string("udp://127.0.0.1:" + std::to_string(port)));

    SECTION("Timeseries and raw payload in single dispatch")
    {
        Reading *reading = fixture.device->AcquireReading(0x0020, Nst::Precision::FLOAT32);
        reading->AddValue(99.9f);

        const size_t payload_size = 16;
        auto payload_data = std::make_unique<uint8_t[]>(payload_size);
        for(size_t i = 0; i < payload_size; ++i)
            payload_data[i] = static_cast<uint8_t>(i);

        fixture.nst->AddRawPayload(5703, 100, payload_data.get(), static_cast<uint16_t>(payload_size));
        fixture.nst->Dispatch();
        fixture.device->ReleaseReading(reading);
    }
}

TEST_CASE("Positive - Reconfiguration workflow", "[nst][positive][reconfig]")
{
    NstTestFixture fixture;
    fixture.nst->SetConfig(ConfigKey::ACTIVE, true);
    fixture.nst->SetConfig(ConfigKey::ENDPOINT_URL, std::string("udp://127.0.0.1:" + std::to_string(port)));

    SECTION("Change endpoint and re-dispatch")
    {
        Reading *reading = fixture.device->AcquireReading(0x0021, Nst::Precision::FLOAT32);
        reading->AddValue(1.0f);
        fixture.nst->Dispatch();

        fixture.nst->SetConfig(ConfigKey::ENDPOINT_URL, std::string("udp://127.0.0.1:" + std::to_string(port)));

        reading->AddValue(2.0f);
        fixture.nst->Dispatch();

        fixture.device->ReleaseReading(reading);
    }
}

TEST_CASE("Positive - Multiple concurrent Nst instances", "[nst][positive][instances]")
{
    SECTION("Two independent instances operate without interference")
    {
        auto nst1 = Nst::Create();
        auto nst2 = Nst::Create();

        REQUIRE(nst1 != nullptr);
        REQUIRE(nst2 != nullptr);

        nst1->SetConfig(ConfigKey::ENDPOINT_URL, std::string("udp://127.0.0.1:" + std::to_string(port)));
        nst2->SetConfig(ConfigKey::ENDPOINT_URL, std::string("udp://127.0.0.1:" + std::to_string(port)));

        nst1->SetConfig(ConfigKey::ACTIVE, true);
        nst2->SetConfig(ConfigKey::ACTIVE, true);
        Device *device1 = nst1->AddDevice(kTestDeviceIanaId, kTestDeviceSchemaId, kTestDeviceId);
        Device *device2 = nst2->AddDevice(kTestDeviceIanaId, kTestDeviceSchemaId, kTestDeviceId);

        Reading *r1 = device1->AcquireReading(0x0022, Nst::Precision::FLOAT32);
        Reading *r2 = device2->AcquireReading(0x0023, Nst::Precision::INT16);

        r1->AddValue(100.0f);
        r2->AddValue(static_cast<int16_t>(200));

        nst1->Dispatch();
        nst2->Dispatch();

        device1->ReleaseReading(r1);
        device2->ReleaseReading(r2);
    }
}

TEST_CASE("Positive - Many readings stress test", "[nst][positive][stress]")
{
    NstTestFixture fixture;
    fixture.nst->SetConfig(ConfigKey::ENDPOINT_URL, std::string("udp://127.0.0.1:" + std::to_string(port)));

    SECTION("Create and populate many readings")
    {
        constexpr int NUM_READINGS = 50;
        std::vector<Reading *> readings;
        readings.reserve(NUM_READINGS);

        for(int i = 0; i < NUM_READINGS; ++i)
        {
            auto sensor_id = static_cast<int32_t>(i + 1);
            Reading *r = fixture.device->AcquireReading(sensor_id, Nst::Precision::FLOAT32);
            REQUIRE(r != nullptr);
            r->AddValue(static_cast<float>(i) * 1.5f);
            readings.push_back(r);
        }

        for(auto *r : readings)
            fixture.device->ReleaseReading(r);
    }
}

TEST_CASE("Positive - Many values per reading", "[nst][positive][stress]")
{
    NstTestFixture fixture;
    fixture.nst->SetConfig(ConfigKey::ENDPOINT_URL, std::string("udp://127.0.0.1:" + std::to_string(port)));

    SECTION("Add many values to a single reading")
    {
        Reading *reading = fixture.device->AcquireReading(0x0024, Nst::Precision::INT16);

        for(int16_t i = 0; i < 500; ++i)
            reading->AddValue(i);

        fixture.device->ReleaseReading(reading);
    }
}

// ============================================================================
// Coverage Tests - Uncovered Code Paths
// ============================================================================

TEST_CASE("Coverage - AcquireReading with Precision::COUNT throws", "[nst][coverage]")
{
    NstTestFixture fixture;
    REQUIRE_THROWS(fixture.device->AcquireReading(0x0025, Nst::Precision::COUNT));
}

TEST_CASE("Coverage - SetConfig same endpoint URL is no-op", "[nst][coverage]")
{
    NstTestFixture fixture(use_fake_transport);
    std::string url = "fake://same-endpoint";

    fixture.nst->SetConfig(ConfigKey::ENDPOINT_URL, url);
    REQUIRE(fixture.fake_transport->endpoint_url == url);
    auto val1 = fixture.nst->GetConfig(ConfigKey::ENDPOINT_URL);

    fixture.fake_transport->endpoint_url.clear();
    fixture.nst->SetConfig(ConfigKey::ENDPOINT_URL, url);
    REQUIRE(fixture.fake_transport->endpoint_url.empty());
    auto val2 = fixture.nst->GetConfig(ConfigKey::ENDPOINT_URL);

    REQUIRE(std::get<std::string>(val1) == std::get<std::string>(val2));
}

TEST_CASE("Coverage - ConfigKeyToString returns defined key names", "[nst][coverage]")
{
    REQUIRE(NstUnitTest::CallConfigKeyToString(ConfigKey::ACTIVE) == "ACTIVE");
    REQUIRE(NstUnitTest::CallConfigKeyToString(ConfigKey::ENDPOINT_URL) == "ENDPOINT_URL");
    REQUIRE(NstUnitTest::CallConfigKeyToString(ConfigKey::TRANSPORT_PACKET_SIZE) == "TRANSPORT_PACKET_SIZE");
    REQUIRE(NstUnitTest::CallConfigKeyToString(ConfigKey::MANIFEST_AUTO_SEND) == "MANIFEST_AUTO_SEND");
    REQUIRE(NstUnitTest::CallConfigKeyToString(ConfigKey::MANIFEST_INTERVAL_MS) == "MANIFEST_INTERVAL_MS");
    REQUIRE(NstUnitTest::CallConfigKeyToString(ConfigKey::TELEMETRY_AUTO_SEND) == "TELEMETRY_AUTO_SEND");
    REQUIRE(NstUnitTest::CallConfigKeyToString(ConfigKey::TELEMETRY_INTERVAL_MS) == "TELEMETRY_INTERVAL_MS");
    REQUIRE(NstUnitTest::CallConfigKeyToString(ConfigKey::DISPATCH_FAILURE_POLICY) == "DISPATCH_FAILURE_POLICY");
    REQUIRE(NstUnitTest::CallConfigKeyToString(ConfigKey::COUNT) == "UNDEFINED");
}

TEST_CASE("Coverage - Out-of-range enum values fall through private switches", "[nst][coverage]")
{
    NstTestFixture fixture;

    auto invalid_key = static_cast<ConfigKey>(static_cast<int>(ConfigKey::COUNT) + 1);
    REQUIRE_NOTHROW(fixture.nst->SetConfig(invalid_key, true));

    auto value = fixture.nst->GetConfig(invalid_key);
    REQUIRE(std::holds_alternative<bool>(value));
    REQUIRE(std::get<bool>(value) == false);

    auto invalid_precision = static_cast<Nst::Precision>(static_cast<int>(Nst::Precision::COUNT) + 1);
    REQUIRE(fixture.device->AcquireReading(0x0026, invalid_precision) == nullptr);
}

TEST_CASE("Coverage - DispatchManifest returns when inactive or transport missing", "[nst][coverage][manifest]")
{
    NstTestFixture fixture;

    REQUIRE_NOTHROW(fixture.nst->DispatchManifest());

    fixture.nst->SetConfig(ConfigKey::ACTIVE, true);
    REQUIRE_NOTHROW(fixture.nst->DispatchManifest());
}

TEST_CASE("Coverage - BuildPacket without transport throws", "[nst][coverage]")
{
    NstTestFixture fixture;

    REQUIRE_THROWS_WITH(NstUnitTest::CallBuildPacket(fixture.nst), Catch::Matchers::ContainsSubstring("transport not initialized"));
}

TEST_CASE("Coverage - Dispatch with data but no transport throws", "[nst][coverage]")
{
    NstTestFixture fixture;
    fixture.nst->SetConfig(ConfigKey::ACTIVE, true);

    Reading *reading = fixture.device->AcquireReading(0x0027, Nst::Precision::FLOAT32);
    REQUIRE_THROWS(reading->AddValue(1.0f));
    fixture.device->ReleaseReading(reading);
}

TEST_CASE("Coverage - Raw payload overflow dispatches previous payloads", "[nst][coverage][auto-dispatch]")
{
    NstTestFixture fixture(use_fake_transport);
    fixture.nst->SetConfig(ConfigKey::ACTIVE, true);
    fixture.nst->SetConfig(ConfigKey::ENDPOINT_URL, std::string("fake://raw-overflow"));

    Reading *reading = fixture.device->AcquireReading(1, Nst::Precision::INT16);
    reading->AddValue(static_cast<int16_t>(42));
    const uint8_t first_raw[] = { 0xAA };
    fixture.nst->AddRawPayload(1, 1, first_raw, sizeof(first_raw));
    const auto buffered_packet = NstUnitTest::CallBuildPacket(fixture.nst);
    fixture.nst->SetConfig(ConfigKey::TRANSPORT_PACKET_SIZE, static_cast<uint64_t>(buffered_packet.size()));

    const uint8_t second_raw[] = { 0xBB };
    fixture.nst->AddRawPayload(2, 2, second_raw, sizeof(second_raw));

    REQUIRE(fixture.fake_transport->packets.size() == 1);
    const auto first_payloads = parse_payloads(fixture.fake_transport->packets[0]);
    REQUIRE(first_payloads.size() == 2);
    REQUIRE(first_payloads[0].header.payload_type_id == PAYLOAD_TYPE_TIMESERIES_V1);
    REQUIRE(first_payloads[1].header.payload_type_id == 1);
    REQUIRE(fixture.nst->Dispatch() == true);
    REQUIRE(fixture.fake_transport->packets.size() == 2);
    const auto second_payloads = parse_payloads(fixture.fake_transport->packets[1]);
    REQUIRE(second_payloads.size() == 1);
    REQUIRE(second_payloads[0].header.payload_type_id == 2);
    fixture.device->ReleaseReading(reading);
}

TEST_CASE("Coverage - Auto-dispatch on reading value overflow", "[nst][coverage][auto-dispatch]")
{
    NstTestFixture fixture(use_fake_transport);
    fixture.nst->SetConfig(ConfigKey::ACTIVE, true);
    fixture.nst->SetConfig(ConfigKey::ENDPOINT_URL, std::string("fake://reading-overflow"));
    fixture.nst->SetConfig(ConfigKey::TRANSPORT_PACKET_SIZE, static_cast<uint64_t>(300));

    Reading *reading = fixture.device->AcquireReading(0x0028, Nst::Precision::INT16);

    for(int16_t i = 0; i < 200; ++i)
        reading->AddValue(i);

    REQUIRE(!fixture.fake_transport->packets.empty());
    fixture.device->ReleaseReading(reading);
}

TEST_CASE("Coverage - Full dispatch with each precision type", "[nst][coverage][dispatch]")
{
    NstTestFixture fixture(use_fake_transport);
    fixture.nst->SetConfig(ConfigKey::ACTIVE, true);
    fixture.nst->SetConfig(ConfigKey::ENDPOINT_URL, std::string("fake://dispatch"));

    SECTION("Dispatch INT16 timeseries")
    {
        Reading *reading = fixture.device->AcquireReading(0x0029, Nst::Precision::INT16);
        reading->AddValue(static_cast<int16_t>(100));
        reading->AddValue(static_cast<int16_t>(200));
        fixture.nst->Dispatch();
        fixture.device->ReleaseReading(reading);
    }

    SECTION("Dispatch FLOAT32 timeseries")
    {
        Reading *reading = fixture.device->AcquireReading(0x002A, Nst::Precision::FLOAT32);
        reading->AddValue(1.5f);
        reading->AddValue(2.5f);
        fixture.nst->Dispatch();
        fixture.device->ReleaseReading(reading);
    }

    SECTION("Dispatch FLOAT64 timeseries")
    {
        Reading *reading = fixture.device->AcquireReading(0x002B, Nst::Precision::FLOAT64);
        reading->AddValue(3.14159);
        reading->AddValue(2.71828);
        fixture.nst->Dispatch();
        fixture.device->ReleaseReading(reading);
    }
}

TEST_CASE("Coverage - Dispatch with empty readings skips them", "[nst][coverage][dispatch]")
{
    NstTestFixture fixture(use_fake_transport);
    fixture.nst->SetConfig(ConfigKey::ACTIVE, true);
    fixture.nst->SetConfig(ConfigKey::ENDPOINT_URL, std::string("fake://empty-readings"));

    Reading *empty_reading = fixture.device->AcquireReading(0x002C, Nst::Precision::FLOAT32);
    Reading *active_reading = fixture.device->AcquireReading(0x002D, Nst::Precision::FLOAT32);
    active_reading->AddValue(42.0f);

    fixture.nst->Dispatch();

    fixture.device->ReleaseReading(empty_reading);
    fixture.device->ReleaseReading(active_reading);
}

TEST_CASE("Coverage - RAII utility template", "[nst][coverage][raii]")
{
    SECTION("Default constructor creates empty RAII")
    {
        RAII<int> r;
        REQUIRE(r.get() == 0);
    }

    SECTION("Managed resource is cleaned up on destruction")
    {
        static int deleted_value = 0;
        deleted_value = 0;
        auto value_deleter = [](int value) { deleted_value = value; };

        {
            RAII<int> r(7, value_deleter);
            REQUIRE(r.get() == 7);
        }
        REQUIRE(deleted_value == 7);
    }

    SECTION("Move constructor transfers ownership")
    {
        static int delete_count = 0;
        static int deleted_value = 0;
        delete_count = 0;
        deleted_value = 0;
        auto counter_deleter = [](int value)
        {
            ++delete_count;
            deleted_value = value;
        };

        {
            RAII<int> source(99, counter_deleter);
            RAII<int> moved(std::move(source));

            REQUIRE(delete_count == 0);
            REQUIRE(moved.get() == 99);
            REQUIRE(source.get() == 0);
        }
        REQUIRE(delete_count == 1);
        REQUIRE(deleted_value == 99);
    }

    SECTION("Move assignment from empty destination takes ownership")
    {
        static int delete_count = 0;
        static int deleted_value = 0;
        delete_count = 0;
        deleted_value = 0;
        auto counter_deleter = [](int value)
        {
            ++delete_count;
            deleted_value = value;
        };

        {
            RAII<int> destination;
            RAII<int> source(11, counter_deleter);

            destination = std::move(source);

            REQUIRE(delete_count == 0);
            REQUIRE(destination.get() == 11);
            REQUIRE(source.get() == 0);
        }
        REQUIRE(delete_count == 1);
        REQUIRE(deleted_value == 11);
    }

    SECTION("Move assignment cleans up existing resource")
    {
        static int delete_count = 0;
        delete_count = 0;
        auto counter_deleter = [](int) { ++delete_count; };

        {
            RAII<int> r1(1, counter_deleter);
            RAII<int> r2(2, counter_deleter);

            REQUIRE(delete_count == 0);
            r1 = std::move(r2);
            REQUIRE(delete_count == 1);
            REQUIRE(r1.get() == 2);
            REQUIRE(r2.get() == 0);
        }
        REQUIRE(delete_count == 2);
    }

    SECTION("Self-assignment is safe")
    {
        static int delete_count = 0;
        delete_count = 0;
        auto counter_deleter = [](int) { ++delete_count; };

        {
            RAII<int> r(42, counter_deleter);
            auto *ptr = &r;
            *ptr = std::move(r);
            REQUIRE(r.get() == 42);
            REQUIRE(delete_count == 0);
        }
        REQUIRE(delete_count == 1);
    }
}

TEST_CASE("Coverage - Dispatch only raw payloads no timeseries", "[nst][coverage][dispatch]")
{
    NstTestFixture fixture(use_fake_transport);
    fixture.nst->SetConfig(ConfigKey::ACTIVE, true);
    fixture.nst->SetConfig(ConfigKey::ENDPOINT_URL, std::string("fake://raw-only"));

    const uint16_t payload_size = 10;
    auto data = std::make_unique<uint8_t[]>(payload_size);
    memset(data.get(), 0xCC, payload_size);
    fixture.nst->AddRawPayload(5703, 99, data.get(), payload_size);

    REQUIRE(fixture.nst->Dispatch() == true);
    REQUIRE(fixture.fake_transport->packets.size() == 1);
}

TEST_CASE("Telemetry mutation flushes before a device payload exceeds its header", "[nst][dispatch][boundary][slow]")
{
    NstTestFixture fixture(use_fake_transport, 1024 * 1024);
    fixture.nst->SetConfig(ConfigKey::ACTIVE, true);
    fixture.nst->SetConfig(ConfigKey::ENDPOINT_URL, std::string("fake://oversized-device-payload"));

    Snapshot *snapshot = fixture.device->AcquireSnapshot();
    for(int32_t sensor_id = 0; sensor_id < 5000; ++sensor_id)
        REQUIRE_NOTHROW(snapshot->AddValue(sensor_id, sensor_id));
    REQUIRE(fixture.nst->Dispatch());
    fixture.device->ReleaseSnapshot(snapshot);
    REQUIRE(fixture.fake_transport->packets.size() >= 2);
}

// ============================================================================
// Interval Mode Tests
// ============================================================================

TEST_CASE("Interval mode - AcquireReading with interval_ms", "[nst][interval]")
{
    NstTestFixture fixture;
    fixture.nst->SetConfig(ConfigKey::ENDPOINT_URL, std::string("udp://localhost:" + std::to_string(port)));

    SECTION("AcquireReading with interval_ms=0 is default offset mode")
    {
        Reading *reading = fixture.device->AcquireReading(0x002E, Nst::Precision::FLOAT32, 0);
        REQUIRE(reading != nullptr);
        fixture.device->ReleaseReading(reading);
    }

    SECTION("AcquireReading with nonzero interval_ms")
    {
        Reading *reading = fixture.device->AcquireReading(0x002F, Nst::Precision::FLOAT32, 1000);
        REQUIRE(reading != nullptr);
        fixture.device->ReleaseReading(reading);
    }

    SECTION("AcquireReading without interval_ms uses default")
    {
        Reading *reading = fixture.device->AcquireReading(0x0030, Nst::Precision::FLOAT32);
        REQUIRE(reading != nullptr);
        fixture.device->ReleaseReading(reading);
    }
}

TEST_CASE("Interval mode - AddValue with all precisions", "[nst][interval][values]")
{
    NstTestFixture fixture;
    fixture.nst->SetConfig(ConfigKey::ENDPOINT_URL, std::string("udp://localhost:" + std::to_string(port)));

    SECTION("INT16 interval mode")
    {
        Reading *reading = fixture.device->AcquireReading(0x0031, Nst::Precision::INT16, 500);
        reading->AddValue(static_cast<int16_t>(100));
        reading->AddValue(static_cast<int16_t>(200));
        reading->AddValue(static_cast<int16_t>(300));
        fixture.device->ReleaseReading(reading);
    }

    SECTION("FLOAT32 interval mode")
    {
        Reading *reading = fixture.device->AcquireReading(0x0032, Nst::Precision::FLOAT32, 1000);
        reading->AddValue(25.5f);
        reading->AddValue(26.1f);
        reading->AddValue(25.8f);
        fixture.device->ReleaseReading(reading);
    }

    SECTION("FLOAT64 interval mode")
    {
        Reading *reading = fixture.device->AcquireReading(0x0033, Nst::Precision::FLOAT64, 2000);
        reading->AddValue(3.141592653589793);
        reading->AddValue(2.718281828459045);
        reading->AddValue(1.414213562373095);
        fixture.device->ReleaseReading(reading);
    }
}

TEST_CASE("Interval mode - Dispatch", "[nst][interval][dispatch]")
{
    NstTestFixture fixture;
    fixture.nst->SetConfig(ConfigKey::ACTIVE, true);
    fixture.nst->SetConfig(ConfigKey::ENDPOINT_URL, std::string("udp://127.0.0.1:" + std::to_string(port)));

    SECTION("Dispatch with interval mode FLOAT32")
    {
        Reading *reading = fixture.device->AcquireReading(0x0034, Nst::Precision::FLOAT32, 1000);
        reading->AddValue(23.5f);
        reading->AddValue(24.1f);
        reading->AddValue(23.8f);

        fixture.nst->Dispatch();
        fixture.device->ReleaseReading(reading);
    }

    SECTION("Dispatch with interval mode INT16")
    {
        Reading *reading = fixture.device->AcquireReading(0x0035, Nst::Precision::INT16, 500);
        reading->AddValue(static_cast<int16_t>(3000));
        reading->AddValue(static_cast<int16_t>(3100));

        fixture.nst->Dispatch();
        fixture.device->ReleaseReading(reading);
    }

    SECTION("Dispatch with interval mode FLOAT64")
    {
        Reading *reading = fixture.device->AcquireReading(0x000B, Nst::Precision::FLOAT64, 100);
        reading->AddValue(1.234567890123456);
        reading->AddValue(1.234567890123457);

        fixture.nst->Dispatch();
        fixture.device->ReleaseReading(reading);
    }

    SECTION("Dispatch mixed interval and offset mode readings")
    {
        Reading *interval_reading = fixture.device->AcquireReading(0x0036, Nst::Precision::FLOAT32, 1000);
        Reading *offset_reading = fixture.device->AcquireReading(0x0037, Nst::Precision::FLOAT32);

        interval_reading->AddValue(25.0f);
        interval_reading->AddValue(26.0f);
        offset_reading->AddValue(100.0f);
        offset_reading->AddValue(101.0f);

        fixture.nst->Dispatch();

        fixture.device->ReleaseReading(interval_reading);
        fixture.device->ReleaseReading(offset_reading);
    }
}

TEST_CASE("Interval mode - All precision types dispatch with uniform interval", "[nst][interval][precision]")
{
    NstTestFixture fixture(use_fake_transport);
    fixture.nst->SetConfig(ConfigKey::ACTIVE, true);
    fixture.nst->SetConfig(ConfigKey::ENDPOINT_URL, std::string("fake://interval-precisions"));

    constexpr uint16_t kIntervalMs = 250;

    // Exercises the _intervalMs > 0 (uniform-interval) branch of ReadingP::BuildFB for every precision,
    // which the offset-mode round-trip test does not reach. The emitted reading must carry interval_ms
    // and omit per-sample time offsets.
    auto round_trip = [&](Nst::Precision precision, auto value, nst::protocol::InstanceReadings expected_type)
    {
        fixture.fake_transport->packets.clear();
        Reading *reading = fixture.device->AcquireReading(0x0046, precision, kIntervalMs);
        REQUIRE(reading != nullptr);
        reading->AddValue(value);
        reading->AddValue(value);
        fixture.nst->Dispatch();
        fixture.device->ReleaseReading(reading);

        REQUIRE(fixture.fake_transport->packets.size() == 1);
        const nst::protocol::Timeseries *timeseries = parse_timeseries_payload(fixture.fake_transport->packets[0]);
        REQUIRE(timeseries != nullptr);
        REQUIRE(timeseries->readings() != nullptr);
        REQUIRE(timeseries->readings()->size() == 1);
        const nst::protocol::Reading *parsed = timeseries->readings()->Get(0);
        REQUIRE(parsed->instances_type() == expected_type);
    };

    SECTION("INT16")
    round_trip(Nst::Precision::INT16, static_cast<int16_t>(-5), nst::protocol::InstanceReadings_InstanceReadingsArrayInt16);
    SECTION("UINT16")
    round_trip(Nst::Precision::UINT16, static_cast<uint16_t>(5), nst::protocol::InstanceReadings_InstanceReadingsArrayUint16);
    SECTION("INT32")
    round_trip(Nst::Precision::INT32, static_cast<int32_t>(-100000), nst::protocol::InstanceReadings_InstanceReadingsArrayInt32);
    SECTION("UINT32")
    round_trip(Nst::Precision::UINT32, static_cast<uint32_t>(100000), nst::protocol::InstanceReadings_InstanceReadingsArrayUint32);
    SECTION("FLOAT32")
    round_trip(Nst::Precision::FLOAT32, 1.5f, nst::protocol::InstanceReadings_InstanceReadingsArrayFloat32);
    SECTION("FLOAT64")
    round_trip(Nst::Precision::FLOAT64, 2.5, nst::protocol::InstanceReadings_InstanceReadingsArrayFloat64);
    SECTION("BYTE")
    round_trip(Nst::Precision::BYTE, static_cast<uint8_t>(200), nst::protocol::InstanceReadings_InstanceReadingsArrayByte);
    SECTION("BOOL")
    round_trip(Nst::Precision::BOOL, true, nst::protocol::InstanceReadings_InstanceReadingsArrayBool);
}

TEST_CASE("Coverage - BuildSensorManifestFB", "[nst][coverage][manifest]")
{
    NstTestFixture fixture;
    REQUIRE_NOTHROW(NstUnitTest::CallBuildSensorManifestFB(fixture.nst));
}

// ============================================================================
// Sensor Manifest API Tests
// ============================================================================

TEST_CASE("Sensor manifest - AddSensor and DispatchManifest", "[nst][manifest]")
{
    NstTestFixture fixture;
    fixture.nst->SetConfig(ConfigKey::ACTIVE, true);
    const int manifest_port = 19120;
    fixture.nst->SetConfig(ConfigKey::ENDPOINT_URL, std::string("udp://127.0.0.1:" + std::to_string(manifest_port)));

    std::vector<uint8_t> data;
    std::mutex mtx;
    std::condition_variable cv;
    bool ready = false;
    std::string error;
    std::thread listener_thread(udp_listener, manifest_port, std::ref(data), std::ref(mtx), std::ref(cv), std::ref(ready), std::ref(error));
    {
        std::unique_lock lock(mtx);
        cv.wait(lock, [&ready] { return ready; });
    }

    SensorInfo sensor;
    sensor.unit = PLDMSensorUnits::Watts;
    sensor.device_detail = DeviceDetail{ "", "", "", "TestModel", "", "", "" };
    sensor.sensor_id = 0x0001;
    fixture.device->AddSensor(std::move(sensor));
    fixture.nst->DispatchManifest();

    listener_thread.join();
    REQUIRE(error.empty());
    REQUIRE(data.size() >= sizeof(ContainerHeader) + sizeof(PayloadHeader));
    REQUIRE(data[0] == 0x54);
    REQUIRE(data[1] == 0x45);
    REQUIRE(data[2] == 0x4C);
    REQUIRE(data[3] == 0x01);
    // PayloadHeader: 4 bytes iana_id, 4 bytes payload_type_id, 2 bytes payload_size (after 4-byte container)
    uint32_t type_id = data[8] | (data[9] << 8) | (data[10] << 16) | (data[11] << 24);
    REQUIRE(type_id == PAYLOAD_TYPE_SENSOR_MANIFEST_V1);
}

TEST_CASE("Coverage - Sensor manifest empty optional fields", "[nst][coverage][manifest]")
{
    class CapturingTransport : public NetworkTransport
    {
    public:
        uint64_t GetPacketSize() const override
        {
            return packet_size;
        }

        void SetPacketSize(uint64_t size) override
        {
            packet_size = size;
        }

        uint64_t packet_size = 4096;
        std::vector<uint8_t> packet;

    protected:
        bool SendContainer(const NetworkPeer *, const uint8_t *data, uint64_t size) override
        {
            packet.assign(data, data + size);
            return true;
        }
    };

    SensorManifestManager manager;
    SensorInfo manifest_sensor;
    manifest_sensor.sensor_id = 0x0001;
    manifest_sensor.redfish_metadata = RedfishSensorMetadata{ .path = "" };
    const DeviceURN urn{ kTestDeviceIanaId, 0x00800001U, 0x0000000000000081ULL };
    manager.AddSensor(urn, std::move(manifest_sensor));

    CapturingTransport transport;
    manager.SendManifest(transport, transport.GetPacketSize());

    const size_t header_size = sizeof(ContainerHeader) + sizeof(PayloadHeader);
    REQUIRE(transport.packet.size() > header_size);
    const auto *manifest = flatbuffers::GetRoot<nst::protocol::SensorManifest>(transport.packet.data() + header_size);
    REQUIRE(manifest != nullptr);
    REQUIRE(manifest->sensors()->size() == 1);
    REQUIRE(manifest->sensors()->Get(0)->redfish_metadata() == nullptr);
}

TEST_CASE("Sensor manifest - AddSensor accepts zero sensor_id", "[nst][manifest]")
{
    NstTestFixture fixture;
    SensorInfo sensor;
    sensor.unit = PLDMSensorUnits::Watts;
    sensor.device_detail = DeviceDetail{ "", "", "", "M", "", "", "" };
    // sensor_id defaults to 0x0000, which is a valid identifier
    REQUIRE_NOTHROW(fixture.device->AddSensor(std::move(sensor)));
}

TEST_CASE("Sensor manifest - AddSensor with same sensor_id replaces", "[nst][manifest]")
{
    NstTestFixture fixture(use_fake_transport);
    fixture.nst->SetConfig(ConfigKey::ACTIVE, true);
    fixture.nst->SetConfig(ConfigKey::ENDPOINT_URL, std::string("fake://manifest-replace"));

    SensorInfo s1;
    s1.unit = PLDMSensorUnits::DegreesC;
    s1.device_detail = DeviceDetail{ "Node", "id-1", "Vendor", "ModelA", "", "", "" };
    s1.sensor_id = 0x0005;
    fixture.device->AddSensor(std::move(s1));

    SensorInfo s2;
    s2.unit = PLDMSensorUnits::Watts;
    s2.device_detail = DeviceDetail{ "Node", "id-1", "Vendor", "ModelB", "", "", "" };
    s2.sensor_id = 0x0005;
    fixture.device->AddSensor(std::move(s2));

    fixture.nst->DispatchManifest();

    REQUIRE(fixture.fake_transport->packets.size() == 1);
    const auto &packet = fixture.fake_transport->packets[0];
    const size_t header_size = sizeof(ContainerHeader) + sizeof(PayloadHeader);
    REQUIRE(packet.size() >= header_size);
    const uint8_t *payload = packet.data() + header_size;
    auto *manifest = flatbuffers::GetRoot<nst::protocol::SensorManifest>(payload);
    REQUIRE(manifest != nullptr);
    REQUIRE(manifest->sensors() != nullptr);
    REQUIRE(manifest->sensors()->size() == 1);
}

TEST_CASE("Sensor manifest - RemoveSensor", "[nst][manifest]")
{
    NstTestFixture fixture;
    fixture.nst->SetConfig(ConfigKey::ACTIVE, true);
    const int manifest_port = 19121;
    fixture.nst->SetConfig(ConfigKey::ENDPOINT_URL, std::string("udp://127.0.0.1:" + std::to_string(manifest_port)));

    SensorInfo sensor;
    sensor.unit = PLDMSensorUnits::DegreesC;
    sensor.device_detail = DeviceDetail{ "", "", "", "TempSensor", "", "", "" };
    sensor.sensor_id = 0x0007;
    int32_t id = sensor.sensor_id;
    fixture.device->AddSensor(std::move(sensor));
    fixture.nst->DispatchManifest();

    fixture.device->RemoveSensor(id);
    // After remove, DispatchManifest with empty manifest: SendBatched sends nothing when empty
    fixture.nst->DispatchManifest();
    REQUIRE_NOTHROW(fixture.nst->DispatchManifest());
}

TEST_CASE("Sensor manifest - DispatchSensorManifest sends only the given sensors of the device", "[nst][manifest]")
{
    NstTestFixture fixture(use_fake_transport);
    fixture.nst->SetConfig(ConfigKey::ACTIVE, true);
    fixture.nst->SetConfig(ConfigKey::ENDPOINT_URL, std::string("fake://partial-manifest"));
    fixture.nst->SetConfig(ConfigKey::MANIFEST_INTERVAL_MS, 60000ULL);
    fixture.nst->SetConfig(ConfigKey::MANIFEST_AUTO_SEND, true);
    Device *other = fixture.nst->AddDevice(kTestDeviceIanaId, 2, 2);
    for(int32_t id : { 1, 2, 3 })
    {
        SensorInfo sensor;
        sensor.sensor_id = id;
        fixture.device->AddSensor(sensor);
        other->AddSensor(std::move(sensor));
    }
    const auto deadline = NstUnitTest::ManifestDeadline(fixture.nst);
    REQUIRE(deadline.has_value());

    const int32_t ids[] = { 3, 1 };
    fixture.device->DispatchSensorManifest(ids, std::size(ids));

    REQUIRE(fixture.fake_transport->packets.size() == 1);
    const auto *manifest = parse_sensor_manifest_payload(fixture.fake_transport->packets[0]);
    REQUIRE(manifest->sensors()->size() == 2);
    for(flatbuffers::uoffset_t i = 0; i < 2; ++i)
    {
        REQUIRE(manifest->sensors()->Get(i)->sensor_id() == ids[i]);
        REQUIRE(manifest->sensors()->Get(i)->device_uuidv8()->namespace_().schema_id() == 0x00800001U);
    }
    REQUIRE(NstUnitTest::ManifestDeadline(fixture.nst) == deadline);
}

TEST_CASE("Sensor manifest - DispatchSensorManifest validates IDs before sending", "[nst][manifest]")
{
    NstTestFixture fixture(use_fake_transport);
    SensorInfo sensor;
    sensor.sensor_id = 1;
    fixture.device->AddSensor(std::move(sensor));
    Device *empty = fixture.nst->AddDevice(kTestDeviceIanaId, 2, 2);
    const int32_t ids[] = { 1, 99 };

    // Inactive: nothing to send, nothing to validate
    REQUIRE_NOTHROW(fixture.device->DispatchSensorManifest(ids, 1));

    fixture.nst->SetConfig(ConfigKey::ACTIVE, true);
    fixture.nst->SetConfig(ConfigKey::ENDPOINT_URL, std::string("fake://partial-manifest-errors"));
    REQUIRE_NOTHROW(fixture.device->DispatchSensorManifest(nullptr, 0));
    REQUIRE_THROWS(fixture.device->DispatchSensorManifest(nullptr, 1));
    REQUIRE_THROWS(fixture.device->DispatchSensorManifest(ids, 2));
    REQUIRE_THROWS(empty->DispatchSensorManifest(ids, 1));
    REQUIRE(fixture.fake_transport->packets.empty());
}

TEST_CASE("Sensor manifest - DispatchSensorManifest splits into multiple packets", "[nst][manifest]")
{
    NstTestFixture fixture(use_fake_transport);
    fixture.nst->SetConfig(ConfigKey::ACTIVE, true);
    fixture.nst->SetConfig(ConfigKey::ENDPOINT_URL, std::string("fake://partial-manifest-batches"));
    fixture.nst->SetConfig(ConfigKey::TRANSPORT_PACKET_SIZE, 256ULL);
    std::vector<int32_t> ids(20);
    std::iota(ids.begin(), ids.end(), 100);
    for(int32_t id : ids)
    {
        SensorInfo sensor;
        sensor.sensor_id = id;
        sensor.device_detail = DeviceDetail{ "Node", "", "", "Model", "", "", "" };
        fixture.device->AddSensor(std::move(sensor));
    }

    fixture.device->DispatchSensorManifest(ids.data(), ids.size());

    REQUIRE(fixture.fake_transport->packets.size() > 1);
    std::vector<int32_t> sent;
    for(const auto &packet : fixture.fake_transport->packets)
    {
        REQUIRE(packet.size() <= 256);
        for(const auto *entry : *parse_sensor_manifest_payload(packet)->sensors())
            sent.push_back(entry->sensor_id());
    }
    REQUIRE(sent == ids);
}

TEST_CASE("Coverage - DispatchManifest with device_detail but empty model_name throws", "[nst][coverage][manifest]")
{
    constexpr int manifest_port = 19128;
    NstTestFixture fixture;
    fixture.nst->SetConfig(ConfigKey::ACTIVE, true);
    fixture.nst->SetConfig(ConfigKey::ENDPOINT_URL, std::string("udp://127.0.0.1:" + std::to_string(manifest_port)));

    SensorInfo sensor;
    sensor.unit = PLDMSensorUnits::Watts;
    sensor.device_detail = DeviceDetail{ "T", "id", "Mfr", "", "", "", "" };
    sensor.sensor_id = 0x0001;
    fixture.device->AddSensor(std::move(sensor));
    REQUIRE_THROWS(fixture.nst->DispatchManifest());
}

TEST_CASE("Sensor manifest - DispatchManifest with Redfish metadata builds packet", "[nst][manifest]")
{
    NstTestFixture fixture(use_fake_transport);
    fixture.nst->SetConfig(ConfigKey::ACTIVE, true);
    fixture.nst->SetConfig(ConfigKey::ENDPOINT_URL, std::string("fake://redfish-manifest"));

    SensorInfo sensor;
    sensor.redfish_metadata = RedfishSensorMetadata{ .path = "https://127.0.0.1/redfish/v1/Sensors/1" };
    sensor.sensor_id = 0x0001;
    fixture.device->AddSensor(std::move(sensor));

    fixture.nst->DispatchManifest();

    REQUIRE(fixture.fake_transport->packets.size() == 1);
    const auto &packet = fixture.fake_transport->packets[0];
    const size_t header_size = sizeof(ContainerHeader) + sizeof(PayloadHeader);
    REQUIRE(packet.size() >= header_size);
    uint32_t type_id = packet[8] | (packet[9] << 8) | (packet[10] << 16) | (packet[11] << 24);
    REQUIRE(type_id == PAYLOAD_TYPE_SENSOR_MANIFEST_V1);
    const uint8_t *payload = packet.data() + header_size;
    auto *manifest = flatbuffers::GetRoot<nst::protocol::SensorManifest>(payload);
    REQUIRE(manifest != nullptr);
    REQUIRE(manifest->sensors() != nullptr);
    REQUIRE(manifest->sensors()->size() >= 1);
}

TEST_CASE("Coverage - SendManifest single sensor exceeds packet size throws", "[nst][coverage][manifest]")
{
    constexpr uint64_t kPacketSize = 64;
    NstTestFixture fixture(use_fake_transport);
    fixture.nst->SetConfig(ConfigKey::ACTIVE, true);
    fixture.nst->SetConfig(ConfigKey::ENDPOINT_URL, std::string("fake://manifest-too-large"));
    fixture.nst->SetConfig(ConfigKey::TRANSPORT_PACKET_SIZE, kPacketSize);

    SensorInfo sensor;
    sensor.unit = PLDMSensorUnits::Watts;
    sensor.device_detail = DeviceDetail{ "NodeType", "device-id-123", "ManufacturerName", "VeryLongModelNameThatExceedsPacketSize", "1.0", "SN123", "HW1" };
    sensor.sensor_id = 0x0001;
    fixture.device->AddSensor(std::move(sensor));
    REQUIRE_THROWS_WITH(fixture.nst->DispatchManifest(), Catch::Matchers::ContainsSubstring("single sensor manifest exceeds packet size"));
}

TEST_CASE("Coverage - Worker swallows SendManifest exception", "[nst][coverage][manifest]")
{
    constexpr uint64_t kSmallPacketSize = 64;
    NstTestFixture fixture(use_fake_transport);
    fixture.nst->SetConfig(ConfigKey::ACTIVE, true);
    fixture.nst->SetConfig(ConfigKey::ENDPOINT_URL, std::string("fake://manifest-thread-throws"));
    fixture.nst->SetConfig(ConfigKey::TRANSPORT_PACKET_SIZE, kSmallPacketSize);
    fixture.nst->SetConfig(ConfigKey::MANIFEST_AUTO_SEND, true);
    fixture.nst->SetConfig(ConfigKey::MANIFEST_INTERVAL_MS, 20ULL);

    SensorInfo sensor;
    sensor.unit = PLDMSensorUnits::Watts;
    sensor.device_detail = DeviceDetail{ "Node", "id", "Vendor", "LongModelNameToExceedSmallPacketSize", "", "", "" };
    sensor.sensor_id = 0x0001;
    fixture.device->AddSensor(std::move(sensor));

    const auto initial_deadline = NstUnitTest::ManifestDeadline(fixture.nst);
    REQUIRE(initial_deadline.has_value());
    REQUIRE(WaitUntil(
        [&]
        {
            const auto deadline = NstUnitTest::ManifestDeadline(fixture.nst);
            return deadline && *deadline > *initial_deadline;
        }));

    fixture.nst->SetConfig(ConfigKey::MANIFEST_AUTO_SEND, false);
    fixture.nst->SetConfig(ConfigKey::TRANSPORT_PACKET_SIZE, 4096ULL);
    REQUIRE_NOTHROW(fixture.nst->DispatchManifest());
}

TEST_CASE("Manifest deadline reset stays disarmed without eligibility", "[nst][coverage][manifest]")
{
    NstTestFixture fixture;
    fixture.nst->SetConfig(ConfigKey::MANIFEST_INTERVAL_MS, 1ULL);
    NstUnitTest::ResetManifestDeadline(fixture.nst, true);

    REQUIRE_FALSE(NstUnitTest::ManifestDeadline(fixture.nst).has_value());
}

TEST_CASE("Coverage - Worker auto-sends manifest", "[nst][coverage][manifest]")
{
    NstTestFixture fixture(use_fake_transport);
    fixture.nst->SetConfig(ConfigKey::ACTIVE, true);
    fixture.nst->SetConfig(ConfigKey::ENDPOINT_URL, std::string("fake://manifest-auto-send"));
    fixture.nst->SetConfig(ConfigKey::MANIFEST_INTERVAL_MS, 1ULL);
    fixture.nst->SetConfig(ConfigKey::MANIFEST_AUTO_SEND, true);

    SensorInfo sensor;
    sensor.unit = PLDMSensorUnits::DegreesC;
    sensor.device_detail = DeviceDetail{ "", "", "", "AutoSendSensor", "", "", "" };
    sensor.sensor_id = 0x0001;
    fixture.device->AddSensor(std::move(sensor));

    REQUIRE(WaitUntil([&] { return fixture.fake_transport->successful_sends.load() > 0; }));
    fixture.nst->SetConfig(ConfigKey::MANIFEST_AUTO_SEND, false);
}

TEST_CASE("Coverage - Worker catches SendManifest exception deterministically", "[nst][coverage][manifest]")
{
    constexpr uint64_t kSmallPacketSize = 64;
    NstTestFixture fixture(use_fake_transport);
    fixture.nst->SetConfig(ConfigKey::ACTIVE, true);
    fixture.nst->SetConfig(ConfigKey::ENDPOINT_URL, std::string("fake://manifest-thread-small"));
    fixture.nst->SetConfig(ConfigKey::TRANSPORT_PACKET_SIZE, kSmallPacketSize);
    fixture.nst->SetConfig(ConfigKey::MANIFEST_INTERVAL_MS, 20ULL);
    fixture.nst->SetConfig(ConfigKey::MANIFEST_AUTO_SEND, true);

    SensorInfo sensor;
    sensor.unit = PLDMSensorUnits::Watts;
    sensor.device_detail = DeviceDetail{ "Node", "id", "Vendor", "LongModelNameToExceedSmallPacketSize", "", "", "" };
    sensor.sensor_id = 0x0001;
    fixture.device->AddSensor(std::move(sensor));

    const auto initial_deadline = NstUnitTest::ManifestDeadline(fixture.nst);
    REQUIRE(initial_deadline.has_value());
    REQUIRE(WaitUntil(
        [&]
        {
            const auto deadline = NstUnitTest::ManifestDeadline(fixture.nst);
            return deadline && *deadline > *initial_deadline;
        }));
    fixture.nst->SetConfig(ConfigKey::MANIFEST_AUTO_SEND, false);
}

TEST_CASE("Coverage - Worker contains non-std manifest send exceptions", "[nst][coverage][manifest]")
{
    NstTestFixture fixture(use_fake_transport);
    fixture.nst->SetConfig(ConfigKey::ENDPOINT_URL, std::string("fake://manifest-nonstd"));
    fixture.fake_transport->send_exception = std::make_exception_ptr(NonStdSendFailure{});

    SensorInfo sensor;
    sensor.unit = PLDMSensorUnits::Watts;
    sensor.device_detail = DeviceDetail{ "Node", "id", "Vendor", "NonStdThrowSensor", "", "", "" };
    sensor.sensor_id = 0x0001;
    fixture.device->AddSensor(std::move(sensor));

    fixture.nst->SetConfig(ConfigKey::ACTIVE, true);
    fixture.nst->SetConfig(ConfigKey::MANIFEST_INTERVAL_MS, 1ULL);
    fixture.nst->SetConfig(ConfigKey::MANIFEST_AUTO_SEND, true);
    REQUIRE(WaitUntil([&] { return fixture.fake_transport->send_attempts.load() > 0; }));
    fixture.nst->SetConfig(ConfigKey::MANIFEST_AUTO_SEND, false);
}

TEST_CASE("Coverage - Dispatch transport send exceptions", "[nst][coverage][dispatch]")
{
    SECTION("runtime_error from Send is swallowed and Dispatch reports failure")
    {
        NstTestFixture fixture(use_fake_transport);
        fixture.nst->SetConfig(ConfigKey::ACTIVE, true);
        fixture.nst->SetConfig(ConfigKey::ENDPOINT_URL, std::string("fake://dispatch-send-throws"));
        fixture.nst->SetConfig(ConfigKey::DISPATCH_FAILURE_POLICY, DispatchFailurePolicy::RETAIN_BUFFERED);

        // Make the transport throw a std::runtime_error on Send so Dispatch() exercises its catch branch.
        fixture.fake_transport->send_exception = std::make_exception_ptr(std::runtime_error("send failed"));

        Reading *reading = fixture.device->AcquireReading(0x0047, Nst::Precision::INT32);
        Device *other = fixture.nst->AddDevice(kTestDeviceIanaId, 2, 2);
        Reading *other_reading = other->AcquireReading(0x0047, Nst::Precision::INT32);
        reading->AddValue(static_cast<int32_t>(42));
        other_reading->AddValue(static_cast<int32_t>(84));
        const uint8_t raw_data[] = { 1, 2, 3 };
        fixture.nst->AddRawPayload(12345, 7, raw_data, sizeof(raw_data));

        // BuildPacket succeeds, Send throws, the runtime_error is caught and Dispatch() reports failure.
        REQUIRE(fixture.nst->Dispatch() == false);
        REQUIRE(fixture.fake_transport->packets.empty());

        fixture.fake_transport->send_exception = nullptr;
        REQUIRE(fixture.nst->Dispatch());
        REQUIRE(fixture.fake_transport->packets.size() == 1);
        REQUIRE(parse_payloads(fixture.fake_transport->packets[0]).size() == 3);
        REQUIRE_FALSE(fixture.nst->Dispatch());

        fixture.device->ReleaseReading(reading);
        other->ReleaseReading(other_reading);
    }

    SECTION("non-runtime_error from Send propagates out of Dispatch")
    {
        NstTestFixture fixture(use_fake_transport);
        fixture.nst->SetConfig(ConfigKey::ACTIVE, true);
        fixture.nst->SetConfig(ConfigKey::ENDPOINT_URL, std::string("fake://dispatch-send-nonstd"));

        // Only std::runtime_error is swallowed; any other exception type must escape Dispatch().
        fixture.fake_transport->send_exception = std::make_exception_ptr(NonStdSendFailure{});

        Reading *reading = fixture.device->AcquireReading(0x0047, Nst::Precision::INT32);
        reading->AddValue(static_cast<int32_t>(42));

        REQUIRE_THROWS_AS(fixture.nst->Dispatch(), NonStdSendFailure);

        fixture.device->ReleaseReading(reading);
    }
}

TEST_CASE("Coverage - Worker manifest auto-send condition short-circuits", "[nst][coverage][manifest]")
{
    SECTION("Auto-send enabled while inactive")
    {
        NstTestFixture fixture;
        fixture.nst->SetConfig(ConfigKey::MANIFEST_INTERVAL_MS, 1ULL);
        fixture.nst->SetConfig(ConfigKey::MANIFEST_AUTO_SEND, true);

        REQUIRE_FALSE(NstUnitTest::ManifestDeadline(fixture.nst).has_value());
    }

    SECTION("Auto-send enabled without transport")
    {
        NstTestFixture fixture;
        fixture.nst->SetConfig(ConfigKey::ACTIVE, true);
        fixture.nst->SetConfig(ConfigKey::MANIFEST_INTERVAL_MS, 1ULL);
        fixture.nst->SetConfig(ConfigKey::MANIFEST_AUTO_SEND, true);

        REQUIRE_FALSE(NstUnitTest::ManifestDeadline(fixture.nst).has_value());
    }

    SECTION("Auto-send enabled with empty manifest")
    {
        NstTestFixture fixture(use_fake_transport);
        fixture.nst->SetConfig(ConfigKey::ACTIVE, true);
        fixture.nst->SetConfig(ConfigKey::ENDPOINT_URL, std::string("fake://manifest-empty"));
        fixture.nst->SetConfig(ConfigKey::MANIFEST_INTERVAL_MS, 1ULL);
        fixture.nst->SetConfig(ConfigKey::MANIFEST_AUTO_SEND, true);

        REQUIRE_FALSE(NstUnitTest::ManifestDeadline(fixture.nst).has_value());
    }
}

TEST_CASE("Sensor manifest - Config MANIFEST_AUTO_SEND and MANIFEST_INTERVAL_MS", "[nst][manifest]")
{
    NstTestFixture fixture;
    REQUIRE(std::get<bool>(fixture.nst->GetConfig(ConfigKey::MANIFEST_AUTO_SEND)) == false);
    REQUIRE(std::get<uint64_t>(fixture.nst->GetConfig(ConfigKey::MANIFEST_INTERVAL_MS)) == 5000);
    fixture.nst->SetConfig(ConfigKey::MANIFEST_INTERVAL_MS, 3000ULL);
    REQUIRE(std::get<uint64_t>(fixture.nst->GetConfig(ConfigKey::MANIFEST_INTERVAL_MS)) == 3000);
    fixture.nst->SetConfig(ConfigKey::MANIFEST_AUTO_SEND, true);
    REQUIRE(std::get<bool>(fixture.nst->GetConfig(ConfigKey::MANIFEST_AUTO_SEND)) == true);
    fixture.nst->SetConfig(ConfigKey::MANIFEST_AUTO_SEND, false);
    REQUIRE(std::get<bool>(fixture.nst->GetConfig(ConfigKey::MANIFEST_AUTO_SEND)) == false);
}

TEST_CASE("Sensor manifest - Manual DispatchManifest resets timer", "[nst][manifest]")
{
    NstTestFixture fixture;
    fixture.nst->SetConfig(ConfigKey::ACTIVE, true);
    const int manifest_port = 19122;
    fixture.nst->SetConfig(ConfigKey::ENDPOINT_URL, std::string("udp://127.0.0.1:" + std::to_string(manifest_port)));
    fixture.nst->SetConfig(ConfigKey::MANIFEST_INTERVAL_MS, 100ULL);
    fixture.nst->SetConfig(ConfigKey::TRANSPORT_PACKET_SIZE, 1472ULL);

    SensorInfo sensor;
    sensor.device_detail = DeviceDetail{ "", "", "", "M", "", "", "" };
    sensor.sensor_id = 0x0001;
    fixture.device->AddSensor(std::move(sensor));

    std::vector<uint8_t> data;
    std::mutex mtx;
    std::condition_variable cv;
    bool ready = false;
    std::string error;
    std::thread listener_thread(udp_listener, manifest_port, std::ref(data), std::ref(mtx), std::ref(cv), std::ref(ready), std::ref(error));
    {
        std::unique_lock lock(mtx);
        cv.wait(lock, [&ready] { return ready; });
    }

    fixture.nst->DispatchManifest();
    listener_thread.join();
    REQUIRE(error.empty());
    REQUIRE(!data.empty());

    // Enable auto-send; manual dispatch just ran so timer was reset - next auto send is in MANIFEST_INTERVAL_MS
    fixture.nst->SetConfig(ConfigKey::MANIFEST_AUTO_SEND, true);
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    fixture.nst->SetConfig(ConfigKey::MANIFEST_AUTO_SEND, false);
}

TEST_CASE("Sensor manifest - Batching over packet size", "[nst][manifest]")
{
    NstTestFixture fixture;
    fixture.nst->SetConfig(ConfigKey::ACTIVE, true);
    const int manifest_port = 19123;
    fixture.nst->SetConfig(ConfigKey::ENDPOINT_URL, std::string("udp://127.0.0.1:" + std::to_string(manifest_port)));
    fixture.nst->SetConfig(ConfigKey::TRANSPORT_PACKET_SIZE, 256ULL);

    std::vector<std::vector<uint8_t>> packets;
    std::mutex packets_mtx;
    std::condition_variable packets_cv;
    bool listener_ready = false;
    std::atomic<bool> listener_failed{ false };
    // A recv timeout is not end-of-stream: dispatch runs after the socket is
    // armed, and under valgrind that work can outlast the 50ms window.
    std::atomic<bool> listener_stop{ false };
    auto collect_listener = [&]()
    {
        int sockfd = socket(AF_INET, SOCK_DGRAM, 0);
        if(sockfd < 0)
        {
            listener_failed = true;
            {
                std::scoped_lock lock(packets_mtx);
                listener_ready = true;
            }
            packets_cv.notify_one();
            return;
        }
        struct timeval timeout;
        timeout.tv_sec = 0;
        timeout.tv_usec = 50000; // 50ms poll; the sender decides when to stop
        if(setsockopt(sockfd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout)) != 0)
        {
            listener_failed = true;
            {
                std::scoped_lock lock(packets_mtx);
                listener_ready = true;
            }
            packets_cv.notify_one();
            close(sockfd);
            return;
        }
        struct sockaddr_in server_addr;
        memset(&server_addr, 0, sizeof(server_addr));
        server_addr.sin_family = AF_INET;
        server_addr.sin_port = htons(manifest_port);
        server_addr.sin_addr.s_addr = INADDR_ANY;
        if(bind(sockfd, (const struct sockaddr *)&server_addr, sizeof(server_addr)) != 0)
        {
            listener_failed = true;
            {
                std::scoped_lock lock(packets_mtx);
                listener_ready = true;
            }
            packets_cv.notify_one();
            close(sockfd);
            return;
        }
        {
            std::scoped_lock lock(packets_mtx);
            listener_ready = true;
        }
        packets_cv.notify_one();
        char buffer[2048];
        struct sockaddr_in client_addr;
        socklen_t addrlen = sizeof(client_addr);
        while(!listener_stop.load())
        {
            int n = recvfrom(sockfd, buffer, sizeof(buffer), 0, (struct sockaddr *)&client_addr, &addrlen);
            if(n < 0)
            {
                if(errno == EAGAIN || errno == EINTR)
                    continue;
                listener_failed = true;
                break;
            }
            if(n == 0)
                continue;
            std::scoped_lock lock(packets_mtx);
            packets.push_back(std::vector<uint8_t>(buffer, buffer + n));
        }
        close(sockfd);
    };
    std::thread listener_thread(collect_listener);
    {
        std::unique_lock lock(packets_mtx);
        packets_cv.wait(lock, [&listener_ready] { return listener_ready; });
    }

    for(int i = 0; i < 5; ++i)
    {
        SensorInfo s;
        s.unit = PLDMSensorUnits::Watts;
        s.device_detail = DeviceDetail{ "Node", "id-" + std::to_string(i), "VendorWithLongName", "Model" + std::to_string(i), "", "", "" };
        s.sensor_id = static_cast<int32_t>(i + 1);
        fixture.device->AddSensor(std::move(s));
    }
    fixture.nst->DispatchManifest();

    // The send has returned; wait until the test socket has the split batches.
    WaitUntil(
        [&]
        {
            if(listener_failed.load())
                return true;
            std::scoped_lock lock(packets_mtx);
            return packets.size() >= 2;
        },
        std::chrono::seconds(2));
    listener_stop = true;
    listener_thread.join();

    REQUIRE(!listener_failed);
    REQUIRE(packets.size() >= 2);
    for(const auto &p : packets)
    {
        REQUIRE(p.size() >= sizeof(ContainerHeader) + sizeof(PayloadHeader));
        REQUIRE(p.size() <= 256);
        uint32_t type_id = p[8] | (p[9] << 8) | (p[10] << 16) | (p[11] << 24);
        REQUIRE(type_id == PAYLOAD_TYPE_SENSOR_MANIFEST_V1);
    }
}

// Sensor IDs carried by manifest datagrams already in `packets`. Incomplete or
// non-manifest datagrams are ignored so a caller can poll while the socket drains.
static std::set<int32_t> manifest_sensor_ids(const std::vector<std::vector<uint8_t>> &packets)
{
    std::set<int32_t> ids;
    const size_t header_size = sizeof(ContainerHeader) + sizeof(PayloadHeader);
    for(const auto &packet : packets)
    {
        if(packet.size() < header_size)
            continue;
        const uint8_t *payload = packet.data() + header_size;
        const size_t payload_size = packet.size() - header_size;
        flatbuffers::Verifier verifier(payload, payload_size);
        if(!verifier.VerifyBuffer<nst::protocol::SensorManifest>(nullptr))
            continue;
        const auto *manifest = flatbuffers::GetRoot<nst::protocol::SensorManifest>(payload);
        const auto *sensors = manifest != nullptr ? manifest->sensors() : nullptr;
        if(sensors == nullptr)
            continue;
        for(size_t index = 0; index < sensors->size(); ++index)
        {
            const auto *sensor = sensors->Get(index);
            if(sensor != nullptr && sensor->sensor_id() != 0)
                ids.insert(sensor->sensor_id());
        }
    }
    return ids;
}


// Runs manifest dispatch with given packet_size and port; adds num_sensors,
// collects UDP packets, parses each and verifies all expected sensor IDs are present
// exactly once. Returns the number of packets received.
size_t ManifestDispatchAndVerifyAllSensorsPresent(uint64_t packet_size, int manifest_port, int num_sensors = 10)
{
    NstTestFixture fixture;
    fixture.nst->SetConfig(ConfigKey::ACTIVE, true);
    fixture.nst->SetConfig(ConfigKey::ENDPOINT_URL, std::string("udp://127.0.0.1:" + std::to_string(manifest_port)));
    fixture.nst->SetConfig(ConfigKey::TRANSPORT_PACKET_SIZE, packet_size);

    std::vector<std::vector<uint8_t>> packets;
    std::mutex packets_mtx;
    std::condition_variable packets_cv;
    bool listener_ready = false;
    std::atomic<bool> listener_failed{ false };
    // Same as the batching test: keep reading until the sender stops, so a
    // slow dispatch cannot lose packets to the recv timeout.
    std::atomic<bool> listener_stop{ false };
    auto collect_listener = [&]()
    {
        int sockfd = socket(AF_INET, SOCK_DGRAM, 0);
        if(sockfd < 0)
        {
            listener_failed = true;
            {
                std::scoped_lock lock(packets_mtx);
                listener_ready = true;
            }
            packets_cv.notify_one();
            return;
        }
        struct timeval timeout;
        timeout.tv_sec = 0;
        timeout.tv_usec = 50000;
        if(setsockopt(sockfd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout)) != 0)
        {
            listener_failed = true;
            {
                std::scoped_lock lock(packets_mtx);
                listener_ready = true;
            }
            packets_cv.notify_one();
            close(sockfd);
            return;
        }
        struct sockaddr_in server_addr;
        memset(&server_addr, 0, sizeof(server_addr));
        server_addr.sin_family = AF_INET;
        server_addr.sin_port = htons(manifest_port);
        server_addr.sin_addr.s_addr = INADDR_ANY;
        if(bind(sockfd, (const struct sockaddr *)&server_addr, sizeof(server_addr)) != 0)
        {
            listener_failed = true;
            {
                std::scoped_lock lock(packets_mtx);
                listener_ready = true;
            }
            packets_cv.notify_one();
            close(sockfd);
            return;
        }
        {
            std::scoped_lock lock(packets_mtx);
            listener_ready = true;
        }
        packets_cv.notify_one();
        char buffer[2048];
        struct sockaddr_in client_addr;
        socklen_t addrlen = sizeof(client_addr);
        while(!listener_stop.load())
        {
            int n = recvfrom(sockfd, buffer, sizeof(buffer), 0, (struct sockaddr *)&client_addr, &addrlen);
            if(n < 0)
            {
                if(errno == EAGAIN || errno == EINTR)
                    continue;
                listener_failed = true;
                break;
            }
            if(n == 0)
                continue;
            std::scoped_lock lock(packets_mtx);
            packets.push_back(std::vector<uint8_t>(buffer, buffer + n));
        }
        close(sockfd);
    };
    // start the listener thread
    std::thread listener_thread(collect_listener);
    // wait for the listener thread to be ready
    {
        std::unique_lock lock(packets_mtx);
        packets_cv.wait(lock, [&listener_ready] { return listener_ready; });
    }
    // add the sensors to the sensor manifest
    std::vector<int32_t> expected_sensor_ids;
    for(int i = 0; i < num_sensors; ++i)
    {
        SensorInfo s;
        s.unit = PLDMSensorUnits::Watts;
        s.device_detail = DeviceDetail{ "Node", "id-" + std::to_string(i), "Vendor", "Model" + std::to_string(i), "", "", "" };
        s.sensor_id = static_cast<int32_t>(i + 1);
        expected_sensor_ids.push_back(s.sensor_id);
        fixture.device->AddSensor(std::move(s));
    }
    // dispatch the sensor manifest
    fixture.nst->DispatchManifest();
    // DispatchManifest only finishes the local send. Stop the listener after the
    // test socket has observed every sensor, not after a fixed sleep.
    const std::set<int32_t> expected_set(expected_sensor_ids.begin(), expected_sensor_ids.end());
    WaitUntil(
        [&]
        {
            if(listener_failed.load())
                return true;
            std::scoped_lock lock(packets_mtx);
            return manifest_sensor_ids(packets) == expected_set;
        },
        std::chrono::seconds(2));
    listener_stop = true;
    listener_thread.join();

    REQUIRE(!listener_failed);
    std::vector<int32_t> received_sensor_ids;
    const size_t header_size = sizeof(ContainerHeader) + sizeof(PayloadHeader);
    // collect and validate the sensor packets
    for(const auto &p : packets)
    {
        REQUIRE(p.size() >= header_size);
        REQUIRE(p.size() <= static_cast<size_t>(packet_size));
        const auto &container_header = reinterpret_cast<const ContainerHeader &>(p[0]);
        REQUIRE(std::string_view(reinterpret_cast<const char *>(container_header.identifier), 3) == NST_CONTAINER_ID);
        REQUIRE(container_header.container_version == CONTAINER_VERSION);
        const auto &payload_header = reinterpret_cast<const PayloadHeader &>(p[sizeof(ContainerHeader)]);
        REQUIRE(payload_header.iana_id == 42623);
        REQUIRE(payload_header.payload_type_id == PAYLOAD_TYPE_SENSOR_MANIFEST_V1);
        REQUIRE(payload_header.payload_size == p.size() - header_size);

        const uint8_t *payload = p.data() + header_size;
        auto *manifest = flatbuffers::GetRoot<nst::protocol::SensorManifest>(payload);
        REQUIRE(manifest != nullptr);
        const auto *sensors_vec = manifest->sensors();
        if(sensors_vec)
        {
            for(size_t j = 0; j < sensors_vec->size(); ++j)
            {
                const auto *sensor = sensors_vec->Get(j);
                if(sensor && sensor->sensor_id() != 0)
                    received_sensor_ids.push_back(sensor->sensor_id());
            }
        }
    }
    // check that the expected and received sensor ids are the same if not using a single packet
    std::set<int32_t> received_set(received_sensor_ids.begin(), received_sensor_ids.end());
    REQUIRE(expected_set.size() == expected_sensor_ids.size());
    REQUIRE(received_set.size() == received_sensor_ids.size());
    REQUIRE(received_sensor_ids.size() == static_cast<size_t>(num_sensors));
    REQUIRE(expected_set == received_set);
    return packets.size();
}

TEST_CASE("Sensor manifest - Split into multiple packets and verify all sensors present", "[nst][manifest]")
{
    // setup the test fixture with a small packet size to ensure the manifest is split into multiple packets
    constexpr uint64_t packet_size = 256;
    constexpr int manifest_port = 19125;
    // dispatch the sensor manifest and verify that all sensors are present
    size_t num_packets = ManifestDispatchAndVerifyAllSensorsPresent(packet_size, manifest_port);
    // ensure that the number of packets is at least 2
    REQUIRE(num_packets >= 2);
}

TEST_CASE("Sensor manifest - Single packet when large enough", "[nst][manifest]")
{
    // setup the test fixture with a large packet size to ensure the manifest is sent in a single packet
    constexpr uint64_t packet_size = 4096;
    constexpr int manifest_port = 19126;
    // dispatch the sensor manifest and verify that all sensors are present
    size_t num_packets = ManifestDispatchAndVerifyAllSensorsPresent(packet_size, manifest_port);
    // ensure that the number of packets is 1
    REQUIRE(num_packets == 1);
}

TEST_CASE("Sensor manifest - Thread safety add/remove while auto-send", "[nst][manifest]")
{
    NstTestFixture fixture;
    fixture.nst->SetConfig(ConfigKey::ACTIVE, true);
    const int manifest_port = 19124;
    fixture.nst->SetConfig(ConfigKey::ENDPOINT_URL, std::string("udp://127.0.0.1:" + std::to_string(manifest_port)));
    fixture.nst->SetConfig(ConfigKey::MANIFEST_INTERVAL_MS, 20ULL);

    SensorInfo s0;
    s0.device_detail = DeviceDetail{ "", "", "", "M0", "", "", "" };
    s0.sensor_id = 0x0001;
    int32_t id0 = s0.sensor_id;
    fixture.device->AddSensor(std::move(s0));

    fixture.nst->SetConfig(ConfigKey::MANIFEST_AUTO_SEND, true);
    std::thread modifier(
        [&fixture]()
        {
            for(int i = 0; i < 10; ++i)
            {
                SensorInfo s;
                s.device_detail = DeviceDetail{ "", "", "", "MT" + std::to_string(i), "", "", "" };
                s.sensor_id = static_cast<int32_t>(i + 2);
                fixture.device->AddSensor(std::move(s));
                std::this_thread::sleep_for(std::chrono::milliseconds(5));
            }
        });
    std::this_thread::sleep_for(std::chrono::milliseconds(150));
    fixture.nst->SetConfig(ConfigKey::MANIFEST_AUTO_SEND, false);
    modifier.join();
    REQUIRE_NOTHROW(fixture.nst->DispatchManifest());
    fixture.device->RemoveSensor(id0);
    REQUIRE_NOTHROW(fixture.nst->DispatchManifest());
}

// ============================================================================
// Schema 1.3 - All precision types and snapshots
// ============================================================================

TEST_CASE("Reading - All precision types round-trip to typed instance unions", "[nst][reading][precision]")
{
    NstTestFixture fixture(use_fake_transport);
    fixture.nst->SetConfig(ConfigKey::ACTIVE, true);
    fixture.nst->SetConfig(ConfigKey::ENDPOINT_URL, std::string("fake://all-precisions"));

    auto round_trip = [&](Nst::Precision precision, auto value, nst::protocol::InstanceReadings expected_type)
    {
        fixture.fake_transport->packets.clear();
        Reading *reading = fixture.device->AcquireReading(0x0038, precision);
        REQUIRE(reading != nullptr);
        reading->AddValue(value);
        fixture.nst->Dispatch();
        fixture.device->ReleaseReading(reading);

        REQUIRE(fixture.fake_transport->packets.size() == 1);
        const nst::protocol::Timeseries *timeseries = parse_timeseries_payload(fixture.fake_transport->packets[0]);
        REQUIRE(timeseries != nullptr);
        REQUIRE(timeseries->readings() != nullptr);
        REQUIRE(timeseries->readings()->size() == 1);
        const nst::protocol::Reading *parsed = timeseries->readings()->Get(0);
        REQUIRE(parsed->sensor_id() == 0x0038);
        REQUIRE(parsed->instances_type() == expected_type);
    };

    SECTION("INT16")
    round_trip(Nst::Precision::INT16, static_cast<int16_t>(-5), nst::protocol::InstanceReadings_InstanceReadingsArrayInt16);
    SECTION("UINT16")
    round_trip(Nst::Precision::UINT16, static_cast<uint16_t>(5), nst::protocol::InstanceReadings_InstanceReadingsArrayUint16);
    SECTION("INT32")
    round_trip(Nst::Precision::INT32, static_cast<int32_t>(-100000), nst::protocol::InstanceReadings_InstanceReadingsArrayInt32);
    SECTION("UINT32")
    round_trip(Nst::Precision::UINT32, static_cast<uint32_t>(100000), nst::protocol::InstanceReadings_InstanceReadingsArrayUint32);
    SECTION("FLOAT32")
    round_trip(Nst::Precision::FLOAT32, 1.5f, nst::protocol::InstanceReadings_InstanceReadingsArrayFloat32);
    SECTION("FLOAT64")
    round_trip(Nst::Precision::FLOAT64, 2.5, nst::protocol::InstanceReadings_InstanceReadingsArrayFloat64);
    SECTION("BYTE")
    round_trip(Nst::Precision::BYTE, static_cast<uint8_t>(200), nst::protocol::InstanceReadings_InstanceReadingsArrayByte);
    SECTION("BOOL")
    round_trip(Nst::Precision::BOOL, true, nst::protocol::InstanceReadings_InstanceReadingsArrayBool);
}

TEST_CASE("Reading - Window readings round-trip to typed WindowReadings unions", "[nst][reading][window][precision]")
{
    NstTestFixture fixture(use_fake_transport);
    fixture.nst->SetConfig(ConfigKey::ACTIVE, true);
    fixture.nst->SetConfig(ConfigKey::ENDPOINT_URL, std::string("fake://window-precisions"));

    WindowReading window{ 1000, 2000, 4, 1.0, 9.0, 5.0 };

    auto round_trip = [&](Nst::Precision precision, auto value, nst::protocol::WindowReadings expected_type)
    {
        fixture.fake_transport->packets.clear();
        Reading *reading = fixture.device->AcquireReading(0x0044, precision);
        REQUIRE(reading != nullptr);
        reading->AddValue(value);
        reading->AddWindowReading(window);
        fixture.nst->Dispatch();
        fixture.device->ReleaseReading(reading);

        REQUIRE(fixture.fake_transport->packets.size() == 1);
        const nst::protocol::Timeseries *timeseries = parse_timeseries_payload(fixture.fake_transport->packets[0]);
        REQUIRE(timeseries != nullptr);
        REQUIRE(timeseries->readings() != nullptr);
        REQUIRE(timeseries->readings()->size() == 1);
        const nst::protocol::Reading *parsed = timeseries->readings()->Get(0);
        REQUIRE(parsed->windows_type() == expected_type);
    };

    SECTION("INT16")
    round_trip(Nst::Precision::INT16, static_cast<int16_t>(-5), nst::protocol::WindowReadings_WindowReadingsArrayInt16);
    SECTION("UINT16")
    round_trip(Nst::Precision::UINT16, static_cast<uint16_t>(5), nst::protocol::WindowReadings_WindowReadingsArrayUint16);
    SECTION("INT32")
    round_trip(Nst::Precision::INT32, static_cast<int32_t>(-100000), nst::protocol::WindowReadings_WindowReadingsArrayInt32);
    SECTION("UINT32")
    round_trip(Nst::Precision::UINT32, static_cast<uint32_t>(100000), nst::protocol::WindowReadings_WindowReadingsArrayUint32);
    SECTION("FLOAT32")
    round_trip(Nst::Precision::FLOAT32, 1.5f, nst::protocol::WindowReadings_WindowReadingsArrayFloat32);
    SECTION("FLOAT64")
    round_trip(Nst::Precision::FLOAT64, 2.5, nst::protocol::WindowReadings_WindowReadingsArrayFloat64);
    SECTION("BYTE")
    round_trip(Nst::Precision::BYTE, static_cast<uint8_t>(200), nst::protocol::WindowReadings_WindowReadingsArrayByte);
}

TEST_CASE("Sensor manifest - GPU management unit round-trips to GPUMgmtUnit", "[nst][manifest][unit]")
{
    NstTestFixture fixture(use_fake_transport);
    fixture.nst->SetConfig(ConfigKey::ACTIVE, true);
    fixture.nst->SetConfig(ConfigKey::ENDPOINT_URL, std::string("fake://gpu-mgmt-unit"));

    SensorInfo sensor;
    sensor.sensor_id = 0x0001;
    sensor.unit = GPUMgmtUnits::RotationalAcceleration;
    sensor.device_detail = DeviceDetail{ "QA", "", "", "GPUMgmtProbe", "", "", "" };
    fixture.device->AddSensor(std::move(sensor));

    fixture.nst->DispatchManifest();

    REQUIRE(fixture.fake_transport->packets.size() == 1);
    const auto &packet = fixture.fake_transport->packets[0];
    const size_t header_size = sizeof(ContainerHeader) + sizeof(PayloadHeader);
    REQUIRE(packet.size() >= header_size);
    const uint8_t *payload = packet.data() + header_size;
    auto *manifest = flatbuffers::GetRoot<nst::protocol::SensorManifest>(payload);
    REQUIRE(manifest != nullptr);
    REQUIRE(manifest->sensors() != nullptr);
    REQUIRE(manifest->sensors()->size() == 1);
    const nst::protocol::Sensor *s = manifest->sensors()->Get(0);
    REQUIRE(s->unit_type() == nst::protocol::Unit_GPUMgmtUnit);
    REQUIRE(s->unit_as_GPUMgmtUnit() != nullptr);
    REQUIRE(s->unit_as_GPUMgmtUnit()->unit() == nst::protocol::GPUMgmtUnits_RotationalAcceleration);
}

TEST_CASE("Snapshots - empty acquired snapshot is skipped on dispatch", "[nst][snapshots]")
{
    NstTestFixture fixture(use_fake_transport);
    fixture.nst->SetConfig(ConfigKey::ACTIVE, true);
    fixture.nst->SetConfig(ConfigKey::ENDPOINT_URL, std::string("fake://empty-snapshot"));

    // Acquire a snapshot but never populate it, so it is empty when Dispatch() runs.
    Snapshot *snap = fixture.device->AcquireSnapshot();

    // A reading keeps the timeseries payload non-empty so it is actually built and dispatched.
    Reading *reading = fixture.device->AcquireReading(0x0045, Nst::Precision::INT32);
    reading->AddValue(static_cast<int32_t>(7));

    fixture.nst->Dispatch();

    REQUIRE(fixture.fake_transport->packets.size() == 1);
    const nst::protocol::Timeseries *timeseries = parse_timeseries_payload(fixture.fake_transport->packets[0]);
    REQUIRE(timeseries != nullptr);
    REQUIRE(timeseries->readings() != nullptr);
    REQUIRE(timeseries->readings()->size() == 1);
    // the empty snapshot must have been skipped, leaving no snapshots on the wire
    REQUIRE((timeseries->snapshots() == nullptr || timeseries->snapshots()->size() == 0));

    fixture.device->ReleaseReading(reading);
    fixture.device->ReleaseSnapshot(snap);
}

TEST_CASE("Reading - Window readings rejected for BOOL precision", "[nst][reading][window]")
{
    NstTestFixture fixture;
    fixture.nst->SetConfig(ConfigKey::ENDPOINT_URL, std::string("udp://localhost:" + std::to_string(port)));

    WindowReading window{ 1000, 2000, 10, 1.0, 9.0, 5.0 };

    SECTION("INT16 accepts window readings")
    {
        Reading *reading = fixture.device->AcquireReading(0x0039, Nst::Precision::INT16);
        REQUIRE_NOTHROW(reading->AddWindowReading(window));
        fixture.device->ReleaseReading(reading);
    }

    SECTION("UINT16 accepts window readings")
    {
        Reading *reading = fixture.device->AcquireReading(0x003A, Nst::Precision::UINT16);
        REQUIRE_NOTHROW(reading->AddWindowReading(window));
        fixture.device->ReleaseReading(reading);
    }

    SECTION("INT32 accepts window readings")
    {
        Reading *reading = fixture.device->AcquireReading(0x003B, Nst::Precision::INT32);
        REQUIRE_NOTHROW(reading->AddWindowReading(window));
        fixture.device->ReleaseReading(reading);
    }

    SECTION("UINT32 accepts window readings")
    {
        Reading *reading = fixture.device->AcquireReading(0x003C, Nst::Precision::UINT32);
        REQUIRE_NOTHROW(reading->AddWindowReading(window));
        fixture.device->ReleaseReading(reading);
    }

    SECTION("FLOAT32 accepts window readings")
    {
        Reading *reading = fixture.device->AcquireReading(0x003D, Nst::Precision::FLOAT32);
        REQUIRE_NOTHROW(reading->AddWindowReading(window));
        fixture.device->ReleaseReading(reading);
    }

    SECTION("FLOAT64 accepts window readings")
    {
        Reading *reading = fixture.device->AcquireReading(0x003E, Nst::Precision::FLOAT64);
        REQUIRE_NOTHROW(reading->AddWindowReading(window));
        fixture.device->ReleaseReading(reading);
    }

    SECTION("BYTE accepts window readings")
    {
        Reading *reading = fixture.device->AcquireReading(0x003F, Nst::Precision::BYTE);
        REQUIRE_NOTHROW(reading->AddWindowReading(window));
        fixture.device->ReleaseReading(reading);
    }

    SECTION("BOOL rejects window readings")
    {
        Reading *reading = fixture.device->AcquireReading(0x0040, Nst::Precision::BOOL);
        REQUIRE_THROWS(reading->AddWindowReading(window));
        fixture.device->ReleaseReading(reading);
    }
}

TEST_CASE("Snapshots - round-trip through Timeseries", "[nst][snapshots]")
{
    NstTestFixture fixture(use_fake_transport);
    fixture.nst->SetConfig(ConfigKey::ACTIVE, true);
    fixture.nst->SetConfig(ConfigKey::ENDPOINT_URL, std::string("fake://snapshots"));

    SECTION("Multiple typed snapshot values are emitted in one Snapshot")
    {
        Snapshot *snap = fixture.device->AcquireSnapshot();
        snap->AddValue(0x003C, static_cast<int16_t>(-7));
        snap->AddValue(0x003D, static_cast<uint16_t>(4000));
        snap->AddValue(0x003E, true);

        fixture.nst->Dispatch();

        REQUIRE(fixture.fake_transport->packets.size() == 1);
        const nst::protocol::Timeseries *timeseries = parse_timeseries_payload(fixture.fake_transport->packets[0]);
        REQUIRE(timeseries != nullptr);
        REQUIRE(timeseries->snapshots() != nullptr);
        REQUIRE(timeseries->snapshots()->size() == 1);

        const nst::protocol::Snapshot *snapshot = timeseries->snapshots()->Get(0);
        REQUIRE(snapshot->timestamp_ms() > 0);
        REQUIRE(snapshot->readings() != nullptr);
        REQUIRE(snapshot->readings()->size() == 3);

        bool saw_int16 = false, saw_uint16 = false, saw_bool = false;
        for(size_t i = 0; i < snapshot->readings()->size(); ++i)
        {
            const nst::protocol::SnapshotReading *sr = snapshot->readings()->Get(i);
            if(sr->sensor_id() == 0x003C)
            {
                REQUIRE(sr->value_type() == nst::protocol::SnapshotValue_SnapshotValueInt16);
                REQUIRE(sr->value_as_SnapshotValueInt16()->value() == -7);
                saw_int16 = true;
            }
            else if(sr->sensor_id() == 0x003D)
            {
                REQUIRE(sr->value_type() == nst::protocol::SnapshotValue_SnapshotValueUint16);
                REQUIRE(sr->value_as_SnapshotValueUint16()->value() == 4000);
                saw_uint16 = true;
            }
            else if(sr->sensor_id() == 0x003E)
            {
                REQUIRE(sr->value_type() == nst::protocol::SnapshotValue_SnapshotValueBool);
                saw_bool = true;
            }
        }
        REQUIRE((saw_int16 && saw_uint16 && saw_bool));

        fixture.device->ReleaseSnapshot(snap);
    }

    SECTION("Duplicate sensor_id overwrites the prior captured value")
    {
        Snapshot *snap = fixture.device->AcquireSnapshot();
        snap->AddValue(0x0040, static_cast<int32_t>(1));
        snap->AddValue(0x0040, static_cast<int32_t>(2));

        fixture.nst->Dispatch();

        const nst::protocol::Timeseries *timeseries = parse_timeseries_payload(fixture.fake_transport->packets[0]);
        const nst::protocol::Snapshot *snapshot = timeseries->snapshots()->Get(0);
        REQUIRE(snapshot->readings()->size() == 1);
        REQUIRE(snapshot->readings()->Get(0)->value_as_SnapshotValueInt32()->value() == 2);

        fixture.device->ReleaseSnapshot(snap);
    }

    SECTION("Multiple snapshot objects emit multiple Snapshots")
    {
        Snapshot *snap_a = fixture.device->AcquireSnapshot();
        Snapshot *snap_b = fixture.device->AcquireSnapshot();
        snap_a->AddValue(0x0041, static_cast<int32_t>(1));
        snap_b->AddValue(0x0042, static_cast<int32_t>(2));

        fixture.nst->Dispatch();

        const nst::protocol::Timeseries *timeseries = parse_timeseries_payload(fixture.fake_transport->packets[0]);
        REQUIRE(timeseries->snapshots() != nullptr);
        REQUIRE(timeseries->snapshots()->size() == 2);

        fixture.device->ReleaseSnapshot(snap_a);
        fixture.device->ReleaseSnapshot(snap_b);
    }

    SECTION("Snapshots coexist with readings in the same payload")
    {
        Reading *reading = fixture.device->AcquireReading(0x0043, Nst::Precision::FLOAT32);
        reading->AddValue(3.5f);
        Snapshot *snap = fixture.device->AcquireSnapshot();
        snap->AddValue(0x0044, 9.5);

        fixture.nst->Dispatch();
        fixture.device->ReleaseReading(reading);
        fixture.device->ReleaseSnapshot(snap);

        REQUIRE(fixture.fake_transport->packets.size() == 1);
        const nst::protocol::Timeseries *timeseries = parse_timeseries_payload(fixture.fake_transport->packets[0]);
        REQUIRE(timeseries != nullptr);
        REQUIRE(timeseries->readings() != nullptr);
        REQUIRE(timeseries->readings()->size() == 1);
        REQUIRE(timeseries->snapshots() != nullptr);
        REQUIRE(timeseries->snapshots()->size() == 1);
    }

    SECTION("Snapshot values are cleared after Dispatch but the object is reusable")
    {
        Snapshot *snap = fixture.device->AcquireSnapshot();
        snap->AddValue(0x0045, static_cast<int32_t>(42));
        fixture.nst->Dispatch();
        REQUIRE(fixture.fake_transport->packets.size() == 1);

        fixture.fake_transport->packets.clear();
        // values were cleared on dispatch: an idle snapshot must not produce a timeseries packet
        fixture.nst->Dispatch();
        REQUIRE(fixture.fake_transport->packets.empty());

        // the object is still valid and can be reused
        snap->AddValue(0x0045, static_cast<int32_t>(43));
        fixture.nst->Dispatch();
        REQUIRE(fixture.fake_transport->packets.size() == 1);

        fixture.device->ReleaseSnapshot(snap);
    }

    SECTION("Releasing a snapshot before Dispatch discards its values")
    {
        Snapshot *snap = fixture.device->AcquireSnapshot();
        snap->AddValue(0x0046, static_cast<uint32_t>(99));
        fixture.device->ReleaseSnapshot(snap);
        fixture.nst->Dispatch();
        REQUIRE(fixture.fake_transport->packets.empty());
    }

    SECTION("AddValue accepts a zero sensor_id")
    {
        Snapshot *snap = fixture.device->AcquireSnapshot();
        REQUIRE_NOTHROW(snap->AddValue(0x0000, static_cast<int32_t>(1)));

        fixture.nst->Dispatch();

        const nst::protocol::Timeseries *timeseries = parse_timeseries_payload(fixture.fake_transport->packets[0]);
        REQUIRE(timeseries->snapshots()->size() == 1);
        REQUIRE(timeseries->snapshots()->Get(0)->readings()->Get(0)->sensor_id() == 0x0000);

        fixture.device->ReleaseSnapshot(snap);
    }

    SECTION("ReleaseSnapshot throws for an unknown snapshot")
    {
        Snapshot *snap = fixture.device->AcquireSnapshot();
        fixture.device->ReleaseSnapshot(snap);
        REQUIRE_THROWS(fixture.device->ReleaseSnapshot(snap));
    }
}

TEST_CASE("Snapshots - All precision types round-trip to typed SnapshotValue unions", "[nst][snapshots][precision]")
{
    NstTestFixture fixture(use_fake_transport);
    fixture.nst->SetConfig(ConfigKey::ACTIVE, true);
    fixture.nst->SetConfig(ConfigKey::ENDPOINT_URL, std::string("fake://snapshot-precisions"));

    auto round_trip = [&](auto value, nst::protocol::SnapshotValue expected_type)
    {
        fixture.fake_transport->packets.clear();
        Snapshot *snap = fixture.device->AcquireSnapshot();
        snap->AddValue(0x0050, value);
        fixture.nst->Dispatch();

        REQUIRE(fixture.fake_transport->packets.size() == 1);
        const nst::protocol::Timeseries *timeseries = parse_timeseries_payload(fixture.fake_transport->packets[0]);
        REQUIRE(timeseries != nullptr);
        REQUIRE(timeseries->snapshots() != nullptr);
        REQUIRE(timeseries->snapshots()->size() == 1);
        const nst::protocol::Snapshot *snapshot = timeseries->snapshots()->Get(0);
        REQUIRE(snapshot->readings() != nullptr);
        REQUIRE(snapshot->readings()->size() == 1);
        const nst::protocol::SnapshotReading *sr = snapshot->readings()->Get(0);
        REQUIRE(sr->sensor_id() == 0x0050);
        REQUIRE(sr->value_type() == expected_type);

        fixture.device->ReleaseSnapshot(snap);
    };

    SECTION("INT16")
    round_trip(static_cast<int16_t>(-5), nst::protocol::SnapshotValue_SnapshotValueInt16);
    SECTION("UINT16")
    round_trip(static_cast<uint16_t>(5), nst::protocol::SnapshotValue_SnapshotValueUint16);
    SECTION("INT32")
    round_trip(static_cast<int32_t>(-100000), nst::protocol::SnapshotValue_SnapshotValueInt32);
    SECTION("UINT32")
    round_trip(static_cast<uint32_t>(100000), nst::protocol::SnapshotValue_SnapshotValueUint32);
    SECTION("FLOAT32")
    round_trip(1.5f, nst::protocol::SnapshotValue_SnapshotValueFloat32);
    SECTION("FLOAT64")
    round_trip(2.5, nst::protocol::SnapshotValue_SnapshotValueFloat64);
    SECTION("BYTE")
    round_trip(static_cast<uint8_t>(200), nst::protocol::SnapshotValue_SnapshotValueByte);
    SECTION("BOOL")
    round_trip(true, nst::protocol::SnapshotValue_SnapshotValueBool);
    SECTION("INT64")
    round_trip(std::numeric_limits<int64_t>::min(), nst::protocol::SnapshotValue_SnapshotValueInt64);
    SECTION("UINT64")
    round_trip(std::numeric_limits<uint64_t>::max(), nst::protocol::SnapshotValue_SnapshotValueUint64);
}

TEST_CASE("Snapshots - timestamp is captured at acquire and retained across reuse", "[nst][snapshots]")
{
    NstTestFixture fixture(use_fake_transport);
    fixture.nst->SetConfig(ConfigKey::ACTIVE, true);
    fixture.nst->SetConfig(ConfigKey::ENDPOINT_URL, std::string("fake://snapshot-timestamp"));

    constexpr uint64_t kAcquireTimestamp = 0x0123456789ULL;

    // Inject a single timestamp; AcquireSnapshot is the only consumer, so the snapshot captures it.
    TimestampOverrideGuard timestamps{ kAcquireTimestamp };
    Snapshot *snap = fixture.device->AcquireSnapshot();

    snap->AddValue(0x0050, static_cast<int32_t>(1));
    fixture.nst->Dispatch();

    const nst::protocol::Timeseries *first = parse_timeseries_payload(fixture.fake_transport->packets[0]);
    REQUIRE(first->snapshots()->size() == 1);
    REQUIRE(first->snapshots()->Get(0)->timestamp_ms() == kAcquireTimestamp);

    // Reuse the same snapshot for another dispatch: it must keep its original acquisition timestamp.
    fixture.fake_transport->packets.clear();
    snap->AddValue(0x0050, static_cast<int32_t>(2));
    fixture.nst->Dispatch();

    const nst::protocol::Timeseries *second = parse_timeseries_payload(fixture.fake_transport->packets[0]);
    REQUIRE(second->snapshots()->size() == 1);
    REQUIRE(second->snapshots()->Get(0)->timestamp_ms() == kAcquireTimestamp);

    fixture.device->ReleaseSnapshot(snap);
}


namespace
{
class AggregateView
{
public:
    explicit AggregateView(const std::vector<uint8_t> &packet)
    {
        const auto payloads = parse_payloads(packet);
        REQUIRE_FALSE(payloads.empty());
        REQUIRE(payloads[0].header.iana_id == IANA_NVIDIA_ID);
        REQUIRE(payloads[0].header.payload_type_id == PAYLOAD_TYPE_AGGREGATE_TIMESERIES_V1);
        const auto size = payloads[0].header.payload_size;
        _storage.resize((size + sizeof(uint64_t) - 1) / sizeof(uint64_t));
        std::memcpy(_storage.data(), payloads[0].data, size);
        const auto *data = reinterpret_cast<const uint8_t *>(_storage.data());
        flatbuffers::Verifier verifier(data, size);
        REQUIRE(verifier.VerifyBuffer<protocol::AggregateSystemReadings>());
        root = flatbuffers::GetRoot<protocol::AggregateSystemReadings>(data);
    }

    const protocol::AggregateSystemReadings *root = nullptr;

private:
    std::vector<uint64_t> _storage;
};
}

static uint64_t packed_device_id(uint64_t device_id)
{
    return make_device_urn(kTestDeviceIanaId, kTestDeviceSchemaId, device_id).device_id;
}

// Packed device_id of each timeseries payload in a packet, in packet order.
static std::vector<uint64_t> timeseries_device_ids(const std::vector<uint8_t> &packet)
{
    std::vector<uint64_t> device_ids;
    for(const auto &payload : parse_payloads(packet))
    {
        REQUIRE(payload.header.iana_id == IANA_OCP_ID);
        REQUIRE(payload.header.payload_type_id == PAYLOAD_TYPE_TIMESERIES_V1);
        device_ids.push_back(flatbuffers::GetRoot<nst::protocol::Timeseries>(payload.data)->device_uuidv8()->device_id());
    }
    return device_ids;
}

TEST_CASE("Pending devices - idle devices do not change the packet", "[nst][device][pending]")
{
    // Builds the same telemetry on two devices, with idle devices registered before, between and after them.
    const auto build_packet = [](size_t idle_devices, bool aggregate)
    {
        NstTestFixture fixture(use_fake_transport);
        fixture.nst->SetConfig(ConfigKey::ACTIVE, true);
        fixture.nst->SetConfig(ConfigKey::ENDPOINT_URL, std::string("fake://pending-idle"));
        if(aggregate)
            fixture.nst->SetConfig(ConfigKey::SYSTEM_UUID, std::optional<SystemUUID>{
                                                               SystemUUID{ 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16 }
            });

        uint64_t idle_device_id = 100;
        const auto add_idle_devices = [&]
        {
            for(size_t i = 0; i < idle_devices; ++i)
            {
                Device *idle = fixture.nst->AddDevice(kTestDeviceIanaId, kTestDeviceSchemaId, idle_device_id++);
                idle->AcquireReading(1, Nst::Precision::INT32);
                idle->AcquireSnapshot();
            }
        };
        add_idle_devices();
        Device *first = fixture.nst->AddDevice(kTestDeviceIanaId, kTestDeviceSchemaId, 2);
        add_idle_devices();
        Device *second = fixture.nst->AddDevice(kTestDeviceIanaId, kTestDeviceSchemaId, 3);
        add_idle_devices();
        Reading *first_reading = first->AcquireReading(-5, Nst::Precision::INT32);
        Reading *second_reading = second->AcquireReading(7, Nst::Precision::INT32);

        // One timestamp for the snapshot and one per added value, so every build is byte-identical
        TimestampOverrideGuard timestamps{ 1000, 1001, 1002, 1003 };
        Snapshot *snapshot = first->AcquireSnapshot();
        second_reading->AddValue(static_cast<int32_t>(22));
        first_reading->AddValue(static_cast<int32_t>(11));
        snapshot->AddValue(3, static_cast<int32_t>(33));
        second_reading->AddWindowReading(WindowReading{ .start_ms = 1, .end_ms = 2, .nsamples = 1, .min = 1, .max = 1, .average = 1 });
        first_reading->AddValue(static_cast<int32_t>(12));

        REQUIRE(fixture.nst->Dispatch());
        REQUIRE(fixture.fake_transport->packets.size() == 1);
        REQUIRE_FALSE(fixture.nst->Dispatch());
        return fixture.fake_transport->packets[0];
    };

    SECTION("one payload per device")
    {
        const auto reference = build_packet(0, false);
        CHECK(timeseries_device_ids(reference) == std::vector<uint64_t>{ packed_device_id(2), packed_device_id(3) });
        CHECK(build_packet(1, false) == reference);
        CHECK(build_packet(40, false) == reference);
    }

    SECTION("aggregate payload")
    {
        const auto reference = build_packet(0, true);
        AggregateView view(reference);
        REQUIRE(view.root->aggregate_readings()->size() == 2);
        CHECK(view.root->aggregate_readings()->Get(0)->value_as_Timeseries()->device_uuidv8()->device_id() == packed_device_id(2));
        CHECK(view.root->aggregate_readings()->Get(1)->value_as_Timeseries()->device_uuidv8()->device_id() == packed_device_id(3));
        CHECK(build_packet(1, true) == reference);
        CHECK(build_packet(40, true) == reference);
    }
}

TEST_CASE("Pending devices - every buffering path lists its device", "[nst][device][pending]")
{
    NstTestFixture fixture(use_fake_transport);
    fixture.nst->SetConfig(ConfigKey::ACTIVE, true);
    fixture.nst->SetConfig(ConfigKey::ENDPOINT_URL, std::string("fake://pending-paths"));
    Device *target = fixture.nst->AddDevice(kTestDeviceIanaId, kTestDeviceSchemaId, 2);
    fixture.nst->AddDevice(kTestDeviceIanaId, kTestDeviceSchemaId, 3);
    Reading *reading = target->AcquireReading(1, Nst::Precision::INT32);
    Snapshot *snapshot = target->AcquireSnapshot();
    REQUIRE(NstUnitTest::PendingDevices(fixture.nst).empty());

    SECTION("reading value")
    {
        reading->AddValue(static_cast<int32_t>(1));
    }

    SECTION("window reading")
    {
        reading->AddWindowReading(WindowReading{ .start_ms = 1, .end_ms = 2, .nsamples = 1, .min = 1, .max = 1, .average = 1 });
    }

    SECTION("snapshot value")
    {
        snapshot->AddValue(1, static_cast<int32_t>(1));
    }

    CHECK(NstUnitTest::PendingDevices(fixture.nst) == std::vector<const Device *>{ target });
    REQUIRE(fixture.nst->Dispatch());
    REQUIRE(fixture.fake_transport->packets.size() == 1);
    CHECK(timeseries_device_ids(fixture.fake_transport->packets[0]) == std::vector<uint64_t>{ packed_device_id(2) });

    // The dispatch emptied the list, so there is nothing left to send
    CHECK(NstUnitTest::PendingDevices(fixture.nst).empty());
    CHECK_FALSE(fixture.nst->Dispatch());
    CHECK(fixture.fake_transport->packets.size() == 1);
}

TEST_CASE("Pending devices - packets keep the order of the device list", "[nst][device][pending]")
{
    NstTestFixture fixture(use_fake_transport);
    fixture.nst->SetConfig(ConfigKey::ACTIVE, true);
    fixture.nst->SetConfig(ConfigKey::ENDPOINT_URL, std::string("fake://pending-order"));
    Device *second = fixture.nst->AddDevice(kTestDeviceIanaId, kTestDeviceSchemaId, 2);
    Device *third = fixture.nst->AddDevice(kTestDeviceIanaId, kTestDeviceSchemaId, 3);
    Reading *first_reading = fixture.device->AcquireReading(1, Nst::Precision::INT32);
    Reading *second_reading = second->AcquireReading(1, Nst::Precision::INT32);
    Snapshot *third_snapshot = third->AcquireSnapshot();

    // Touched in reverse creation order, with the middle device left idle
    third_snapshot->AddValue(1, static_cast<int32_t>(3));
    first_reading->AddValue(static_cast<int32_t>(1));
    CHECK(NstUnitTest::PendingDevices(fixture.nst) == std::vector<const Device *>{ fixture.device, third });
    REQUIRE(fixture.nst->Dispatch());
    CHECK(timeseries_device_ids(fixture.fake_transport->packets.back()) == std::vector<uint64_t>{ packed_device_id(kTestDeviceId), packed_device_id(3) });

    // A dispatched device is listed again by its next value, and only the touched devices are sent
    second_reading->AddValue(static_cast<int32_t>(2));
    CHECK(NstUnitTest::PendingDevices(fixture.nst) == std::vector<const Device *>{ second });
    REQUIRE(fixture.nst->Dispatch());
    CHECK(timeseries_device_ids(fixture.fake_transport->packets.back()) == std::vector<uint64_t>{ packed_device_id(2) });

    third_snapshot->AddValue(1, static_cast<int32_t>(4));
    second_reading->AddValue(static_cast<int32_t>(5));
    first_reading->AddValue(static_cast<int32_t>(6));
    first_reading->AddValue(static_cast<int32_t>(7));
    CHECK(NstUnitTest::PendingDevices(fixture.nst) == std::vector<const Device *>{ fixture.device, second, third });
    REQUIRE(fixture.nst->Dispatch());
    REQUIRE(fixture.fake_transport->packets.size() == 3);
    const auto payloads = parse_payloads(fixture.fake_transport->packets.back());
    CHECK(timeseries_device_ids(fixture.fake_transport->packets.back()) == std::vector<uint64_t>{ packed_device_id(kTestDeviceId), packed_device_id(2), packed_device_id(3) });
    const auto *first_payload = flatbuffers::GetRoot<nst::protocol::Timeseries>(payloads[0].data);
    size_t first_value_count = 0;
    for(const auto *item : *first_payload->readings()->Get(0)->instances_as_InstanceReadingsArrayInt32()->items())
        first_value_count += item->values()->size();
    CHECK(first_value_count == 2);
    CHECK_FALSE(fixture.nst->Dispatch());
}

TEST_CASE("Pending devices - removing and adding devices keeps the order", "[nst][device][pending]")
{
    NstTestFixture fixture(use_fake_transport);
    fixture.nst->SetConfig(ConfigKey::ACTIVE, true);
    fixture.nst->SetConfig(ConfigKey::ENDPOINT_URL, std::string("fake://pending-remove"));
    Device *second = fixture.nst->AddDevice(kTestDeviceIanaId, kTestDeviceSchemaId, 2);
    Device *third = fixture.nst->AddDevice(kTestDeviceIanaId, kTestDeviceSchemaId, 3);
    Reading *first_reading = fixture.device->AcquireReading(1, Nst::Precision::INT32);
    Reading *second_reading = second->AcquireReading(1, Nst::Precision::INT32);
    Reading *third_reading = third->AcquireReading(1, Nst::Precision::INT32);

    // A removed device takes its buffered values with it and leaves the list
    third_reading->AddValue(static_cast<int32_t>(3));
    second_reading->AddValue(static_cast<int32_t>(2));
    fixture.nst->RemoveDevice(second);
    CHECK(NstUnitTest::PendingDevices(fixture.nst) == std::vector<const Device *>{ third });

    // A device added after a removal goes last, also when it is touched first
    Device *fourth = fixture.nst->AddDevice(kTestDeviceIanaId, kTestDeviceSchemaId, 4);
    Reading *fourth_reading = fourth->AcquireReading(1, Nst::Precision::INT32);
    fourth_reading->AddValue(static_cast<int32_t>(4));
    first_reading->AddValue(static_cast<int32_t>(1));
    CHECK(NstUnitTest::PendingDevices(fixture.nst) == std::vector<const Device *>{ fixture.device, third, fourth });
    REQUIRE(fixture.nst->Dispatch());
    CHECK(timeseries_device_ids(fixture.fake_transport->packets.back()) == std::vector<uint64_t>{ packed_device_id(kTestDeviceId), packed_device_id(3), packed_device_id(4) });

    // The identity of the removed device comes back as a new device at the end of the list
    Device *second_again = fixture.nst->AddDevice(kTestDeviceIanaId, kTestDeviceSchemaId, 2);
    Reading *second_again_reading = second_again->AcquireReading(1, Nst::Precision::INT32);
    second_again_reading->AddValue(static_cast<int32_t>(22));
    third_reading->AddValue(static_cast<int32_t>(33));
    REQUIRE(fixture.nst->Dispatch());
    CHECK(timeseries_device_ids(fixture.fake_transport->packets.back()) == std::vector<uint64_t>{ packed_device_id(3), packed_device_id(2) });

    // Removing the only device with buffered telemetry leaves nothing to send
    fourth_reading->AddValue(static_cast<int32_t>(44));
    fixture.nst->RemoveDevice(fourth);
    CHECK(NstUnitTest::PendingDevices(fixture.nst).empty());
    CHECK_FALSE(fixture.nst->Dispatch());
    CHECK(fixture.fake_transport->packets.size() == 2);
}

TEST_CASE("Pending devices - failed additions and failed dispatches", "[nst][device][pending]")
{
    NstTestFixture fixture(use_fake_transport);
    Device *second = fixture.nst->AddDevice(kTestDeviceIanaId, kTestDeviceSchemaId, 2);
    Reading *first_reading = fixture.device->AcquireReading(1, Nst::Precision::INT32);
    Reading *second_reading = second->AcquireReading(1, Nst::Precision::INT32);

    SECTION("a rejected value leaves no payload behind")
    {
        // No transport yet: the value is rolled back
        REQUIRE_THROWS(first_reading->AddValue(static_cast<int32_t>(1)));
        fixture.nst->SetConfig(ConfigKey::ACTIVE, true);
        fixture.nst->SetConfig(ConfigKey::ENDPOINT_URL, std::string("fake://pending-rejected"));
        CHECK_FALSE(fixture.nst->Dispatch());
        second_reading->AddValue(static_cast<int32_t>(2));
        REQUIRE(fixture.nst->Dispatch());
        CHECK(timeseries_device_ids(fixture.fake_transport->packets.back()) == std::vector<uint64_t>{ packed_device_id(2) });
        first_reading->AddValue(static_cast<int32_t>(3));
        REQUIRE(fixture.nst->Dispatch());
        CHECK(timeseries_device_ids(fixture.fake_transport->packets.back()) == std::vector<uint64_t>{ packed_device_id(kTestDeviceId) });
    }

    SECTION("discard empties the list")
    {
        fixture.nst->SetConfig(ConfigKey::ACTIVE, true);
        fixture.nst->SetConfig(ConfigKey::ENDPOINT_URL, std::string("fake://pending-discard"));
        second_reading->AddValue(static_cast<int32_t>(2));
        first_reading->AddValue(static_cast<int32_t>(1));
        fixture.fake_transport->send_exception = std::make_exception_ptr(std::runtime_error("send failed"));
        REQUIRE_FALSE(fixture.nst->Dispatch());
        fixture.fake_transport->send_exception = nullptr;
        CHECK(NstUnitTest::PendingDevices(fixture.nst).empty());
        CHECK_FALSE(fixture.nst->Dispatch());

        // Only the value added after the discard is sent
        second_reading->AddValue(static_cast<int32_t>(4));
        REQUIRE(fixture.nst->Dispatch());
        REQUIRE(fixture.fake_transport->packets.size() == 1);
        CHECK(timeseries_device_ids(fixture.fake_transport->packets[0]) == std::vector<uint64_t>{ packed_device_id(2) });
        const auto *timeseries = parse_timeseries_payload(fixture.fake_transport->packets[0]);
        CHECK(timeseries->readings()->Get(0)->instances_as_InstanceReadingsArrayInt32()->items()->Get(0)->values()->size() == 1);
    }

    SECTION("retain keeps the list for the retry")
    {
        fixture.nst->SetConfig(ConfigKey::ACTIVE, true);
        fixture.nst->SetConfig(ConfigKey::ENDPOINT_URL, std::string("fake://pending-retain"));
        fixture.nst->SetConfig(ConfigKey::DISPATCH_FAILURE_POLICY, DispatchFailurePolicy::RETAIN_BUFFERED);
        second_reading->AddValue(static_cast<int32_t>(2));
        first_reading->AddValue(static_cast<int32_t>(1));
        fixture.fake_transport->send_exception = std::make_exception_ptr(std::runtime_error("send failed"));
        REQUIRE_FALSE(fixture.nst->Dispatch());
        fixture.fake_transport->send_exception = nullptr;
        CHECK(NstUnitTest::PendingDevices(fixture.nst) == std::vector<const Device *>{ fixture.device, second });
        REQUIRE(fixture.nst->Dispatch());
        REQUIRE(fixture.fake_transport->packets.size() == 1);
        CHECK(timeseries_device_ids(fixture.fake_transport->packets[0]) == std::vector<uint64_t>{ packed_device_id(kTestDeviceId), packed_device_id(2) });
        CHECK_FALSE(fixture.nst->Dispatch());
    }

    SECTION("an overflow flush lists the device of the new value again")
    {
        fixture.nst->SetConfig(ConfigKey::ACTIVE, true);
        fixture.nst->SetConfig(ConfigKey::ENDPOINT_URL, std::string("fake://pending-overflow"));
        second_reading->AddValue(static_cast<int32_t>(2));
        fixture.nst->SetConfig(ConfigKey::TRANSPORT_PACKET_SIZE, static_cast<uint64_t>(NstUnitTest::CallBuildPacket(fixture.nst).size()));

        // Does not fit next to the buffered value: the buffered packet is sent first
        first_reading->AddValue(static_cast<int32_t>(1));
        REQUIRE(fixture.fake_transport->packets.size() == 1);
        CHECK(timeseries_device_ids(fixture.fake_transport->packets[0]) == std::vector<uint64_t>{ packed_device_id(2) });
        CHECK(NstUnitTest::PendingDevices(fixture.nst) == std::vector<const Device *>{ fixture.device });
        REQUIRE(fixture.nst->Dispatch());
        REQUIRE(fixture.fake_transport->packets.size() == 2);
        CHECK(timeseries_device_ids(fixture.fake_transport->packets[1]) == std::vector<uint64_t>{ packed_device_id(kTestDeviceId) });
        CHECK_FALSE(fixture.nst->Dispatch());
    }
}

// Sensor ID and INT32 values of every reading in a packet, per timeseries payload in packet order
static std::vector<std::vector<std::pair<int32_t, std::vector<int32_t>>>> timeseries_int32_values(const std::vector<uint8_t> &packet)
{
    std::vector<std::vector<std::pair<int32_t, std::vector<int32_t>>>> devices;
    for(const auto &payload : parse_payloads(packet))
    {
        REQUIRE(payload.header.payload_type_id == PAYLOAD_TYPE_TIMESERIES_V1);
        auto &readings = devices.emplace_back();
        for(const auto *reading : *flatbuffers::GetRoot<nst::protocol::Timeseries>(payload.data)->readings())
        {
            auto &entry = readings.emplace_back(reading->sensor_id(), std::vector<int32_t>{});
            for(const auto *item : *reading->instances_as_InstanceReadingsArrayInt32()->items())
                entry.second.insert(entry.second.end(), item->values()->begin(), item->values()->end());
        }
    }
    return devices;
}

TEST_CASE("Device payloads - a kept payload follows every change of its device", "[nst][device][payload]")
{
    using Values = std::vector<std::vector<std::pair<int32_t, std::vector<int32_t>>>>;
    NstTestFixture fixture(use_fake_transport);
    fixture.nst->SetConfig(ConfigKey::ACTIVE, true);
    fixture.nst->SetConfig(ConfigKey::ENDPOINT_URL, std::string("fake://device-payloads"));
    Device *second = fixture.nst->AddDevice(kTestDeviceIanaId, kTestDeviceSchemaId, 2);
    Reading *first_a = fixture.device->AcquireReading(1, Nst::Precision::INT32);
    Reading *first_b = fixture.device->AcquireReading(2, Nst::Precision::INT32);
    Reading *second_a = second->AcquireReading(1, Nst::Precision::INT32);
    const auto &packets = fixture.fake_transport->packets;

    SECTION("values added to devices in turn")
    {
        first_a->AddValue(int32_t{ 1 });
        second_a->AddValue(int32_t{ 2 });
        first_b->AddValue(int32_t{ 3 });
        first_a->AddValue(int32_t{ 4 });
        const auto kept = NstUnitTest::CheckKeptPayloads(fixture.nst);
        CHECK(kept.kept == 2);
        CHECK(kept.stale == 0);
        REQUIRE(fixture.nst->Dispatch());
        REQUIRE(packets.size() == 1);
        CHECK(timeseries_int32_values(packets[0])
              == Values{
                  { { 1, { 1, 4 } }, { 2, { 3 } } },
                  { { 1, { 2 } } }
        });

        // Nothing of the sent values is left in a payload
        CHECK(NstUnitTest::CheckKeptPayloads(fixture.nst).stale == 0);
        second_a->AddValue(int32_t{ 5 });
        REQUIRE(fixture.nst->Dispatch());
        CHECK(timeseries_int32_values(packets[1]) == Values{ { { 1, { 5 } } } });
    }

    SECTION("a released reading takes its values out of the payload")
    {
        first_a->AddValue(int32_t{ 1 });
        first_b->AddValue(int32_t{ 2 });
        second_a->AddValue(int32_t{ 3 });
        fixture.device->ReleaseReading(first_a);
        CHECK(NstUnitTest::CheckKeptPayloads(fixture.nst).stale == 0);
        REQUIRE(fixture.nst->Dispatch());
        CHECK(timeseries_int32_values(packets[0]) == Values{ { { 2, { 2 } } }, { { 1, { 3 } } } });

        second_a->AddValue(int32_t{ 4 });
        second->ReleaseReading(second_a);
        CHECK(NstUnitTest::CheckKeptPayloads(fixture.nst).stale == 0);
        CHECK_FALSE(fixture.nst->Dispatch());
        REQUIRE(packets.size() == 1);
    }

    SECTION("a released snapshot takes its values out of the payload")
    {
        Snapshot *snapshot = fixture.device->AcquireSnapshot();
        snapshot->AddValue(7, int32_t{ 70 });
        first_a->AddValue(int32_t{ 1 });
        fixture.device->ReleaseSnapshot(snapshot);
        CHECK(NstUnitTest::CheckKeptPayloads(fixture.nst).stale == 0);
        REQUIRE(fixture.nst->Dispatch());
        const auto *timeseries = parse_timeseries_payload(packets[0]);
        CHECK(timeseries->snapshots() == nullptr);
        CHECK(timeseries_int32_values(packets[0]) == Values{ { { 1, { 1 } } } });
    }

    SECTION("a value that overflows the packet is sent once, in the next packet")
    {
        second_a->AddValue(int32_t{ 2 });
        fixture.nst->SetConfig(ConfigKey::TRANSPORT_PACKET_SIZE, static_cast<uint64_t>(NstUnitTest::CallBuildPacket(fixture.nst).size()));

        // Each value fills a packet, so each addition sends the value buffered before it
        first_a->AddValue(int32_t{ 1 });
        CHECK(NstUnitTest::CheckKeptPayloads(fixture.nst).stale == 0);
        first_a->AddValue(int32_t{ 5 });
        CHECK(NstUnitTest::CheckKeptPayloads(fixture.nst).stale == 0);
        second_a->AddValue(int32_t{ 6 });
        CHECK(NstUnitTest::CheckKeptPayloads(fixture.nst).stale == 0);
        REQUIRE(fixture.nst->Dispatch());
        REQUIRE(packets.size() == 4);
        CHECK(timeseries_int32_values(packets[0]) == Values{ { { 1, { 2 } } } });
        CHECK(timeseries_int32_values(packets[1]) == Values{ { { 1, { 1 } } } });
        CHECK(timeseries_int32_values(packets[2]) == Values{ { { 1, { 5 } } } });
        CHECK(timeseries_int32_values(packets[3]) == Values{ { { 1, { 6 } } } });
        CHECK(timeseries_device_ids(packets[3]) == std::vector<uint64_t>{ packed_device_id(2) });
    }

    SECTION("a rejected value is not in the payload")
    {
        first_a->AddValue(int32_t{ 1 });
        const uint64_t packet_size = NstUnitTest::CallBuildPacket(fixture.nst).size();
        REQUIRE(fixture.nst->Dispatch());

        // Too small for any value: the value is taken back out, and the device holds nothing
        fixture.nst->SetConfig(ConfigKey::TRANSPORT_PACKET_SIZE, packet_size - 1);
        REQUIRE_THROWS(first_a->AddValue(int32_t{ 2 }));
        CHECK(NstUnitTest::CheckKeptPayloads(fixture.nst).stale == 0);
        CHECK_FALSE(fixture.nst->Dispatch());
        fixture.nst->SetConfig(ConfigKey::TRANSPORT_PACKET_SIZE, packet_size);
        first_a->AddValue(int32_t{ 3 });
        REQUIRE(fixture.nst->Dispatch());
        REQUIRE(packets.size() == 2);
        CHECK(timeseries_int32_values(packets[1]) == Values{ { { 1, { 3 } } } });
    }

    SECTION("values added with and without a system UUID")
    {
        first_a->AddValue(int32_t{ 1 });
        fixture.nst->SetConfig(ConfigKey::SYSTEM_UUID, std::optional<SystemUUID>(SystemUUID{ 1, 2, 3 }));
        first_a->AddValue(int32_t{ 2 });
        second_a->AddValue(int32_t{ 3 });
        CHECK(NstUnitTest::CheckKeptPayloads(fixture.nst).stale == 0);
        fixture.nst->SetConfig(ConfigKey::SYSTEM_UUID, std::optional<SystemUUID>());
        first_b->AddValue(int32_t{ 4 });
        CHECK(NstUnitTest::CheckKeptPayloads(fixture.nst).stale == 0);
        REQUIRE(fixture.nst->Dispatch());
        CHECK(timeseries_int32_values(packets[0])
              == Values{
                  { { 1, { 1, 2 } }, { 2, { 4 } } },
                  { { 1, { 3 } } }
        });
    }
}

TEST_CASE("Device payloads - kept payloads match the buffered values after mixed operations", "[nst][device][payload]")
{
    NstTestFixture fixture(use_fake_transport);
    fixture.nst->SetConfig(ConfigKey::ACTIVE, true);
    fixture.nst->SetConfig(ConfigKey::ENDPOINT_URL, std::string("fake://device-payloads-mixed"));
    fixture.nst->SetConfig(ConfigKey::TRANSPORT_PACKET_SIZE, 420ULL);

    struct TestDevice
    {
        Device *device;
        std::array<Reading *, 3> readings;
        Snapshot *snapshot;
    };
    std::vector<TestDevice> devices;
    for(uint64_t id = 1; id <= 4; ++id)
    {
        Device *device = id == kTestDeviceId ? fixture.device : fixture.nst->AddDevice(kTestDeviceIanaId, kTestDeviceSchemaId, id);
        devices.push_back(TestDevice{
            device, { device->AcquireReading(1, Nst::Precision::INT32), device->AcquireReading(2, Nst::Precision::FLOAT64), device->AcquireReading(3, Nst::Precision::UINT16) },
            device->AcquireSnapshot()
        });
    }

    // A fixed sequence: additions of every kind, dispatches that work and fail, readings released and
    // acquired again, and the system UUID switched on and off. Values that cannot be added are skipped.
    uint32_t state = 12345;
    const auto next = [&state](uint32_t bound)
    {
        state = state * 1664525U + 1013904223U;
        return (state >> 8U) % bound;
    };
    size_t kept_total = 0;
    bool aggregate = false;
    for(int step = 0; step < 3000; ++step)
    {
        TestDevice &target = devices[next(4)];
        const uint32_t reading = next(3);
        const uint32_t operation = next(100);
        try
        {
            if(operation < 55)
            {
                if(reading == 0)
                    target.readings[0]->AddValue(static_cast<int32_t>(step));
                else if(reading == 1)
                    target.readings[1]->AddValue(static_cast<double>(step) * 0.5);
                else
                    target.readings[2]->AddValue(static_cast<uint16_t>(step));
            }
            else if(operation < 62)
                target.readings[reading]->AddWindowReading(WindowReading{ 1000, 2000, 4, 1.0, 9.0, 5.0 });
            else if(operation < 72)
                target.snapshot->AddValue(static_cast<int32_t>(next(5)), static_cast<int32_t>(step));
            else if(operation < 82)
                fixture.nst->Dispatch();
            else if(operation < 87)
            {
                target.device->ReleaseReading(target.readings[0]);
                target.readings[0] = target.device->AcquireReading(1, Nst::Precision::INT32);
            }
            else if(operation < 90)
            {
                target.device->ReleaseSnapshot(target.snapshot);
                target.snapshot = target.device->AcquireSnapshot();
            }
            else if(operation < 93)
            {
                const std::array<uint8_t, 6> raw{ 1, 2, 3, 4, 5, 6 };
                fixture.nst->AddRawPayload(1, 1, raw.data(), static_cast<uint16_t>(raw.size()));
            }
            else if(operation < 96)
            {
                fixture.fake_transport->send_exception = std::make_exception_ptr(std::runtime_error("send failed"));
                fixture.nst->Dispatch();
                fixture.fake_transport->send_exception = nullptr;
            }
            else if(operation < 98)
            {
                aggregate = !aggregate;
                fixture.nst->SetConfig(ConfigKey::SYSTEM_UUID, aggregate ? std::optional<SystemUUID>(SystemUUID{ 9 }) : std::optional<SystemUUID>());
            }
            else
                fixture.nst->SetConfig(ConfigKey::DISPATCH_FAILURE_POLICY, next(2) == 0 ? DispatchFailurePolicy::DISCARD_BUFFERED : DispatchFailurePolicy::RETAIN_BUFFERED);
        }
        catch(const std::runtime_error &)
        {
            fixture.fake_transport->send_exception = nullptr;
        }

        const auto kept = NstUnitTest::CheckKeptPayloads(fixture.nst);
        kept_total += kept.kept;
        if(kept.stale != 0)
            FAIL("a kept payload is stale after step " << step << ", operation " << operation);
    }
    // Payloads were kept between steps, so the comparison above was not empty
    CHECK(kept_total > 3000);
    for(const auto &packet : fixture.fake_transport->packets)
        REQUIRE(packet.size() <= 420);
}

TEST_CASE("Pending readings - idle readings do not change the payload", "[nst][device][pending]")
{
    using Values = std::vector<std::vector<std::pair<int32_t, std::vector<int32_t>>>>;
    NstTestFixture fixture(use_fake_transport);
    fixture.nst->SetConfig(ConfigKey::ACTIVE, true);
    fixture.nst->SetConfig(ConfigKey::ENDPOINT_URL, std::string("fake://pending-readings"));
    std::vector<Reading *> readings;
    for(int32_t id = 1; id <= 50; ++id)
        readings.push_back(fixture.device->AcquireReading(id, Nst::Precision::INT32));
    const auto &packets = fixture.fake_transport->packets;
    CHECK(NstUnitTest::PendingReadings(fixture.nst, fixture.device).empty());

    SECTION("readings touched out of order are sent in the order they were acquired")
    {
        readings[39]->AddValue(int32_t{ 400 });
        readings[2]->AddValue(int32_t{ 30 });
        readings[16]->AddValue(int32_t{ 170 });
        readings[2]->AddValue(int32_t{ 31 });
        CHECK(NstUnitTest::PendingReadings(fixture.nst, fixture.device) == std::vector<size_t>{ 2, 16, 39 });
        CHECK(NstUnitTest::CheckKeptPayloads(fixture.nst).stale == 0);
        REQUIRE(fixture.nst->Dispatch());
        CHECK(timeseries_int32_values(packets[0])
              == Values{
                  { { 3, { 30, 31 } }, { 17, { 170 } }, { 40, { 400 } } }
        });
        CHECK(NstUnitTest::PendingReadings(fixture.nst, fixture.device).empty());
        CHECK_FALSE(fixture.nst->Dispatch());
    }

    SECTION("window readings list their reading")
    {
        readings[9]->AddWindowReading(WindowReading{ 1000, 2000, 4, 1.0, 9.0, 5.0 });
        CHECK(NstUnitTest::PendingReadings(fixture.nst, fixture.device) == std::vector<size_t>{ 9 });
        CHECK(NstUnitTest::CheckKeptPayloads(fixture.nst).stale == 0);
        REQUIRE(fixture.nst->Dispatch());
        const auto *timeseries = parse_timeseries_payload(packets[0]);
        REQUIRE(timeseries->readings()->size() == 1);
        CHECK(timeseries->readings()->Get(0)->sensor_id() == 10);
        CHECK(NstUnitTest::PendingReadings(fixture.nst, fixture.device).empty());
    }

    SECTION("a released reading leaves the list, and a new reading is listed last")
    {
        readings[4]->AddValue(int32_t{ 50 });
        readings[1]->AddValue(int32_t{ 20 });
        fixture.device->ReleaseReading(readings[1]);
        Reading *again = fixture.device->AcquireReading(2, Nst::Precision::INT32);
        again->AddValue(int32_t{ 21 });
        readings[0]->AddValue(int32_t{ 10 });
        // The released reading was second; the reading acquired in its place is last
        CHECK(NstUnitTest::PendingReadings(fixture.nst, fixture.device) == std::vector<size_t>{ 0, 3, 49 });
        REQUIRE(fixture.nst->Dispatch());
        CHECK(timeseries_int32_values(packets[0])
              == Values{
                  { { 1, { 10 } }, { 5, { 50 } }, { 2, { 21 } } }
        });
    }

    SECTION("a value that overflows the packet lists its reading again")
    {
        readings[7]->AddValue(int32_t{ 80 });
        fixture.nst->SetConfig(ConfigKey::TRANSPORT_PACKET_SIZE, static_cast<uint64_t>(NstUnitTest::CallBuildPacket(fixture.nst).size()));
        readings[7]->AddValue(int32_t{ 81 });
        readings[3]->AddValue(int32_t{ 40 });
        CHECK(NstUnitTest::PendingReadings(fixture.nst, fixture.device) == std::vector<size_t>{ 3 });
        REQUIRE(fixture.nst->Dispatch());
        REQUIRE(packets.size() == 3);
        CHECK(timeseries_int32_values(packets[0]) == Values{ { { 8, { 80 } } } });
        CHECK(timeseries_int32_values(packets[1]) == Values{ { { 8, { 81 } } } });
        CHECK(timeseries_int32_values(packets[2]) == Values{ { { 4, { 40 } } } });
    }

    SECTION("a rejected value leaves nothing to send")
    {
        // No transport yet: the value is taken back out, and its reading stays listed without a value
        NstTestFixture unconfigured(use_fake_transport);
        Reading *reading = unconfigured.device->AcquireReading(1, Nst::Precision::INT32);
        REQUIRE_THROWS(reading->AddValue(int32_t{ 1 }));
        CHECK(NstUnitTest::PendingReadings(unconfigured.nst, unconfigured.device) == std::vector<size_t>{ 0 });
        unconfigured.nst->SetConfig(ConfigKey::ACTIVE, true);
        unconfigured.nst->SetConfig(ConfigKey::ENDPOINT_URL, std::string("fake://pending-readings-rejected"));
        CHECK_FALSE(unconfigured.nst->Dispatch());
        reading->AddValue(int32_t{ 2 });
        REQUIRE(unconfigured.nst->Dispatch());
        CHECK(timeseries_int32_values(unconfigured.fake_transport->packets[0]) == Values{ { { 1, { 2 } } } });
        CHECK(NstUnitTest::PendingReadings(unconfigured.nst, unconfigured.device).empty());
    }
}

TEST_CASE("Readings built one after another carry only their own values", "[nst][reading][payload]")
{
    using Values = std::vector<std::vector<std::pair<int32_t, std::vector<int32_t>>>>;
    NstTestFixture fixture(use_fake_transport);
    fixture.nst->SetConfig(ConfigKey::ACTIVE, true);
    fixture.nst->SetConfig(ConfigKey::ENDPOINT_URL, std::string("fake://readings-in-turn"));
    const auto &packets = fixture.fake_transport->packets;

    SECTION("a long reading before a short one, with and without an interval")
    {
        Reading *first = fixture.device->AcquireReading(1, Nst::Precision::INT32);
        Reading *second = fixture.device->AcquireReading(2, Nst::Precision::INT32);
        Reading *third = fixture.device->AcquireReading(3, Nst::Precision::INT32, 100);
        for(int32_t value = 10; value < 15; ++value)
            first->AddValue(value);
        second->AddValue(int32_t{ 20 });
        for(int32_t value = 30; value < 33; ++value)
            third->AddValue(value);
        REQUIRE(fixture.nst->Dispatch());
        CHECK(timeseries_int32_values(packets[0])
              == Values{
                  { { 1, { 10, 11, 12, 13, 14 } }, { 2, { 20 } }, { 3, { 30, 31, 32 } } }
        });
        const auto *readings = parse_timeseries_payload(packets[0])->readings();
        CHECK(readings->Get(0)->instances_as_InstanceReadingsArrayInt32()->items()->Get(0)->time_offsets()->size() == 5);
        CHECK(readings->Get(1)->instances_as_InstanceReadingsArrayInt32()->items()->Get(0)->time_offsets()->size() == 1);
        CHECK(readings->Get(2)->instances_as_InstanceReadingsArrayInt32()->items()->Get(0)->time_offsets() == nullptr);

        third->AddValue(int32_t{ 33 });
        first->AddValue(int32_t{ 15 });
        REQUIRE(fixture.nst->Dispatch());
        CHECK(timeseries_int32_values(packets[1])
              == Values{
                  { { 1, { 15 } }, { 3, { 33 } } }
        });
    }

    SECTION("values more than 65535 ms apart are split, each part with its own values")
    {
        Reading *reading = fixture.device->AcquireReading(1, Nst::Precision::INT32);
        Reading *other = fixture.device->AcquireReading(2, Nst::Precision::INT32);
        {
            TimestampOverrideGuard timestamps({ 0x10000, 0x10001, 0x10002, 0x20000, 0x20005 });
            for(int32_t value = 1; value <= 4; ++value)
                reading->AddValue(value);
            other->AddValue(int32_t{ 9 });
        }
        REQUIRE(fixture.nst->Dispatch());
        const auto *items = parse_timeseries_payload(packets[0])->readings()->Get(0)->instances_as_InstanceReadingsArrayInt32()->items();
        REQUIRE(items->size() == 2);
        CHECK(std::vector<int32_t>(items->Get(0)->values()->begin(), items->Get(0)->values()->end()) == std::vector<int32_t>{ 1, 2, 3 });
        CHECK(std::vector<uint16_t>(items->Get(0)->time_offsets()->begin(), items->Get(0)->time_offsets()->end()) == std::vector<uint16_t>{ 0, 1, 2 });
        CHECK(std::vector<int32_t>(items->Get(1)->values()->begin(), items->Get(1)->values()->end()) == std::vector<int32_t>{ 4 });
        CHECK(std::vector<uint16_t>(items->Get(1)->time_offsets()->begin(), items->Get(1)->time_offsets()->end()) == std::vector<uint16_t>{ 0 });
        const auto *other_items = parse_timeseries_payload(packets[0])->readings()->Get(1)->instances_as_InstanceReadingsArrayInt32()->items();
        REQUIRE(other_items->size() == 1);
        CHECK(std::vector<uint16_t>(other_items->Get(0)->time_offsets()->begin(), other_items->Get(0)->time_offsets()->end()) == std::vector<uint16_t>{ 5 });
    }

    SECTION("boolean readings of different lengths")
    {
        Reading *first = fixture.device->AcquireReading(1, Nst::Precision::BOOL);
        Reading *second = fixture.device->AcquireReading(2, Nst::Precision::BOOL);
        for(const bool value : { true, false, true, true })
            first->AddValue(value);
        second->AddValue(false);
        REQUIRE(fixture.nst->Dispatch());
        const auto *readings = parse_timeseries_payload(packets[0])->readings();
        const auto *long_values = readings->Get(0)->instances_as_InstanceReadingsArrayBool()->items()->Get(0)->values();
        const auto *short_values = readings->Get(1)->instances_as_InstanceReadingsArrayBool()->items()->Get(0)->values();
        CHECK(std::vector<uint8_t>(long_values->begin(), long_values->end()) == std::vector<uint8_t>{ 1, 0, 1, 1 });
        CHECK(std::vector<uint8_t>(short_values->begin(), short_values->end()) == std::vector<uint8_t>{ 0 });
    }

    SECTION("two threads build their own readings")
    {
        const auto run = [](int32_t base, std::vector<std::vector<uint8_t>> &sent)
        {
            NstTestFixture own(use_fake_transport);
            own.nst->SetConfig(ConfigKey::ACTIVE, true);
            own.nst->SetConfig(ConfigKey::ENDPOINT_URL, std::string("fake://readings-per-thread"));
            Reading *reading = own.device->AcquireReading(1, Nst::Precision::INT32);
            for(int32_t round = 0; round < 200; ++round)
            {
                for(int32_t value = 0; value <= round % 7; ++value)
                    reading->AddValue(base + value);
                own.nst->Dispatch();
            }
            sent = own.fake_transport->packets;
        };
        std::vector<std::vector<uint8_t>> sent_a;
        std::vector<std::vector<uint8_t>> sent_b;
        std::thread thread_a(run, 1000, std::ref(sent_a));
        std::thread thread_b(run, 2000, std::ref(sent_b));
        thread_a.join();
        thread_b.join();
        for(const auto *sent : { &sent_a, &sent_b })
        {
            const int32_t base = sent == &sent_a ? 1000 : 2000;
            REQUIRE(sent->size() == 200);
            for(int32_t round = 0; round < 200; ++round)
            {
                std::vector<int32_t> expected;
                for(int32_t value = 0; value <= round % 7; ++value)
                    expected.push_back(base + value);
                REQUIRE(timeseries_int32_values((*sent)[static_cast<size_t>(round)]) == Values{ { { 1, expected } } });
            }
        }
    }
}

TEST_CASE("Worker wake-ups - none while no deadline changes", "[nst][worker][wakeups]")
{
    NstTestFixture fixture(use_fake_transport);
    fixture.nst->SetConfig(ConfigKey::ACTIVE, true);
    fixture.nst->SetConfig(ConfigKey::ENDPOINT_URL, std::string("fake://worker-wakeups"));
    auto *reading = fixture.device->AcquireReading(1, Nst::Precision::INT32);

    // Neither timer is on: values, dispatches and manifest changes leave the worker asleep
    uint64_t wakeups = NstUnitTest::WorkerWakeups(fixture.nst);
    for(int32_t value = 0; value < 100; ++value)
    {
        reading->AddValue(value);
        if(value % 10 == 9)
            REQUIRE(fixture.nst->Dispatch());
    }
    for(int32_t id = 1; id <= 20; ++id)
    {
        SensorInfo sensor;
        sensor.sensor_id = id;
        fixture.device->AddSensor(std::move(sensor));
    }
    REQUIRE(NstUnitTest::WorkerWakeups(fixture.nst) == wakeups);
    REQUIRE(fixture.fake_transport->packets.size() == 10);

    // Telemetry timer on: nothing is buffered, so there is still no deadline
    fixture.nst->SetConfig(ConfigKey::TELEMETRY_INTERVAL_MS, 60000ULL);
    fixture.nst->SetConfig(ConfigKey::TELEMETRY_AUTO_SEND, true);
    REQUIRE(NstUnitTest::WorkerWakeups(fixture.nst) == wakeups);
    REQUIRE(!NstUnitTest::TelemetryDeadline(fixture.nst));

    // The first value sets the deadline; the following values keep it
    reading->AddValue(int32_t{ 1 });
    REQUIRE(NstUnitTest::WorkerWakeups(fixture.nst) == wakeups + 1);
    const auto deadline = NstUnitTest::TelemetryDeadline(fixture.nst);
    REQUIRE(deadline);
    for(int32_t value = 0; value < 50; ++value)
        reading->AddValue(value);
    REQUIRE(NstUnitTest::WorkerWakeups(fixture.nst) == wakeups + 1);
    REQUIRE(NstUnitTest::TelemetryDeadline(fixture.nst) == deadline);

    // A dispatch clears the deadline; a dispatch with nothing buffered changes nothing
    REQUIRE(fixture.nst->Dispatch());
    REQUIRE(NstUnitTest::WorkerWakeups(fixture.nst) == wakeups + 2);
    REQUIRE(!NstUnitTest::TelemetryDeadline(fixture.nst));
    REQUIRE(!fixture.nst->Dispatch());
    REQUIRE(NstUnitTest::WorkerWakeups(fixture.nst) == wakeups + 2);

    // Manifest timer on: the deadline is set once, and further sensors keep it
    fixture.nst->SetConfig(ConfigKey::MANIFEST_INTERVAL_MS, 60000ULL);
    wakeups = NstUnitTest::WorkerWakeups(fixture.nst);
    fixture.nst->SetConfig(ConfigKey::MANIFEST_AUTO_SEND, true);
    REQUIRE(NstUnitTest::WorkerWakeups(fixture.nst) == wakeups + 1);
    for(int32_t id = 21; id <= 40; ++id)
    {
        SensorInfo sensor;
        sensor.sensor_id = id;
        fixture.device->AddSensor(std::move(sensor));
    }
    REQUIRE(NstUnitTest::WorkerWakeups(fixture.nst) == wakeups + 1);
}

TEST_CASE("Worker wake-ups - an earlier deadline reaches a sleeping worker", "[nst][worker][wakeups]")
{
    NstTestFixture fixture(use_fake_transport);
    fixture.nst->SetConfig(ConfigKey::ACTIVE, true);
    fixture.nst->SetConfig(ConfigKey::ENDPOINT_URL, std::string("fake://worker-earlier-deadline"));
    fixture.nst->SetConfig(ConfigKey::TELEMETRY_INTERVAL_MS, 600000ULL);
    fixture.nst->SetConfig(ConfigKey::TELEMETRY_AUTO_SEND, true);
    auto *reading = fixture.device->AcquireReading(1, Nst::Precision::INT32);
    reading->AddValue(int32_t{ 7 });
    for(int32_t value = 0; value < 20; ++value)
        reading->AddValue(value);

    // Wait until the worker sleeps towards the deadline ten minutes away: only then does the
    // shorter interval below need the notification to reach it
    const auto original = NstUnitTest::TelemetryDeadline(fixture.nst);
    REQUIRE(original);
    const auto asleep_by = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    while(NstUnitTest::WorkerSleepDeadline(fixture.nst) != original && std::chrono::steady_clock::now() < asleep_by)
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    REQUIRE(NstUnitTest::WorkerSleepDeadline(fixture.nst) == original);
    REQUIRE(fixture.fake_transport->successful_sends.load() == 0);

    fixture.nst->SetConfig(ConfigKey::TELEMETRY_INTERVAL_MS, 20ULL);
    const auto give_up = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    while(fixture.fake_transport->successful_sends.load() == 0 && std::chrono::steady_clock::now() < give_up)
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    REQUIRE(fixture.fake_transport->successful_sends.load() == 1);
    REQUIRE(!NstUnitTest::TelemetryDeadline(fixture.nst));
}

TEST_CASE("Core aggregate - UUID configuration owns bytes and supports runtime updates", "[nst][aggregate][config][c-api]")
{
    NstTestFixture fixture(use_fake_transport);
    CNstView c_nst(fixture.nst);
    SystemUUID bytes{};
    bool enabled = true;
    REQUIRE_FALSE(std::get<std::optional<SystemUUID>>(fixture.nst->GetConfig(ConfigKey::SYSTEM_UUID)));
    CHECK(NstUnitTest::CallConfigKeyToString(ConfigKey::SYSTEM_UUID) == "SYSTEM_UUID");
    CHECK(nst_config_set_system_uuid(nullptr, bytes.data()) == NST_STATUS_INVALID_ARGUMENT);
    CHECK(nst_config_get_system_uuid(nullptr, bytes.data(), &enabled) == NST_STATUS_INVALID_ARGUMENT);
    CHECK(nst_config_get_system_uuid(c_nst, nullptr, &enabled) == NST_STATUS_INVALID_ARGUMENT);
    CHECK(nst_config_get_system_uuid(c_nst, bytes.data(), nullptr) == NST_STATUS_INVALID_ARGUMENT);
    REQUIRE(nst_config_get_system_uuid(c_nst, bytes.data(), &enabled) == NST_STATUS_OK);
    CHECK_FALSE(enabled);
    CHECK(bytes == SystemUUID{});
    for(size_t i = 0; i < bytes.size(); ++i)
        bytes[i] = static_cast<uint8_t>(i * 17);
    const auto original = bytes;
    REQUIRE(nst_config_set_system_uuid(c_nst, bytes.data()) == NST_STATUS_OK);
    bytes.fill(0xff);
    REQUIRE(nst_config_get_system_uuid(c_nst, bytes.data(), &enabled) == NST_STATUS_OK);
    CHECK(enabled);
    CHECK(bytes == original);
    auto copy = std::get<std::optional<SystemUUID>>(fixture.nst->GetConfig(ConfigKey::SYSTEM_UUID));
    copy->fill(0xff);
    CHECK(std::get<std::optional<SystemUUID>>(fixture.nst->GetConfig(ConfigKey::SYSTEM_UUID)) == original);
    REQUIRE_THROWS_AS(fixture.nst->SetConfig(ConfigKey::SYSTEM_UUID, std::string("uuid")), std::bad_variant_access);
    CHECK(std::get<std::optional<SystemUUID>>(fixture.nst->GetConfig(ConfigKey::SYSTEM_UUID)) == original);
    REQUIRE(nst_config_set_system_uuid(c_nst, nullptr) == NST_STATUS_OK);
    REQUIRE(nst_config_get_system_uuid(c_nst, bytes.data(), &enabled) == NST_STATUS_OK);
    CHECK_FALSE(enabled);
    CHECK(bytes == SystemUUID{});
    REQUIRE(nst_config_set_system_uuid(c_nst, bytes.data()) == NST_STATUS_OK);
    REQUIRE(nst_config_get_system_uuid(c_nst, bytes.data(), &enabled) == NST_STATUS_OK);
    CHECK(enabled);
    CHECK(bytes == SystemUUID{});

    fixture.nst->SetConfig(ConfigKey::ENDPOINT_URL, std::string("fake://uuid"));
    fixture.nst->SetConfig(ConfigKey::ACTIVE, true);
    fixture.nst->SetConfig(ConfigKey::TELEMETRY_AUTO_SEND, true);
    fixture.nst->SetConfig(ConfigKey::TELEMETRY_INTERVAL_MS, uint64_t{ 10000 });
    auto *reading = fixture.device->AcquireReading(-1, Nst::Precision::INT32);
    reading->AddValue(int32_t{ -42 });
    const auto deadline = NstUnitTest::TelemetryDeadline(fixture.nst);
    REQUIRE(nst_config_set_system_uuid(c_nst, original.data()) == NST_STATUS_OK);
    CHECK(NstUnitTest::TelemetryDeadline(fixture.nst) == deadline);
    CHECK(fixture.fake_transport->packets.empty());
    REQUIRE(fixture.nst->Dispatch());
    AggregateView aggregate(fixture.fake_transport->packets.back());
    CHECK(std::equal(original.begin(), original.end(), aggregate.root->system_id()->begin()));
    reading->AddValue(int32_t{ 43 });
    REQUIRE(nst_config_set_system_uuid(c_nst, nullptr) == NST_STATUS_OK);
    REQUIRE(fixture.nst->Dispatch());
    CHECK(parse_payloads(fixture.fake_transport->packets.back())[0].header.iana_id == IANA_OCP_ID);
    CHECK(parse_payloads(fixture.fake_transport->packets.back())[0].header.payload_type_id == PAYLOAD_TYPE_TIMESERIES_V1);
    fixture.device->ReleaseReading(reading);
}

TEST_CASE("Core aggregate - preserves device order raw payloads and manifests", "[nst][aggregate][dispatch][manifest]")
{
    NstTestFixture fixture(use_fake_transport);
    fixture.nst->SetConfig(ConfigKey::ENDPOINT_URL, std::string("fake://aggregate"));
    fixture.nst->SetConfig(ConfigKey::ACTIVE, true);
    const SystemUUID uuid{ 0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15 };
    fixture.nst->SetConfig(ConfigKey::SYSTEM_UUID, std::optional<SystemUUID>{ uuid });
    fixture.nst->AddDevice(5703, 2, 2); // Empty device must not create an entry.
    auto *second = fixture.nst->AddDevice(12345, 3, 3);
    auto *first_reading = fixture.device->AcquireReading(INT32_MIN, Nst::Precision::INT32);
    auto *second_reading = second->AcquireReading(INT32_MAX, Nst::Precision::INT32);
    second_reading->AddValue(int32_t{ 9 });
    first_reading->AddValue(int32_t{ -9 });
    const uint8_t raw[]{ 0xff, 0, 0x7f };
    for(const auto type : { PAYLOAD_TYPE_TIMESERIES_V1, PAYLOAD_TYPE_AGGREGATE_TIMESERIES_V1, uint32_t{ 99 } })
        fixture.nst->AddRawPayload(IANA_NVIDIA_ID, type, raw, sizeof(raw));
    REQUIRE(fixture.nst->Dispatch());
    const auto &packet = fixture.fake_transport->packets.back();
    const auto payloads = parse_payloads(packet);
    REQUIRE(payloads.size() == 4);
    AggregateView view(packet);
    REQUIRE(view.root->system_id()->size() == 16);
    CHECK(std::equal(uuid.begin(), uuid.end(), view.root->system_id()->begin()));
    REQUIRE(view.root->aggregate_readings()->size() == 2);
    const auto *first = view.root->aggregate_readings()->Get(0)->value_as_Timeseries();
    const auto *last = view.root->aggregate_readings()->Get(1)->value_as_Timeseries();
    REQUIRE(first);
    REQUIRE(last);
    CHECK(first->device_uuidv8()->namespace_().iana_id() == kTestDeviceIanaId);
    CHECK(last->device_uuidv8()->namespace_().iana_id() == 12345);
    const auto first_urn = make_device_urn(kTestDeviceIanaId, kTestDeviceSchemaId, kTestDeviceId);
    const auto last_urn = make_device_urn(12345, 3, 3);
    CHECK(first->device_uuidv8()->namespace_().schema_id() == first_urn.schema_id);
    CHECK(first->device_uuidv8()->device_id() == first_urn.device_id);
    CHECK(last->device_uuidv8()->namespace_().schema_id() == last_urn.schema_id);
    CHECK(last->device_uuidv8()->device_id() == last_urn.device_id);
    CHECK(first->readings()->Get(0)->sensor_id() == INT32_MIN);
    CHECK(last->readings()->Get(0)->sensor_id() == INT32_MAX);
    for(size_t i = 1; i < payloads.size(); ++i)
    {
        CHECK(payloads[i].header.iana_id == IANA_NVIDIA_ID);
        CHECK(payloads[i].header.payload_type_id == (i == 1 ? 1 : i == 2 ? 3 : 99));
        CHECK(payloads[i].header.payload_size == sizeof(raw));
        CHECK(std::memcmp(payloads[i].data, raw, sizeof(raw)) == 0);
    }
    CHECK_FALSE(fixture.nst->Dispatch());
    fixture.nst->AddRawPayload(12345, 7, raw, sizeof(raw));
    REQUIRE(fixture.nst->Dispatch());
    const auto raw_only = parse_payloads(fixture.fake_transport->packets.back());
    REQUIRE(raw_only.size() == 1);
    CHECK(raw_only[0].header.iana_id == 12345);
    CHECK(raw_only[0].header.payload_type_id == 7);
    SensorInfo sensor;
    sensor.sensor_id = -1;
    fixture.device->AddSensor(sensor);
    fixture.nst->DispatchManifest();
    CHECK(parse_payloads(fixture.fake_transport->packets.back())[0].header.iana_id == IANA_OCP_ID);
    CHECK(parse_payloads(fixture.fake_transport->packets.back())[0].header.payload_type_id == PAYLOAD_TYPE_SENSOR_MANIFEST_V1);
    fixture.device->ReleaseReading(first_reading);
    second->ReleaseReading(second_reading);
}

TEST_CASE("Core aggregate - reuses complete type 1 telemetry generation", "[nst][aggregate][precision]")
{
    NstTestFixture fixture(use_fake_transport, 65535);
    fixture.nst->SetConfig(ConfigKey::ENDPOINT_URL, std::string("fake://aggregate-precision"));
    auto *snapshot = fixture.device->AcquireSnapshot();
    std::vector<Reading *> readings;
    const WindowReading window{ 1000, 2000, 4, 1.0, 9.0, 5.0 };
    auto add = [&](int32_t id, Nst::Precision precision, auto value)
    {
        auto *reading = fixture.device->AcquireReading(id, precision);
        readings.push_back(reading);
        reading->AddValue(value);
        if(precision != Nst::Precision::BOOL)
            reading->AddWindowReading(window);
        snapshot->AddValue(id, value);
    };
    add(0, Nst::Precision::INT16, int16_t{ -5 });
    add(-1, Nst::Precision::UINT16, uint16_t{ 6 });
    add(INT32_MIN, Nst::Precision::INT32, int32_t{ -12345 });
    add(INT32_MAX, Nst::Precision::UINT32, uint32_t{ 54321 });
    add(1, Nst::Precision::FLOAT32, 1.5f);
    add(2, Nst::Precision::FLOAT64, 2.5);
    add(3, Nst::Precision::BYTE, uint8_t{ 0x80 });
    add(4, Nst::Precision::BOOL, true);
    const auto original = NstUnitTest::CallBuildPacket(fixture.nst);
    fixture.nst->SetConfig(ConfigKey::SYSTEM_UUID, std::optional<SystemUUID>{ SystemUUID{} });
    const auto aggregated = NstUnitTest::CallBuildPacket(fixture.nst);
    AggregateView view(aggregated);
    REQUIRE(view.root->aggregate_readings()->size() == 1);
    const auto *device = view.root->aggregate_readings()->Get(0)->value_as_Timeseries();
    REQUIRE(device);
    CHECK(device->readings()->size() == 8);
    CHECK(device->snapshots()->Get(0)->readings()->size() == 8);
    // The shared serializer emits identical leaf bytes; only the root prefix differs.
    const auto original_payload = parse_payloads(original)[0];
    const auto aggregate_payload = parse_payloads(aggregated)[0];
    REQUIRE(original_payload.header.payload_size > 8);
    const auto leaf_size = original_payload.header.payload_size - 8;
    CHECK(std::equal(original_payload.data + 8, original_payload.data + original_payload.header.payload_size, aggregate_payload.data + aggregate_payload.header.payload_size - leaf_size));
    fixture.device->ReleaseSnapshot(snapshot);
    for(auto *reading : readings)
        fixture.device->ReleaseReading(reading);
}

TEST_CASE("Core aggregate - overhead participates in transactional overflow", "[nst][aggregate][overflow]")
{
    NstTestFixture fixture(use_fake_transport);
    fixture.nst->SetConfig(ConfigKey::ENDPOINT_URL, std::string("fake://aggregate-overflow"));
    fixture.nst->SetConfig(ConfigKey::ACTIVE, true);
    fixture.nst->SetConfig(ConfigKey::SYSTEM_UUID, std::optional<SystemUUID>{ SystemUUID{} });
    auto *reading = fixture.device->AcquireReading(0, Nst::Precision::INT32);
    reading->AddValue(int32_t{ 1 });
    const auto limit = NstUnitTest::CallBuildPacket(fixture.nst).size();
    fixture.nst->SetConfig(ConfigKey::TRANSPORT_PACKET_SIZE, uint64_t{ limit });
    for(int32_t i = 2; i <= 12; ++i)
        reading->AddValue(i);
    REQUIRE(fixture.nst->Dispatch());
    REQUIRE(fixture.fake_transport->packets.size() > 1);
    size_t total_values = 0;
    for(const auto &packet : fixture.fake_transport->packets)
    {
        CHECK(packet.size() <= limit);
        AggregateView view(packet);
        total_values += view.root->aggregate_readings()->Get(0)->value_as_Timeseries()->readings()->Get(0)->instances_as_InstanceReadingsArrayInt32()->items()->Get(0)->values()->size();
    }
    CHECK(total_values == 12);
    fixture.fake_transport->packets.clear();
    fixture.nst->SetConfig(ConfigKey::TRANSPORT_PACKET_SIZE, uint64_t{ 14 });
    REQUIRE_THROWS_AS(reading->AddValue(int32_t{ 99 }), std::runtime_error);
    CHECK_FALSE(fixture.nst->Dispatch());
    CHECK(fixture.fake_transport->packets.empty());
    fixture.nst->SetConfig(ConfigKey::TRANSPORT_PACKET_SIZE, uint64_t{ limit });
    reading->AddValue(int32_t{ 42 });
    const uint8_t raw = 7;
    fixture.nst->AddRawPayload(12345, 7, &raw, 1);
    REQUIRE(fixture.nst->Dispatch());
    REQUIRE(fixture.fake_transport->packets.size() == 2);
    CHECK(parse_payloads(fixture.fake_transport->packets.back())[0].header.iana_id == 12345);
    fixture.device->ReleaseReading(reading);
}

TEST_CASE("Core aggregate - UUID changes honor dispatch failure policies", "[nst][aggregate][failure-policy]")
{
    for(const auto policy : { DispatchFailurePolicy::DISCARD_BUFFERED, DispatchFailurePolicy::RETAIN_BUFFERED })
    {
        NstTestFixture fixture(use_fake_transport);
        fixture.nst->SetConfig(ConfigKey::ENDPOINT_URL, std::string("fake://uuid-overflow"));
        fixture.nst->SetConfig(ConfigKey::ACTIVE, true);
        fixture.nst->SetConfig(ConfigKey::DISPATCH_FAILURE_POLICY, policy);
        auto *reading = fixture.device->AcquireReading(-1, Nst::Precision::INT32);
        reading->AddValue(int32_t{ 1 });
        const auto old_size = NstUnitTest::CallBuildPacket(fixture.nst).size();
        fixture.nst->SetConfig(ConfigKey::TRANSPORT_PACKET_SIZE, uint64_t{ old_size });
        fixture.nst->SetConfig(ConfigKey::SYSTEM_UUID, std::optional<SystemUUID>{ SystemUUID{} });
        CHECK(fixture.fake_transport->packets.empty());
        REQUIRE_THROWS_AS(fixture.nst->Dispatch(), std::runtime_error);
        CHECK(fixture.fake_transport->packets.empty());
        fixture.nst->SetConfig(ConfigKey::TRANSPORT_PACKET_SIZE, uint64_t{ 4096 });
        CHECK(fixture.nst->Dispatch() == (policy == DispatchFailurePolicy::RETAIN_BUFFERED));
        reading->AddValue(int32_t{ 2 });
        fixture.fake_transport->send_exception = std::make_exception_ptr(std::runtime_error("send failed"));
        CHECK_FALSE(fixture.nst->Dispatch());
        fixture.fake_transport->send_exception = nullptr;
        CHECK(fixture.nst->Dispatch() == (policy == DispatchFailurePolicy::RETAIN_BUFFERED));
        reading->AddValue(int32_t{ 3 });
        REQUIRE(fixture.nst->Dispatch());
        AggregateView view(fixture.fake_transport->packets.back());
        fixture.device->ReleaseReading(reading);
    }
}

TEST_CASE("Core aggregate - payload length limit flushes before truncation", "[nst][aggregate][boundary][slow]")
{
    NstTestFixture fixture(use_fake_transport, 1024 * 1024);
    fixture.nst->SetConfig(ConfigKey::ENDPOINT_URL, std::string("fake://aggregate-boundary"));
    fixture.nst->SetConfig(ConfigKey::ACTIVE, true);
    fixture.nst->SetConfig(ConfigKey::SYSTEM_UUID, std::optional<SystemUUID>{ SystemUUID{} });
    auto *snapshot = fixture.device->AcquireSnapshot();
    for(int32_t id = 0; id < 5000; ++id)
        snapshot->AddValue(id, id);
    REQUIRE(fixture.nst->Dispatch());
    REQUIRE(fixture.fake_transport->packets.size() >= 2);
    size_t values = 0;
    for(const auto &packet : fixture.fake_transport->packets)
    {
        AggregateView view(packet);
        values += view.root->aggregate_readings()->Get(0)->value_as_Timeseries()->snapshots()->Get(0)->readings()->size();
    }
    CHECK(values == 5000);
    fixture.device->ReleaseSnapshot(snapshot);
}

TEST_CASE("Core aggregate - worker uses current UUID with concurrent producers", "[nst][aggregate][worker][concurrency]")
{
    NstTestFixture fixture(use_fake_transport, 65535);
    fixture.nst->SetConfig(ConfigKey::ENDPOINT_URL, std::string("fake://aggregate-worker"));
    fixture.nst->SetConfig(ConfigKey::ACTIVE, true);
    fixture.nst->SetConfig(ConfigKey::SYSTEM_UUID, std::optional<SystemUUID>{ SystemUUID{} });
    fixture.nst->SetConfig(ConfigKey::TELEMETRY_INTERVAL_MS, uint64_t{ 10000 });
    fixture.nst->SetConfig(ConfigKey::TELEMETRY_AUTO_SEND, true);
    auto *reading = fixture.device->AcquireReading(0, Nst::Precision::INT32);
    std::thread producer(
        [reading]
        {
            for(int32_t i = 0; i < 100; ++i)
                reading->AddValue(i);
        });
    SystemUUID uuid;
    for(uint8_t i = 0; i < 100; ++i)
    {
        uuid.fill(i);
        fixture.nst->SetConfig(ConfigKey::SYSTEM_UUID, std::optional<SystemUUID>{ uuid });
    }
    producer.join();
    fixture.nst->SetConfig(ConfigKey::TELEMETRY_INTERVAL_MS, uint64_t{ 1 });
    REQUIRE(WaitUntil([&fixture] { return fixture.fake_transport->successful_sends.load() == 1; }));
    fixture.nst->SetConfig(ConfigKey::TELEMETRY_AUTO_SEND, false);
    AggregateView view(fixture.fake_transport->packets.back());
    CHECK(std::equal(uuid.begin(), uuid.end(), view.root->system_id()->begin()));
    const auto *values = view.root->aggregate_readings()->Get(0)->value_as_Timeseries()->readings()->Get(0)->instances_as_InstanceReadingsArrayInt32()->items()->Get(0)->values();
    REQUIRE(values->size() == 100);
    for(int32_t i = 0; i < 100; ++i)
        CHECK(values->Get(i) == i);
    fixture.device->ReleaseReading(reading);
}

TEST_CASE("Demo UUID parser - canonical bytes mixed case and malformed text", "[nst][aggregate][cli]")
{
    SystemUUID uuid{};
    REQUIRE(parse_system_uuid("00112233-4455-6677-8899-aAbBcCdDeEfF", uuid.data()));
    CHECK(uuid == SystemUUID{ 0, 0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77, 0x88, 0x99, 0xaa, 0xbb, 0xcc, 0xdd, 0xee, 0xff });
    const std::string canonical = "00112233-4455-6677-8899-aabbccddeeff";
    for(size_t length = 0; length < canonical.size(); ++length)
    {
        const auto truncated = canonical.substr(0, length);
        CHECK_FALSE(parse_system_uuid(truncated.c_str(), uuid.data()));
    }
    REQUIRE(parse_system_uuid("00000000-0000-0000-0000-000000000000", uuid.data()));
    CHECK(uuid == SystemUUID{});
    for(const auto *invalid : { "", "00112233445566778899aabbccddeeff", "00112233_4455-6677-8899-aabbccddeeff", "00112233-4455-6677-8899-aabbccddeefg", "00112233-4455-6677-8899-aabbccddeeff0",
            " 0112233-4455-6677-8899-aabbccddeeff" })
        CHECK_FALSE(parse_system_uuid(invalid, uuid.data()));
}


TEST_CASE("Core aggregate - combined devices cannot overflow the payload header", "[nst][aggregate][boundary][failure-policy][slow]")
{
    NstTestFixture fixture(use_fake_transport, 1024 * 1024);
    fixture.nst->SetConfig(ConfigKey::ENDPOINT_URL, std::string("fake://aggregate-combined"));
    fixture.nst->SetConfig(ConfigKey::ACTIVE, true);
    fixture.nst->SetConfig(ConfigKey::DISPATCH_FAILURE_POLICY, DispatchFailurePolicy::RETAIN_BUFFERED);
    auto *second = fixture.nst->AddDevice(5703, 1, 2);
    auto *first_snapshot = fixture.device->AcquireSnapshot();
    auto *second_snapshot = second->AcquireSnapshot();
    for(int32_t id = 0; id < 2000; ++id)
    {
        first_snapshot->AddValue(id, id);
        second_snapshot->AddValue(id, -id);
    }
    REQUIRE(fixture.fake_transport->packets.empty());
    const auto type1 = NstUnitTest::CallBuildPacket(fixture.nst);
    REQUIRE(type1.size() > 65535);
    REQUIRE(parse_payloads(type1).size() == 2);
    fixture.nst->SetConfig(ConfigKey::SYSTEM_UUID, std::optional<SystemUUID>{ SystemUUID{} });
    REQUIRE_THROWS_WITH(fixture.nst->Dispatch(), Catch::Matchers::ContainsSubstring("aggregate payload exceeds"));
    CHECK(fixture.fake_transport->packets.empty());
    fixture.nst->SetConfig(ConfigKey::SYSTEM_UUID, std::optional<SystemUUID>{});
    REQUIRE(fixture.nst->Dispatch());
    CHECK(fixture.fake_transport->packets.back() == type1);
    fixture.device->ReleaseSnapshot(first_snapshot);
    second->ReleaseSnapshot(second_snapshot);
}

TEST_CASE("Core aggregate - window and snapshot additions flush and roll back", "[nst][aggregate][overflow]")
{
    NstTestFixture fixture(use_fake_transport);
    fixture.nst->SetConfig(ConfigKey::ENDPOINT_URL, std::string("fake://aggregate-window-snapshot"));
    fixture.nst->SetConfig(ConfigKey::ACTIVE, true);
    fixture.nst->SetConfig(ConfigKey::SYSTEM_UUID, std::optional<SystemUUID>{ SystemUUID{} });
    auto *reading = fixture.device->AcquireReading(-1, Nst::Precision::INT32);
    auto *snapshot = fixture.device->AcquireSnapshot();
    const WindowReading window{ 1000, 2000, 4, 1.0, 9.0, 5.0 };
    size_t limit = 0;
    SECTION("windows")
    {
        reading->AddWindowReading(window);
        limit = NstUnitTest::CallBuildPacket(fixture.nst).size();
        fixture.nst->SetConfig(ConfigKey::TRANSPORT_PACKET_SIZE, uint64_t{ limit });
        for(unsigned i = 0; i < 10; ++i)
            reading->AddWindowReading(window);
    }
    SECTION("snapshots")
    {
        snapshot->AddValue(0, int32_t{ 1 });
        limit = NstUnitTest::CallBuildPacket(fixture.nst).size();
        fixture.nst->SetConfig(ConfigKey::TRANSPORT_PACKET_SIZE, uint64_t{ limit });
        for(int32_t i = 1; i <= 10; ++i)
            snapshot->AddValue(i, i);
    }
    REQUIRE(fixture.nst->Dispatch());
    REQUIRE(fixture.fake_transport->packets.size() > 1);
    size_t entries = 0;
    for(const auto &packet : fixture.fake_transport->packets)
    {
        CHECK(packet.size() <= limit);
        AggregateView view(packet);
        const auto *timeseries = view.root->aggregate_readings()->Get(0)->value_as_Timeseries();
        if(timeseries->readings()->size())
            entries += timeseries->readings()->Get(0)->windows_as_WindowReadingsArrayInt32()->items()->size();
        if(timeseries->snapshots())
            entries += timeseries->snapshots()->Get(0)->readings()->size();
    }
    CHECK(entries == 11);
    fixture.nst->SetConfig(ConfigKey::TRANSPORT_PACKET_SIZE, uint64_t{ 14 });
    REQUIRE_THROWS_AS(reading->AddWindowReading(window), std::runtime_error);
    REQUIRE_THROWS_AS(snapshot->AddValue(-1, int32_t{ 1 }), std::runtime_error);
    CHECK_FALSE(fixture.nst->Dispatch());
    fixture.device->ReleaseReading(reading);
    fixture.device->ReleaseSnapshot(snapshot);
}

#ifdef NST_ENABLE_STATISTICS
TEST_CASE("Statistics - libnst counts telemetry, manifest batches and rejected sends", "[statistics][nst]")
{
    NstTestFixture fixture(use_fake_transport, 400);
    auto *client = fixture.nst;
    client->SetConfig(ConfigKey::ENDPOINT_URL, std::string("udp://test:9091"));
    client->SetConfig(ConfigKey::ACTIVE, true);
    const uint8_t payload[] = { 1, 2, 3 };
    CHECK_FALSE(client->Dispatch());
    CHECK(client->GetStatisticsCounter(NST_STATISTICS_PACKETS_SENT) == 0);
    client->AddRawPayload(5703, 123, payload, sizeof(payload));
    REQUIRE(client->Dispatch());
    CHECK(client->GetStatisticsCounter(NST_STATISTICS_PACKETS_SENT) == 1);
    CHECK(client->GetStatisticsCounter(NST_STATISTICS_BYTES_SENT) == fixture.fake_transport->packets.back().size());

    for(int32_t id = 0; id < 20; ++id)
    {
        SensorInfo sensor;
        sensor.sensor_id = id;
        fixture.device->AddSensor(std::move(sensor));
    }
    client->DispatchManifest();
    REQUIRE(fixture.fake_transport->packets.size() > 2);
    uint64_t bytes = 0;
    for(const auto &packet : fixture.fake_transport->packets)
        bytes += packet.size();
    CHECK(client->GetStatisticsCounter(NST_STATISTICS_PACKETS_SENT) == fixture.fake_transport->packets.size());
    CHECK(client->GetStatisticsCounter(NST_STATISTICS_BYTES_SENT) == bytes);
    client->SetConfig(ConfigKey::ENDPOINT_URL, std::string("udp://replacement:9092"));
    CHECK(client->GetStatisticsCounter(NST_STATISTICS_BYTES_SENT) == bytes);

    client->ResetStatistics();
    fixture.fake_transport->send_exception = std::make_exception_ptr(std::runtime_error("send failed"));
    client->AddRawPayload(5703, 123, payload, sizeof(payload));
    CHECK_FALSE(client->Dispatch());
    CHECK_THROWS_AS(client->DispatchManifest(), std::runtime_error);
    CHECK(client->GetStatisticsCounter(NST_STATISTICS_SEND_FAILURES) == 2);
    CHECK(client->GetStatisticsCounter(NST_STATISTICS_PACKETS_SENT) == 0);
    CHECK(client->GetStatisticsCounter(NST_STATISTICS_BYTES_SENT) == 0);
    client->ResetStatisticsCounter(NST_STATISTICS_SEND_FAILURES);
    CHECK(client->GetStatisticsCounter(NST_STATISTICS_SEND_FAILURES) == 0);

    fixture.fake_transport->send_exception = std::make_exception_ptr(NonStdSendFailure{});
    client->AddRawPayload(5703, 123, payload, sizeof(payload));
    CHECK_THROWS_AS(client->Dispatch(), NonStdSendFailure);
    CHECK_THROWS_AS(client->DispatchManifest(), NonStdSendFailure);
    CHECK(client->GetStatisticsCounter(NST_STATISTICS_SEND_FAILURES) == 2);
    CHECK(client->GetStatisticsCounter(NST_STATISTICS_PACKETS_SENT) == 0);
    CHECK(client->GetStatisticsCounter(NST_STATISTICS_BYTES_SENT) == 0);
}

TEST_CASE("Statistics - transports bind to their owning Nst instance", "[statistics][nst]")
{
    NstTestFixture first(use_fake_transport);
    NstTestFixture second(use_fake_transport);
    for(auto *client : { first.nst, second.nst })
    {
        client->SetConfig(ConfigKey::ENDPOINT_URL, std::string("fake://statistics-owner"));
        client->SetConfig(ConfigKey::ACTIVE, true);
    }
    const uint8_t payload[] = { 1, 2, 3 };
    first.nst->AddRawPayload(5703, 123, payload, sizeof(payload));
    REQUIRE(first.nst->Dispatch());
    CHECK(first.nst->GetStatisticsCounter(NST_STATISTICS_PACKETS_SENT) == 1);
    CHECK(second.nst->GetStatisticsCounter(NST_STATISTICS_PACKETS_SENT) == 0);
    second.nst->AddRawPayload(5703, 123, payload, sizeof(payload));
    REQUIRE(second.nst->Dispatch());
    first.nst->ResetStatistics();
    CHECK(first.nst->GetStatisticsCounter(NST_STATISTICS_PACKETS_SENT) == 0);
    CHECK(second.nst->GetStatisticsCounter(NST_STATISTICS_PACKETS_SENT) == 1);
    first.nst->SetConfig(ConfigKey::ENDPOINT_URL, std::string("fake://replacement-owner"));
    first.nst->AddRawPayload(5703, 123, payload, sizeof(payload));
    REQUIRE(first.nst->Dispatch());
    CHECK(first.nst->GetStatisticsCounter(NST_STATISTICS_PACKETS_SENT) == 1);
    CHECK(second.nst->GetStatisticsCounter(NST_STATISTICS_PACKETS_SENT) == 1);
}

TEST_CASE("Statistics - standalone transports work before binding a store", "[statistics][nst]")
{
    Statistics statistics;
    auto state = std::make_shared<FakeTransportState>();
    FakeTransport transport(state);
    const uint8_t payload[] = { 1, 2, 3 };
    const auto dispatch = [&transport, &payload]
    {
        REQUIRE(transport.AddPayload(5703, 123, payload, sizeof(payload)));
        return transport.DispatchPayloads();
    };
    REQUIRE(dispatch());
    REQUIRE(state->packets.size() == 1);
    transport.SetStatistics(statistics);
    REQUIRE(dispatch());
    CHECK(statistics.Get(NST_STATISTICS_PACKETS_SENT) == 1);
    // A dispatch counts as one container: its header, the payload header, and the payload.
    CHECK(statistics.Get(NST_STATISTICS_BYTES_SENT) == sizeof(ContainerHeader) + sizeof(PayloadHeader) + sizeof(payload));
    state->send_exception = std::make_exception_ptr(std::runtime_error("send failed"));
    CHECK_THROWS_AS(dispatch(), std::runtime_error);
    CHECK(statistics.Get(NST_STATISTICS_SEND_FAILURES) == 1);
    CHECK(statistics.Get(NST_STATISTICS_PACKETS_SENT) == 1);
}
#endif


constexpr auto TCP_EVENT_TIMEOUT = std::chrono::seconds(5);

namespace nst::test
{

// Collects payloads received by a test-side TCP peer.
struct TcpPayloadSink
{
    NetworkHandlers Handlers()
    {
        NetworkHandlers handlers;
        handlers.receive = [this](const NetworkPeer &, uint32_t, uint32_t, const uint8_t *data, uint16_t size)
        {
            std::scoped_lock lock(mutex);
            payloads.emplace_back(data, data + size);
            condition.notify_all();
        };
        handlers.connection = [this](const NetworkPeer &, bool is_connected)
        {
            std::scoped_lock lock(mutex);
            connected = is_connected;
            condition.notify_all();
        };
        return handlers;
    }

    bool WaitConnected()
    {
        std::unique_lock lock(mutex);
        return condition.wait_for(lock, TCP_EVENT_TIMEOUT, [this] { return connected; });
    }

    std::vector<uint8_t> WaitPayload()
    {
        std::unique_lock lock(mutex);
        REQUIRE(condition.wait_for(lock, TCP_EVENT_TIMEOUT, [this] { return !payloads.empty(); }));
        return payloads.front();
    }

    std::mutex mutex;
    std::condition_variable condition;
    std::vector<std::vector<uint8_t>> payloads;
    bool connected = false;
};

}


// Both peers report a connection independently, so allow the local side to catch up.
static bool DispatchWithin(Nst &nst)
{
    const auto deadline = std::chrono::steady_clock::now() + TCP_EVENT_TIMEOUT;
    while(!nst.Dispatch())
    {
        if(std::chrono::steady_clock::now() >= deadline)
            return false;
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    return true;
}


TEST_CASE("Nst - TCP endpoint retains data until a late listener appears", "[nst][transport][tcp]")
{
    const auto reservation = test::ReserveLoopbackPort();
    const uint16_t tcp_port = reservation.port;
    NstTestFixture fixture;
    fixture.nst->SetConfig(ConfigKey::ACTIVE, true);
    fixture.nst->SetConfig(ConfigKey::DISPATCH_FAILURE_POLICY, DispatchFailurePolicy::RETAIN_BUFFERED);
    fixture.nst->SetConfig(ConfigKey::ENDPOINT_URL, "tcp://127.0.0.1:" + std::to_string(tcp_port) + "?reconnect_min_ms=10&reconnect_max_ms=20");
    REQUIRE(std::get<uint64_t>(fixture.nst->GetConfig(ConfigKey::TRANSPORT_PACKET_SIZE)) == 1472);

    const std::vector<uint8_t> payload{ 0x01, 0x02, 0x03 };
    fixture.nst->AddRawPayload(1, 1, payload.data(), payload.size());
    REQUIRE_FALSE(fixture.nst->Dispatch());

    test::TcpPayloadSink sink;
    NetworkTransportTCP listener(
        TcpEndpoint{
            network::Role::LISTEN, network::Endpoint{ "127.0.0.1", tcp_port },
             TcpOptions()
    },
        sink.Handlers());
    listener.Start();
    REQUIRE(sink.WaitConnected());
    REQUIRE(DispatchWithin(*fixture.nst));
    CHECK(sink.WaitPayload() == payload);
}


TEST_CASE("Nst - TCP listen endpoint sends to a connecting peer", "[nst][transport][tcp]")
{
    const auto reservation = test::ReserveLoopbackPort();
    const uint16_t tcp_port = reservation.port;
    NstTestFixture fixture;
    fixture.nst->SetConfig(ConfigKey::ACTIVE, true);
    // The peer can observe its connect before libnst accepts it; keep data across early failures.
    fixture.nst->SetConfig(ConfigKey::DISPATCH_FAILURE_POLICY, DispatchFailurePolicy::RETAIN_BUFFERED);
    fixture.nst->SetConfig(ConfigKey::ENDPOINT_URL, "tcp://127.0.0.1:" + std::to_string(tcp_port) + "?listen");

    test::TcpPayloadSink sink;
    NetworkTransportTCP collector(
        TcpEndpoint{
            network::Role::CONNECT, network::Endpoint{ "127.0.0.1", tcp_port },
             TcpOptions()
    },
        sink.Handlers());
    collector.Start();
    REQUIRE(sink.WaitConnected());

    const std::vector<uint8_t> payload{ 0x0a, 0x0b };
    fixture.nst->AddRawPayload(1, 1, payload.data(), payload.size());
    REQUIRE(DispatchWithin(*fixture.nst));
    CHECK(sink.WaitPayload() == payload);
}


TEST_CASE("NetworkTransport validates TCP and UDP endpoint URIs", "[nst][transport][tcp]")
{
    REQUIRE_THROWS_WITH(NetworkTransport::Create("udp://127.0.0.1:1?x=1"), Catch::Matchers::ContainsSubstring("invalid UDP URI option"));
    REQUIRE_THROWS_WITH(NetworkTransport::Create("udp://:1"), Catch::Matchers::ContainsSubstring("requires a host"));
    REQUIRE_THROWS_WITH(NetworkTransport::Create("tcp://127.0.0.1:1?bogus=1"), Catch::Matchers::ContainsSubstring("unknown TCP URI option"));
    REQUIRE_THROWS_WITH(NetworkTransport::Create("tcp://127.0.0.1:1?max_clients=2"), Catch::Matchers::ContainsSubstring("listen role"));
    REQUIRE_THROWS_WITH(NetworkTransport::Create("tcp://:1"), Catch::Matchers::ContainsSubstring("requires a host"));

    const auto reservation = test::ReserveLoopbackPort();
    REQUIRE_THROWS_WITH(NetworkTransport::Create("tcp://127.0.0.1:1?max_frame_size=100"), Catch::Matchers::ContainsSubstring("unknown TCP URI option"));
    auto transport = NetworkTransport::Create("TCP://127.0.0.1:" + std::to_string(reservation.port) + "?handshake_timeout_ms=100");
    CHECK(transport->GetPacketSize() == 1472);
    transport->SetPacketSize(100000);
    CHECK(transport->GetPacketSize() == 100000);
    const uint8_t byte = 0x42;
    REQUIRE(transport->AddPayload(1, 1, &byte, sizeof(byte)));
    REQUIRE_THROWS_WITH(transport->DispatchPayloads(), Catch::Matchers::ContainsSubstring("no connected peer"));
}
