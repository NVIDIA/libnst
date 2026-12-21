// SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

// Producer path benchmark: one process that registers many devices and sensors, adds values from one
// thread and dispatches in small batches, with the manifest sent by the library on a timer. The
// transport discards every container, so the figures are the cost of libnst alone.

#include <algorithm>
#include <array>
#include <atomic>
#include <charconv>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <iterator>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string>
#include <string_view>
#include <sys/resource.h>
#include <thread>
#include <vector>
#include "network_transport.h"
#include "nst_api.h"
#include "nst_defs.h"
#include "private/nst.h"

namespace
{
using namespace nst;
using SteadyClock = std::chrono::steady_clock;

struct SinkCounters
{
    uint64_t telemetry_packets = 0;
    uint64_t telemetry_bytes = 0;
    uint64_t manifest_packets = 0;
    uint64_t manifest_bytes = 0;
    uint64_t manifest_hash = 0xcbf29ce484222325ULL; ///< FNV-1a over every manifest container, in send order
};

// What the sink transport saw. The library's worker may send a manifest while run() resets or reads
// the counters, so they are kept under a lock of their own; the packet size is read on every added
// value and stays lock free.
class SinkState
{
public:
    explicit SinkState(uint64_t packet_size)
        : _packet_size(packet_size)
    {
    }

    uint64_t PacketSize() const
    {
        return _packet_size.load();
    }

    void SetPacketSize(uint64_t packet_size)
    {
        _packet_size.store(packet_size);
    }

    void Reset()
    {
        const std::scoped_lock lock(_mutex);
        _counters = SinkCounters{};
    }

    SinkCounters Snapshot() const
    {
        const std::scoped_lock lock(_mutex);
        return _counters;
    }

    void Record(const uint8_t *data, uint64_t size)
    {
        PayloadHeader header{};
        if(size >= sizeof(ContainerHeader) + sizeof(header))
            std::memcpy(&header, data + sizeof(ContainerHeader), sizeof(header));
        const std::scoped_lock lock(_mutex);
        if(header.payload_type_id == PAYLOAD_TYPE_SENSOR_MANIFEST_V1)
        {
            ++_counters.manifest_packets;
            _counters.manifest_bytes += size;
            uint64_t hash = _counters.manifest_hash;
            const auto mix = [&hash](const uint8_t *bytes, size_t count)
            {
                for(size_t i = 0; i < count; ++i)
                    hash = (hash ^ bytes[i]) * 0x100000001b3ULL;
            };
            mix(reinterpret_cast<const uint8_t *>(&size), sizeof(size));
            mix(data, size);
            _counters.manifest_hash = hash;
        }
        else
        {
            ++_counters.telemetry_packets;
            _counters.telemetry_bytes += size;
        }
    }

private:
    std::atomic<uint64_t> _packet_size;
    mutable std::mutex _mutex;
    SinkCounters _counters;
};

// Accepts and discards every container, counting it in the shared SinkState
class SinkTransport final : public NetworkTransport
{
public:
    explicit SinkTransport(std::shared_ptr<SinkState> state)
        : _state(std::move(state))
    {
    }

    uint64_t GetPacketSize() const override
    {
        return _state->PacketSize();
    }

    void SetPacketSize(uint64_t packet_size) override
    {
        _state->SetPacketSize(packet_size);
    }

protected:
    bool SendContainer(const NetworkPeer *, const uint8_t *data, uint64_t size) override
    {
        _state->Record(data, size);
        return true;
    }

private:
    std::shared_ptr<SinkState> _state;
};

struct Options
{
    uint64_t devices = 160;
    uint64_t sensors = 3000;
    uint64_t batch = 8;       ///< values added between two Dispatch() calls
    uint64_t values = 300000; ///< values of the unpaced add phase
    uint64_t rate = 460;      ///< values per second of the paced phase
    uint64_t paced_seconds = 10;
    uint64_t manifest_repeat = 5;
    uint64_t stall_ms = 1500; ///< length of the stall phase
    uint64_t stall_interval_ms = 250;
    uint64_t packet_size = 1180;
};

uint64_t number(std::string_view text)
{
    uint64_t value = 0;
    if(const auto result = std::from_chars(text.data(), text.data() + text.size(), value); result.ec != std::errc() || result.ptr != text.data() + text.size())
        throw std::invalid_argument("invalid unsigned integer: " + std::string(text));
    return value;
}

Options parse(int argc, char **argv)
{
    Options options;
    for(int i = 1; i + 1 < argc; i += 2)
    {
        const std::string_view key = argv[i];
        const uint64_t value = number(argv[i + 1]);
        if(key == "--devices")
            options.devices = value;
        else if(key == "--sensors")
            options.sensors = value;
        else if(key == "--batch")
            options.batch = value;
        else if(key == "--values")
            options.values = value;
        else if(key == "--rate")
            options.rate = value;
        else if(key == "--paced-seconds")
            options.paced_seconds = value;
        else if(key == "--manifest-repeat")
            options.manifest_repeat = value;
        else if(key == "--stall-ms")
            options.stall_ms = value;
        else if(key == "--stall-interval-ms")
            options.stall_interval_ms = value;
        else if(key == "--packet-size")
            options.packet_size = value;
        else
            throw std::invalid_argument("unknown option: " + std::string(key));
    }
    if(argc % 2 == 0)
        throw std::invalid_argument("every option takes one value");
    if(options.devices == 0 || options.sensors < options.devices || options.batch == 0 || options.rate == 0)
        throw std::invalid_argument("need devices >= 1, sensors >= devices, batch >= 1, rate >= 1");
    if(options.stall_ms != 0 && options.stall_interval_ms == 0)
        throw std::invalid_argument("need stall-interval-ms >= 1 unless stall-ms is 0");
    return options;
}

uint64_t process_cpu_ns()
{
    timespec ts{};
    clock_gettime(CLOCK_PROCESS_CPUTIME_ID, &ts);
    return static_cast<uint64_t>(ts.tv_sec) * 1000000000ULL + static_cast<uint64_t>(ts.tv_nsec);
}

// CPU time of the calling thread alone: the thread that adds the values
uint64_t thread_cpu_ns()
{
    timespec ts{};
    clock_gettime(CLOCK_THREAD_CPUTIME_ID, &ts);
    return static_cast<uint64_t>(ts.tv_sec) * 1000000000ULL + static_cast<uint64_t>(ts.tv_nsec);
}

uint64_t context_switches()
{
    rusage usage{};
    getrusage(RUSAGE_SELF, &usage);
    return static_cast<uint64_t>(usage.ru_nvcsw) + static_cast<uint64_t>(usage.ru_nivcsw);
}

uint64_t elapsed_ns(SteadyClock::time_point from)
{
    return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(SteadyClock::now() - from).count());
}

struct Sensor
{
    Reading *reading = nullptr;
    Nst::Precision precision = Nst::Precision::FLOAT32;
};

// A mix of precisions over the sensors: every 7th FLOAT64, of the others every 4th UINT32, the rest FLOAT32
Nst::Precision sensor_precision(uint64_t s)
{
    if(s % 7 == 6)
        return Nst::Precision::FLOAT64;
    if(s % 4 == 3)
        return Nst::Precision::UINT32;
    return Nst::Precision::FLOAT32;
}

Reading::Precision value_for(Nst::Precision precision, uint64_t n)
{
    switch(precision)
    {
    case Nst::Precision::UINT32:
        return static_cast<uint32_t>(n);
    case Nst::Precision::FLOAT64:
        return static_cast<double>(n) * 0.5;
    default:
        return static_cast<float>(n) * 0.25F;
    }
}

// When the first added values are due, at batch values per pause_ns, counted from the start
uint64_t due_ns(uint64_t added, uint64_t batch, uint64_t pause_ns)
{
    return pause_ns * (added / batch) + pause_ns * (added % batch) / batch;
}

// Adds count values round-robin over the sensors and dispatches every batch values.
// pause_ns > 0 paces the values at batch per pause_ns: after each dispatch, a final partial batch
// included, it sleeps until the time its values are due counted from the start of the call, so the
// time spent adding counts towards the interval. Returns the longest single AddValue call.
uint64_t add_values(Nst &nst, const std::vector<Sensor> &sensors, uint64_t count, uint64_t batch, uint64_t pause_ns, size_t &cursor, bool time_each)
{
    const auto paced_start = SteadyClock::now();
    const auto pace = [&](uint64_t added)
    {
        if(pause_ns == 0)
            return;
        std::this_thread::sleep_until(paced_start + std::chrono::nanoseconds(due_ns(added, batch, pause_ns)));
    };

    uint64_t longest = 0;
    uint64_t in_batch = 0;
    for(uint64_t n = 0; n < count; ++n)
    {
        const Sensor &sensor = sensors[cursor];
        cursor = cursor + 1 == sensors.size() ? 0 : cursor + 1;
        if(time_each)
        {
            const auto start = SteadyClock::now();
            sensor.reading->AddValue(value_for(sensor.precision, n));
            longest = std::max(longest, elapsed_ns(start));
        }
        else
            sensor.reading->AddValue(value_for(sensor.precision, n));
        if(++in_batch == batch)
        {
            nst.Dispatch();
            in_batch = 0;
            pace(n + 1);
        }
    }
    nst.Dispatch();
    if(in_batch != 0)
        pace(count);
    return longest;
}

// One day: no phase before the stall phase runs that long
constexpr uint64_t IDLE_MANIFEST_INTERVAL_MS = 24ULL * 60 * 60 * 1000;

int run(const Options &options)
{
    auto sink = std::make_shared<SinkState>(options.packet_size);
    auto owned = NstPtr(std::make_unique<NstP>([sink](const std::string &) { return std::make_unique<SinkTransport>(sink); }).release(), [](Nst *nst) noexcept { std::unique_ptr<Nst> destroy(nst); });
    Nst &nst = *owned;

    // The configuration a producer applies: fixed packet size, manifest on a timer, telemetry on demand
    nst.SetConfig(ConfigKey::ENDPOINT_URL, std::string("udp://127.0.0.1:9"));
    nst.SetConfig(ConfigKey::TRANSPORT_PACKET_SIZE, options.packet_size);
    nst.SetConfig(ConfigKey::MANIFEST_AUTO_SEND, true);
    // The timer stays armed, as in a producer, but far beyond the length of a run, so that until the
    // stall phase shortens the interval no manifest send falls into a measured phase
    nst.SetConfig(ConfigKey::MANIFEST_INTERVAL_MS, IDLE_MANIFEST_INTERVAL_MS);
    nst.SetConfig(ConfigKey::TELEMETRY_AUTO_SEND, false);

    static constexpr std::array UNITS{ PLDMSensorUnits::DegreesC, PLDMSensorUnits::Watts, PLDMSensorUnits::Volts, PLDMSensorUnits::Amps, PLDMSensorUnits::RPM, PLDMSensorUnits::Joules };
    std::vector<Sensor> sensors;
    sensors.reserve(options.sensors);
    const auto registration_start = SteadyClock::now();
    for(uint64_t d = 0; d < options.devices; ++d)
    {
        Device *device = nst.AddDevice(IANA_NVIDIA_ID, 0x10 + static_cast<uint32_t>(d % 4), 0x1000 + d);
        DeviceDetail detail;
        detail.type = d % 4 == 0 ? "GPU" : "Node";
        detail.id = "Device_" + std::to_string(d);
        detail.manufacturer = "NVIDIA";
        detail.model_name = "Compute Tray Model " + std::to_string(d % 4);
        detail.model_version = "A0" + std::to_string(d % 3);
        detail.hw_revision = "B" + std::to_string(d % 5);
        const uint64_t first = options.sensors * d / options.devices;
        const uint64_t last = options.sensors * (d + 1) / options.devices;
        for(uint64_t s = first; s < last; ++s)
        {
            Sensor sensor;
            sensor.precision = sensor_precision(s);
            SensorInfo info;
            info.sensor_id = static_cast<int32_t>(s - first + 1);
            info.unit = UNITS[s % std::size(UNITS)];
            info.device_detail = detail;
            device->AddSensor(std::move(info));
            sensor.reading = device->AcquireReading(static_cast<int32_t>(s - first + 1), sensor.precision, 0);
            sensors.push_back(sensor);
        }
    }
    const uint64_t registration_ns = elapsed_ns(registration_start);
    nst.SetConfig(ConfigKey::ACTIVE, true);

    std::printf("config devices=%llu sensors=%llu batch=%llu packet_size=%llu\n", static_cast<unsigned long long>(options.devices), static_cast<unsigned long long>(options.sensors),
        static_cast<unsigned long long>(options.batch), static_cast<unsigned long long>(options.packet_size));
    std::printf("registration_ms %.3f\n", static_cast<double>(registration_ns) / 1e6);

    // Phase 1: one full manifest send, the call the library's timer makes with its state lock held
    std::vector<uint64_t> manifest_ns;
    uint64_t manifest_packets = 0;
    uint64_t manifest_bytes = 0;
    uint64_t manifest_hash = 0;
    for(uint64_t i = 0; i < options.manifest_repeat; ++i)
    {
        sink->Reset();
        const auto start = SteadyClock::now();
        nst.DispatchManifest();
        manifest_ns.push_back(elapsed_ns(start));
        const SinkCounters sent = sink->Snapshot();
        manifest_packets = sent.manifest_packets;
        manifest_bytes = sent.manifest_bytes;
        manifest_hash = sent.manifest_hash;
    }
    if(!manifest_ns.empty())
    {
        std::sort(manifest_ns.begin(), manifest_ns.end());
        std::printf("manifest_ms min=%.3f median=%.3f max=%.3f packets=%llu bytes=%llu fnv1a=%016llx\n", static_cast<double>(manifest_ns.front()) / 1e6,
            static_cast<double>(manifest_ns[manifest_ns.size() / 2]) / 1e6, static_cast<double>(manifest_ns.back()) / 1e6, static_cast<unsigned long long>(manifest_packets),
            static_cast<unsigned long long>(manifest_bytes), static_cast<unsigned long long>(manifest_hash));
    }

    // Phase 2: values added as fast as one thread can
    size_t cursor = 0;
    if(options.values != 0)
    {
        add_values(nst, sensors, std::min<uint64_t>(options.values, 20000), options.batch, 0, cursor, false); // warm-up
        sink->Reset();
        const uint64_t cpu_start = process_cpu_ns();
        const uint64_t thread_start = thread_cpu_ns();
        const uint64_t switches_start = context_switches();
        const auto start = SteadyClock::now();
        add_values(nst, sensors, options.values, options.batch, 0, cursor, false);
        const uint64_t wall = elapsed_ns(start);
        const uint64_t cpu = process_cpu_ns() - cpu_start;
        const uint64_t thread_cpu = thread_cpu_ns() - thread_start;
        const uint64_t switches = context_switches() - switches_start;
        const SinkCounters sent = sink->Snapshot();
        const auto count = static_cast<double>(options.values);
        std::printf("add_unpaced values=%llu wall_ns_per_value=%.1f thread_cpu_ns_per_value=%.1f cpu_ns_per_value=%.1f ctx_switches_per_1000=%.1f packets=%llu bytes=%llu\n",
            static_cast<unsigned long long>(options.values), static_cast<double>(wall) / count, static_cast<double>(thread_cpu) / count, static_cast<double>(cpu) / count,
            static_cast<double>(switches) * 1000.0 / count, static_cast<unsigned long long>(sent.telemetry_packets), static_cast<unsigned long long>(sent.telemetry_bytes));
    }

    // Phase 3: the same values at the rate of a real producer; CPU time of the whole process, all threads
    if(options.paced_seconds != 0)
    {
        const uint64_t count = options.rate * options.paced_seconds;
        const uint64_t pause_ns = 1000000000ULL * options.batch / options.rate;
        // What the pauses alone cost: the same sleeps for a fifth of the values, with nothing added
        const uint64_t idle_values = std::max<uint64_t>(count / 5, 1);
        const uint64_t sleep_start = process_cpu_ns();
        const auto idle_start = SteadyClock::now();
        for(uint64_t added = 0; added < idle_values;)
        {
            added = std::min(added + options.batch, idle_values);
            std::this_thread::sleep_until(idle_start + std::chrono::nanoseconds(due_ns(added, options.batch, pause_ns)));
        }
        const double sleep_cpu = static_cast<double>(process_cpu_ns() - sleep_start) / static_cast<double>(idle_values);

        sink->Reset();
        const uint64_t cpu_start = process_cpu_ns();
        const uint64_t thread_start = thread_cpu_ns();
        const uint64_t switches_start = context_switches();
        add_values(nst, sensors, count, options.batch, pause_ns, cursor, false);
        const uint64_t cpu = process_cpu_ns() - cpu_start;
        const uint64_t thread_cpu = thread_cpu_ns() - thread_start;
        const uint64_t switches = context_switches() - switches_start;
        const SinkCounters sent = sink->Snapshot();
        std::printf("add_paced values=%llu rate=%llu thread_cpu_ns_per_value=%.1f cpu_ns_per_value=%.1f sleep_cpu_ns_per_value=%.1f ctx_switches_per_1000=%.1f packets=%llu\n",
            static_cast<unsigned long long>(count), static_cast<unsigned long long>(options.rate), static_cast<double>(thread_cpu) / static_cast<double>(count),
            static_cast<double>(cpu) / static_cast<double>(count), sleep_cpu, static_cast<double>(switches) * 1000.0 / static_cast<double>(count),
            static_cast<unsigned long long>(sent.telemetry_packets));
    }

    // Phase 4: values added while the library's timer sends the manifest; the longest single AddValue
    // call is how long the producer thread waited for the state lock
    if(options.stall_ms != 0)
    {
        sink->Reset();
        nst.SetConfig(ConfigKey::MANIFEST_INTERVAL_MS, options.stall_interval_ms);
        uint64_t longest = 0;
        const auto start = SteadyClock::now();
        while(elapsed_ns(start) < options.stall_ms * 1000000ULL)
            longest = std::max(longest, add_values(nst, sensors, 64, options.batch, 100000, cursor, true));
        // Stop the timer before reading the sink: SetConfig returns once a send in progress has ended
        nst.SetConfig(ConfigKey::MANIFEST_AUTO_SEND, false);
        std::printf("stall longest_add_ms=%.3f manifest_packets=%llu\n", static_cast<double>(longest) / 1e6, static_cast<unsigned long long>(sink->Snapshot().manifest_packets));
    }
    return 0;
}
}

int main(int argc, char **argv)
{
    try
    {
        return run(parse(argc, argv));
    }
    catch(const std::exception &error)
    {
        std::fprintf(stderr, "producer_bench: %s\n", error.what());
        return 1;
    }
}
