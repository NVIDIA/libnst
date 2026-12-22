// SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

// Gateway path benchmark: the gateway of one BMC, fed over loopback UDP with the containers that
// libnst producers build, forwarding to one collector. The gateway runs in this process through its
// C API; the collector is a forked child, so the CPU time of this process, less the sending thread,
// is the cost of the gateway alone.

#include <algorithm>
#include <arpa/inet.h>
#include <array>
#include <atomic>
#include <cerrno>
#include <charconv>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <dirent.h>
#include <exception>
#include <fstream>
#include <initializer_list>
#include <iterator>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <netinet/in.h>
#include <new>
#include <poll.h>
#include <pthread.h>
#include <sched.h>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>
#include <vector>
#include "network_transport.h"
#include "nst_api.h"
#include "nst_defs.h"
#include "nst_gateway.h"
#include "private/nst.h"
#ifndef NST_DISABLE_QUIC
#include "../../tests/support/gateway_network.h"
#include "network_transport_quic.h"
#endif

namespace gateway_path_bench
{
using namespace nst;
using SteadyClock = std::chrono::steady_clock;

// A failure of the benchmark's own setup or run, reported by main
class BenchError : public std::runtime_error
{
public:
    using std::runtime_error::runtime_error;
};

struct Options
{
    std::string output = "udp";   ///< udp, or quic: one QUIC stream with TLS, as the OpenBMC daemon uses
    uint64_t producers = 4;
    uint64_t devices = 160;       ///< over all producers
    uint64_t sensors = 3000;      ///< over all producers
    uint64_t batch = 8;           ///< values a producer adds between two dispatches
    uint64_t spread = 1;          ///< 1: each value of a batch goes to another device; 0: to the next sensor
    uint64_t packet_size = 1180;
    uint64_t value_rate = 460;    ///< values per second of the paced phase, all producers together
    uint64_t paced_seconds = 20;
    uint64_t containers = 200000; ///< containers of the unpaced phase
    uint64_t window = 64;         ///< payloads the sender may be ahead of the collector
    uint64_t idle_seconds = 10;
    uint64_t manifest_rounds = 5;
    uint64_t cached_rounds = 5;
    uint64_t log = 1;        ///< install a log callback, as the daemon always does
    uint64_t cpu_base = 8;   ///< gateway on cpu_base and cpu_base+1, sender +2, collector +3
    uint64_t pin = 1;
    uint64_t burst = 1;      ///< run the burst phase: manifest containers back to back, not waiting for the collector
    uint64_t udp_rcvbuf = 0; ///< receive buffer the gateway asks for on its input, as udp_rcvbuf of the daemon; 0 keeps the system default
};

static uint64_t number(std::string_view text)
{
    uint64_t value = 0;
    if(const auto result = std::from_chars(text.data(), text.data() + text.size(), value); result.ec != std::errc() || result.ptr != text.data() + text.size())
        throw std::invalid_argument("invalid unsigned integer: " + std::string(text));
    return value;
}

static Options parse(int argc, char **argv)
{
    Options options;
    if(argc % 2 == 0)
        throw std::invalid_argument("every option takes one value");
    const std::map<std::string_view, uint64_t *> numeric{
        { "--producers",       &options.producers       },
        { "--devices",         &options.devices         },
        { "--sensors",         &options.sensors         },
        { "--batch",           &options.batch           },
        { "--spread",          &options.spread          },
        { "--packet-size",     &options.packet_size     },
        { "--value-rate",      &options.value_rate      },
        { "--paced-seconds",   &options.paced_seconds   },
        { "--containers",      &options.containers      },
        { "--window",          &options.window          },
        { "--idle-seconds",    &options.idle_seconds    },
        { "--manifest-rounds", &options.manifest_rounds },
        { "--cached-rounds",   &options.cached_rounds   },
        { "--log",             &options.log             },
        { "--cpu-base",        &options.cpu_base        },
        { "--pin",             &options.pin             },
        { "--burst",           &options.burst           },
        { "--udp-rcvbuf",      &options.udp_rcvbuf      },
    };
    for(int i = 1; i + 1 < argc; i += 2)
    {
        const std::string_view key = argv[i];
        if(key == "--output")
            options.output = argv[i + 1];
        else if(const auto found = numeric.find(key); found != numeric.end())
            *found->second = number(argv[i + 1]);
        else
            throw std::invalid_argument("unknown option: " + std::string(key));
    }
#ifndef NST_DISABLE_QUIC
    if(options.output != "udp" && options.output != "quic")
        throw std::invalid_argument("--output is udp or quic");
#else
    if(options.output != "udp")
        throw std::invalid_argument("--output is udp: this build has no QUIC");
#endif
    if(options.udp_rcvbuf > std::numeric_limits<uint32_t>::max())
        throw std::invalid_argument("--udp-rcvbuf is at most 4294967295");
    if(options.producers == 0 || options.devices < options.producers || options.sensors < options.devices || options.batch == 0 || options.value_rate == 0 || options.window == 0)
        throw std::invalid_argument("need producers >= 1, devices >= producers, sensors >= devices, batch >= 1, value-rate >= 1, window >= 1");
    return options;
}

// ---- what both ends agree on ------------------------------------------------------------------

// Order-sensitive hash of the payload records, taken by the sender and by the collector
static uint64_t mix(uint64_t hash, const uint8_t *bytes, size_t count)
{
    size_t i = 0;
    for(; i + sizeof(uint64_t) <= count; i += sizeof(uint64_t))
    {
        uint64_t word = 0;
        std::memcpy(&word, bytes + i, sizeof(word));
        hash = (hash ^ word) * 0x100000001b3ULL;
        hash ^= hash >> 29;
    }
    for(; i < count; ++i)
        hash = (hash ^ bytes[i]) * 0x100000001b3ULL;
    return hash;
}

constexpr uint64_t HASH_SEED = 0xcbf29ce484222325ULL;

static uint64_t mix_record(uint64_t hash, uint32_t iana_id, uint32_t payload_type_id, const uint8_t *data, uint16_t size)
{
    const PayloadHeader header{ iana_id, payload_type_id, size };
    std::array<uint8_t, sizeof(PayloadHeader)> header_bytes{};
    std::memcpy(header_bytes.data(), &header, sizeof(header));
    hash = mix(hash, header_bytes.data(), header_bytes.size());
    return mix(hash, data, size);
}

// Shared with the collector process
struct Shared
{
    std::atomic<uint64_t> payloads = 0;
    std::atomic<uint64_t> bytes = 0; ///< payload records: header and data
    std::atomic<uint64_t> hash = HASH_SEED;
    std::atomic<uint32_t> epoch = 0; ///< the benchmark asks for a reset by raising it
    std::atomic<uint32_t> acknowledged = 0;
    std::atomic<uint32_t> port = 0;
    std::atomic<uint32_t> failed = 0;
    std::atomic<uint32_t> stop = 0;
};

static void pin_to(std::initializer_list<uint64_t> cpus)
{
    cpu_set_t set;
    CPU_ZERO(&set);
    for(const uint64_t cpu : cpus)
        CPU_SET(cpu, &set);
    if(sched_setaffinity(0, sizeof(set), &set) != 0)
        throw BenchError(std::string("sched_setaffinity: ") + std::strerror(errno));
}

#ifndef NST_DISABLE_QUIC
// MsQuic keeps its global execution parameter behind the preview switch of msquic.h, which this file
// leaves off like the library does; these are the parameter and the head of its structure
constexpr uint32_t PARAM_GLOBAL_EXECUTION_CONFIG = 0x01000009;
struct ExecutionConfig
{
    uint32_t flags = 0;
    uint32_t polling_idle_timeout_us = 0;
    uint32_t processor_count = 0;
    uint16_t processors[2]{};
};

// MsQuic starts one worker per processor of the machine. A BMC has few, so keep to the given ones.
static const QUIC_API_TABLE *limit_quic_workers(std::initializer_list<uint16_t> cpus)
{
    const QUIC_API_TABLE *api = nullptr;
    if(QUIC_FAILED(MsQuicOpen2(&api)))
        throw BenchError("MsQuicOpen2 failed");
    ExecutionConfig config;
    if(cpus.size() > std::size(config.processors))
        throw std::invalid_argument("too many MsQuic processors");
    for(const uint16_t cpu : cpus)
        config.processors[config.processor_count++] = cpu;
    const auto size = static_cast<uint32_t>(offsetof(ExecutionConfig, processors) + cpus.size() * sizeof(uint16_t));
    if(QUIC_FAILED(api->SetParam(nullptr, PARAM_GLOBAL_EXECUTION_CONFIG, size, &config)))
        throw BenchError("MsQuic execution configuration was refused");
    return api; // kept open: the library stays configured for the transports created later
}
#endif

// ---- collector process ------------------------------------------------------------------------

class Collector
{
public:
    explicit Collector(Shared &shared)
        : _shared(shared)
    {
    }

    void Record(uint32_t iana_id, uint32_t payload_type_id, const uint8_t *data, uint16_t size)
    {
        std::scoped_lock lock(_mutex);
        _hash = mix_record(_hash, iana_id, payload_type_id, data, size);
        _bytes += sizeof(PayloadHeader) + size;
        ++_payloads;
        Publish();
    }

    void PollReset()
    {
        const uint32_t epoch = _shared.epoch.load();
        if(epoch == _epoch)
            return;
        std::scoped_lock lock(_mutex);
        _epoch = epoch;
        _hash = HASH_SEED;
        _bytes = 0;
        _payloads = 0;
        Publish();
        _shared.acknowledged.store(epoch);
    }

private:
    void Publish()
    {
        _shared.hash.store(_hash);
        _shared.bytes.store(_bytes);
        _shared.payloads.store(_payloads);
    }

    Shared &_shared;
    std::mutex _mutex;
    uint32_t _epoch = 0;
    uint64_t _hash = HASH_SEED;
    uint64_t _bytes = 0;
    uint64_t _payloads = 0;
};

// A container header followed by payload records that end exactly at the end of the datagram
static bool well_formed(const uint8_t *data, size_t size)
{
    if(size < sizeof(ContainerHeader) || std::memcmp(data, NST_CONTAINER_ID.data(), NST_CONTAINER_ID.size()) != 0 || data[NST_CONTAINER_ID.size()] != CONTAINER_VERSION)
        return false;
    for(size_t cursor = sizeof(ContainerHeader); cursor < size;)
    {
        if(size - cursor < sizeof(PayloadHeader))
            return false;
        PayloadHeader header{};
        std::memcpy(&header, data + cursor, sizeof(header));
        cursor += sizeof(header);
        if(header.payload_size > size - cursor)
            return false;
        cursor += header.payload_size;
    }
    return true;
}

// The socket calls take an IPv4 address as the generic sockaddr
static sockaddr *as_sockaddr(sockaddr_in *address)
{
    return static_cast<sockaddr *>(static_cast<void *>(address));
}

static void collect_udp(Shared &shared, Collector &collector)
{
    const int fd = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    const int receive_buffer = 8 * 1024 * 1024;
    setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &receive_buffer, sizeof(receive_buffer));
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if(socklen_t length = sizeof(address); fd < 0 || bind(fd, as_sockaddr(&address), sizeof(address)) != 0 || getsockname(fd, as_sockaddr(&address), &length) != 0)
        throw BenchError("collector socket");
    shared.port.store(ntohs(address.sin_port));

    std::vector<uint8_t> buffer(65536);
    while(shared.stop.load() == 0)
    {
        collector.PollReset();
        if(pollfd descriptor{ fd, POLLIN, 0 }; poll(&descriptor, 1, 1) <= 0)
            continue;
        for(;;)
        {
            const ssize_t received = recv(fd, buffer.data(), buffer.size(), MSG_DONTWAIT);
            if(received < 0)
                break;
            // Anyone on the host can send to this port: a record is read only if all of it arrived.
            // A datagram that is not a container counts for nothing, so the phase reports NO.
            if(!well_formed(buffer.data(), static_cast<size_t>(received)))
                continue;
            for(size_t cursor = sizeof(ContainerHeader); cursor < static_cast<size_t>(received);)
            {
                PayloadHeader header{};
                std::memcpy(&header, buffer.data() + cursor, sizeof(header));
                cursor += sizeof(header);
                collector.Record(header.iana_id, header.payload_type_id, buffer.data() + cursor, header.payload_size);
                cursor += header.payload_size;
            }
        }
    }
}

#ifndef NST_DISABLE_QUIC
static void collect_quic(Shared &shared, Collector &collector, const Options &options, std::string_view certificate, std::string_view key)
{
    // Its processors are only named when the benchmark pins: without, the host may have fewer
    if(options.pin != 0)
        static_cast<void>(limit_quic_workers({ static_cast<uint16_t>(options.cpu_base + 3) }));
    NetworkHandlers handlers;
    handlers.receive = [&collector](const NetworkPeer &, uint32_t iana_id, uint32_t payload_type_id, const uint8_t *data, uint16_t size) { collector.Record(iana_id, payload_type_id, data, size); };
    handlers.failure = [&shared](std::exception_ptr) { shared.failed.store(1); };
    QuicEndpoint endpoint;
    endpoint.role = network::Role::LISTEN;
    endpoint.endpoint = network::Endpoint{ "127.0.0.1", 0 };
    endpoint.tls.certificate_path = std::string(certificate);
    endpoint.tls.private_key_path = std::string(key);
    endpoint.stream = true;
    NetworkTransportQUIC transport(std::move(endpoint), std::move(handlers));
    transport.Start();
    shared.port.store(transport.Bound().at(0).endpoint.port);
    while(shared.stop.load() == 0)
    {
        collector.PollReset();
        std::this_thread::sleep_for(std::chrono::microseconds(200));
    }
    transport.Stop();
    transport.Join();
}
#endif

[[noreturn]] static void collector_main(Shared &shared, const Options &options, [[maybe_unused]] std::string_view certificate, [[maybe_unused]] std::string_view key)
{
    try
    {
        if(options.pin != 0)
            pin_to({ options.cpu_base + 3 });
        Collector collector(shared);
        if(options.output == "udp")
            collect_udp(shared, collector);
#ifndef NST_DISABLE_QUIC
        else
            collect_quic(shared, collector, options, certificate, key);
#endif
    }
    catch(const std::exception &error)
    {
        std::fprintf(stderr, "gateway_path_bench collector: %s\n", error.what());
        shared.failed.store(1);
        _exit(1);
    }
    _exit(0);
}

// ---- fixtures: what the producers of one BMC send ---------------------------------------------

struct Container
{
    std::vector<uint8_t> bytes;
    uint64_t payloads = 0;
};

class CaptureTransport final : public NetworkTransport
{
public:
    CaptureTransport(std::shared_ptr<std::vector<Container>> captured, uint64_t packet_size)
        : _captured(std::move(captured))
        , _packetSize(packet_size)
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

protected:
    bool SendContainer(const NetworkPeer *, const uint8_t *data, uint64_t size) override
    {
        Container container;
        container.bytes.assign(data, data + size);
        for(size_t cursor = sizeof(ContainerHeader); cursor + sizeof(PayloadHeader) <= size;)
        {
            PayloadHeader header{};
            std::memcpy(&header, data + cursor, sizeof(header));
            cursor += sizeof(header) + header.payload_size;
            ++container.payloads;
        }
        _captured->push_back(std::move(container));
        return true;
    }

private:
    std::shared_ptr<std::vector<Container>> _captured;
    uint64_t _packetSize;
};

struct Fixtures
{
    std::vector<Container> telemetry; ///< the producers taken in turn
    std::vector<Container> manifest;  ///< one full manifest of every producer
    double values_per_container = 0;  ///< a dispatch that exceeds the packet size leaves as several containers
};

constexpr size_t TELEMETRY_PER_PRODUCER = 64;

// A mix of precisions over the sensors: every 7th FLOAT64, of the others every 4th UINT32, the rest FLOAT32
static Nst::Precision sensor_precision(uint64_t s)
{
    if(s % 7 == 6)
        return Nst::Precision::FLOAT64;
    if(s % 4 == 3)
        return Nst::Precision::UINT32;
    return Nst::Precision::FLOAT32;
}

static Fixtures build_fixtures(const Options &options)
{
    static constexpr std::array UNITS{ PLDMSensorUnits::DegreesC, PLDMSensorUnits::Watts, PLDMSensorUnits::Volts, PLDMSensorUnits::Amps, PLDMSensorUnits::RPM, PLDMSensorUnits::Joules };
    Fixtures fixtures;
    std::vector<std::vector<Container>> telemetry(options.producers);
    uint64_t values = 0;
    uint64_t containers = 0;
    for(uint64_t producer = 0; producer < options.producers; ++producer)
    {
        auto captured = std::make_shared<std::vector<Container>>();
        auto owned = NstPtr(std::make_unique<NstP>([captured, &options](const std::string &) { return std::make_unique<CaptureTransport>(captured, options.packet_size); }).release(),
            [](Nst *nst) noexcept { std::unique_ptr<Nst> destroy(nst); });
        Nst &nst = *owned;
        nst.SetConfig(ConfigKey::ENDPOINT_URL, std::string("udp://127.0.0.1:9"));
        nst.SetConfig(ConfigKey::TRANSPORT_PACKET_SIZE, options.packet_size);
        nst.SetConfig(ConfigKey::MANIFEST_AUTO_SEND, false);
        nst.SetConfig(ConfigKey::TELEMETRY_AUTO_SEND, false);

        struct Sensor
        {
            Reading *reading = nullptr;
            Nst::Precision precision = Nst::Precision::FLOAT32;
        };
        std::vector<std::vector<Sensor>> devices;
        const uint64_t first_device = options.devices * producer / options.producers;
        const uint64_t last_device = options.devices * (producer + 1) / options.producers;
        for(uint64_t d = first_device; d < last_device; ++d)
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
            std::vector<Sensor> sensors;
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
            devices.push_back(std::move(sensors));
        }
        nst.SetConfig(ConfigKey::ACTIVE, true);

        captured->clear();
        nst.DispatchManifest();
        for(Container &container : *captured)
            fixtures.manifest.push_back(std::move(container));
        captured->clear();

        // spread 1: a batch touches as many devices as it has values; spread 0: consecutive sensors of one device
        std::vector<size_t> next_sensor(devices.size(), 0);
        size_t device = 0;
        uint64_t n = 0;
        while(captured->size() < TELEMETRY_PER_PRODUCER)
        {
            for(uint64_t i = 0; i < options.batch; ++i, ++n)
            {
                const Sensor &sensor = devices[device][next_sensor[device]];
                next_sensor[device] = (next_sensor[device] + 1) % devices[device].size();
                const bool advance = options.spread != 0 || next_sensor[device] == 0;
                switch(sensor.precision)
                {
                case Nst::Precision::UINT32:
                    sensor.reading->AddValue(static_cast<uint32_t>(n));
                    break;
                case Nst::Precision::FLOAT64:
                    sensor.reading->AddValue(static_cast<double>(n) * 0.5);
                    break;
                default:
                    sensor.reading->AddValue(static_cast<float>(n) * 0.25F);
                    break;
                }
                if(advance)
                    device = (device + 1) % devices.size();
            }
            nst.Dispatch();
        }
        values += n;
        containers += captured->size();
        captured->resize(TELEMETRY_PER_PRODUCER);
        telemetry[producer] = std::move(*captured);
    }
    for(size_t i = 0; i < TELEMETRY_PER_PRODUCER; ++i)
    {
        for(uint64_t producer = 0; producer < options.producers; ++producer)
            fixtures.telemetry.push_back(std::move(telemetry[producer][i]));
    }
    fixtures.values_per_container = static_cast<double>(values) / static_cast<double>(containers);
    return fixtures;
}

// ---- measurement ------------------------------------------------------------------------------

struct Usage
{
    uint64_t cpu_ns = 0;
    uint64_t user_us = 0;
    uint64_t system_us = 0;
    uint64_t voluntary = 0;
    uint64_t involuntary = 0;

    friend Usage operator-(const Usage &a, const Usage &b)
    {
        return { a.cpu_ns - b.cpu_ns, a.user_us - b.user_us, a.system_us - b.system_us, a.voluntary - b.voluntary, a.involuntary - b.involuntary };
    }
};

static Usage usage_of(int who, clockid_t clock)
{
    rusage usage{};
    getrusage(who, &usage);
    timespec ts{};
    clock_gettime(clock, &ts);
    return { static_cast<uint64_t>(ts.tv_sec) * 1000000000ULL + static_cast<uint64_t>(ts.tv_nsec),
        static_cast<uint64_t>(usage.ru_utime.tv_sec) * 1000000ULL + static_cast<uint64_t>(usage.ru_utime.tv_usec),
        static_cast<uint64_t>(usage.ru_stime.tv_sec) * 1000000ULL + static_cast<uint64_t>(usage.ru_stime.tv_usec), static_cast<uint64_t>(usage.ru_nvcsw), static_cast<uint64_t>(usage.ru_nivcsw) };
}

static Usage process_usage()
{
    return usage_of(RUSAGE_SELF, CLOCK_PROCESS_CPUTIME_ID);
}

static Usage thread_usage()
{
    return usage_of(RUSAGE_THREAD, CLOCK_THREAD_CPUTIME_ID);
}

// On-CPU time of every thread of this process, by thread id, with the thread name
static std::map<int, std::pair<std::string, uint64_t>> thread_times()
{
    std::map<int, std::pair<std::string, uint64_t>> times;
    DIR *directory = opendir("/proc/self/task");
    if(directory == nullptr)
        return times;
    while(const dirent *entry = readdir(directory))
    {
        if(entry->d_name[0] == '.')
            continue;
        const std::string base = std::string("/proc/self/task/") + entry->d_name;
        std::ifstream schedstat(base + "/schedstat");
        std::ifstream comm(base + "/comm");
        uint64_t on_cpu = 0;
        std::string name;
        if(schedstat >> on_cpu && std::getline(comm, name))
            times[std::atoi(entry->d_name)] = { name, on_cpu };
    }
    closedir(directory);
    return times;
}

static uint64_t elapsed_ns(SteadyClock::time_point from)
{
    return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(SteadyClock::now() - from).count());
}

struct LogState
{
    std::atomic<uint64_t> messages = 0;
    std::atomic<uint64_t> ready = 0;
};

static void log_callback(void *user_data, char const *message)
{
    auto &state = *static_cast<LogState *>(user_data);
    state.messages.fetch_add(1);
    if(message != nullptr && std::strstr(message, "is ready") != nullptr)
        state.ready.fetch_add(1);
}

// How long the collector may make no progress before it is taken to have lost something
constexpr uint64_t PROGRESS_TIMEOUT_NS = 3000000000ULL;

class Bench
{
public:
    Bench(const Options &options, Shared &shared, uint16_t input_port)
        : _options(options)
        , _shared(shared)
    {
        sockaddr_in address{};
        address.sin_family = AF_INET;
        address.sin_port = htons(input_port);
        address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        if(_socket < 0 || connect(_socket, as_sockaddr(&address), sizeof(address)) != 0)
        {
            if(_socket >= 0)
                close(_socket);
            throw BenchError("sender socket");
        }
    }

    Bench(const Bench &) = delete;
    Bench &operator=(const Bench &) = delete;
    Bench(Bench &&) = delete;
    Bench &operator=(Bench &&) = delete;

    ~Bench()
    {
        close(_socket);
    }

    // Sends one container at a time until the collector has seen a payload, then starts a clean epoch
    void WaitConnected(const Container &probe)
    {
        const uint64_t before = _shared.payloads.load();
        const auto start = SteadyClock::now();
        while(_shared.payloads.load() == before)
        {
            if(elapsed_ns(start) > 20000000000ULL || _shared.failed.load() != 0)
                throw BenchError("the gateway did not reach the collector");
            static_cast<void>(send(_socket, probe.bytes.data(), probe.bytes.size(), 0));
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        }
        Reset();
    }

    // Starts a clean epoch at the collector. What the previous phase sent while following the collector
    // must have arrived first, or a late payload of it would count towards the next phase: without that
    // boundary the measurement stops.
    void Reset()
    {
        uint64_t seen = _shared.payloads.load();
        auto progress = SteadyClock::now();
        while(seen < _awaited)
        {
            if(_shared.failed.load() != 0 || elapsed_ns(progress) > PROGRESS_TIMEOUT_NS)
                throw BenchError("the collector did not receive what the previous phase sent: no clean phase boundary");
            std::this_thread::sleep_for(std::chrono::microseconds(200));
            if(const uint64_t now = _shared.payloads.load(); now != seen)
            {
                seen = now;
                progress = SteadyClock::now();
            }
        }
        _awaited = 0;
        // Then let anything else in flight arrive
        for(int quiet = 0; quiet < 10;)
        {
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
            const uint64_t now = _shared.payloads.load();
            quiet = now == seen ? quiet + 1 : 0;
            seen = now;
        }
        const uint32_t epoch = _shared.epoch.fetch_add(1) + 1;
        const auto start = SteadyClock::now();
        while(_shared.acknowledged.load() != epoch)
        {
            if(_shared.failed.load() != 0 || elapsed_ns(start) > PROGRESS_TIMEOUT_NS)
                throw BenchError("the collector did not acknowledge a reset");
            std::this_thread::sleep_for(std::chrono::microseconds(200));
        }
    }

    struct Sent
    {
        uint64_t offered = 0; ///< containers the phase was to send
        uint64_t containers = 0;
        uint64_t payloads = 0;
        uint64_t bytes = 0;
        uint64_t hash = HASH_SEED;
        uint64_t send_ns = 0;   ///< until the last container was handed to the socket
        uint64_t wall_ns = 0;   ///< until the collector had every payload, or gave up waiting
        bool delivered = false; ///< every payload of the containers sent arrived
        Usage sender;
    };

    struct Phase
    {
        Sent sent;
        Usage gateway; ///< this process without the sending thread
        std::map<int, std::pair<std::string, uint64_t>> threads;
        uint64_t received_payloads = 0;
        uint64_t received_bytes = 0;
        bool identical = false;
    };

    // interval_ns 0 sends as fast as the collector follows, at most window payloads ahead, or one container
    // when that has more payloads than the window
    // flow false sends back to back whatever the collector has seen: what the input socket cannot hold is lost
    Phase Run(const std::vector<Container> &containers, uint64_t count, uint64_t interval_ns, bool flow = true)
    {
        Reset();
        Phase phase;
        const auto threads_before = thread_times();
        const Usage before = process_usage();
        // An exception must not leave the thread: it would end the process with the collector still running
        std::exception_ptr failure;
        std::thread sender(
            [this, &containers, count, interval_ns, flow, &phase, &failure]
            {
                try
                {
                    pthread_setname_np(pthread_self(), "bench_sender");
                    if(_options.pin != 0)
                        pin_to({ _options.cpu_base + 2 });
                    const Usage start = thread_usage();
                    phase.sent = Send(containers, count, interval_ns, flow);
                    phase.sent.sender = thread_usage() - start;
                }
                catch(...) // NOSONAR cpp:S2738: any exception is carried to the joining thread, which rethrows it
                {
                    failure = std::current_exception();
                }
            });
        sender.join();
        if(failure)
            std::rethrow_exception(failure);
        // Acknowledgments and completions of the last sends
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
        phase.gateway = process_usage() - before;
        phase.gateway.cpu_ns -= std::min(phase.gateway.cpu_ns, phase.sent.sender.cpu_ns);
        phase.gateway.user_us -= std::min(phase.gateway.user_us, phase.sent.sender.user_us);
        phase.gateway.system_us -= std::min(phase.gateway.system_us, phase.sent.sender.system_us);
        phase.gateway.voluntary -= std::min(phase.gateway.voluntary, phase.sent.sender.voluntary);
        phase.gateway.involuntary -= std::min(phase.gateway.involuntary, phase.sent.sender.involuntary);
        for(const auto &[thread, after] : thread_times())
        {
            const auto found = threads_before.find(thread);
            if(found != threads_before.end() && after.second > found->second.second)
                phase.threads[thread] = { after.first, after.second - found->second.second };
        }
        phase.received_payloads = _shared.payloads.load();
        phase.received_bytes = _shared.bytes.load();
        phase.identical = phase.sent.containers == phase.sent.offered && phase.sent.delivered && phase.received_payloads == phase.sent.payloads && phase.received_bytes == phase.sent.bytes
                       && _shared.hash.load() == phase.sent.hash;
        // A phase that follows the collector expects all it sent to arrive; one that does not expects losses
        _awaited = flow ? phase.sent.payloads : 0;
        return phase;
    }

private:
    Sent Send(const std::vector<Container> &containers, uint64_t count, uint64_t interval_ns, bool flow) const
    {
        Sent sent;
        sent.offered = count;
        const auto start = SteadyClock::now();
        timespec deadline{};
        clock_gettime(CLOCK_MONOTONIC, &deadline);
        auto progress = SteadyClock::now();
        uint64_t seen = 0;
        const auto wait_for = [this, &progress, &seen](uint64_t payloads, bool spin)
        {
            for(;;)
            {
                const uint64_t now = _shared.payloads.load();
                if(now >= payloads)
                    return true;
                if(now != seen)
                {
                    seen = now;
                    progress = SteadyClock::now();
                }
                else if(elapsed_ns(progress) > PROGRESS_TIMEOUT_NS)
                    return false; // a container was lost on the way
                if(!spin)
                    std::this_thread::sleep_for(std::chrono::microseconds(200));
            }
        };
        // Waits until the container may go out; false when the collector stopped making progress
        const auto may_send = [this, &deadline, &sent, &wait_for, interval_ns, flow](const Container &container)
        {
            if(interval_ns != 0)
            {
                deadline.tv_nsec += static_cast<long>(interval_ns % 1000000000ULL);
                deadline.tv_sec += static_cast<time_t>(interval_ns / 1000000000ULL) + deadline.tv_nsec / 1000000000L;
                deadline.tv_nsec %= 1000000000L;
                while(clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &deadline, nullptr) == EINTR)
                {
                    // A signal cut the sleep short: sleep again until the same deadline
                }
                return true;
            }
            // The collector can only be awaited for what was sent: a container with more payloads than
            // the window goes out once nothing is outstanding
            return !flow || sent.payloads + container.payloads <= _options.window || wait_for(std::min(sent.payloads, sent.payloads + container.payloads - _options.window), true);
        };
        for(uint64_t i = 0; i < count; ++i)
        {
            const Container &container = containers[i % containers.size()];
            if(!may_send(container) || send(_socket, container.bytes.data(), container.bytes.size(), 0) != static_cast<ssize_t>(container.bytes.size()))
                break;
            ++sent.containers;
            sent.payloads += container.payloads;
            sent.bytes += container.bytes.size() - sizeof(ContainerHeader);
            for(size_t cursor = sizeof(ContainerHeader); cursor + sizeof(PayloadHeader) <= container.bytes.size();)
            {
                PayloadHeader header{};
                std::memcpy(&header, container.bytes.data() + cursor, sizeof(header));
                cursor += sizeof(header);
                sent.hash = mix_record(sent.hash, header.iana_id, header.payload_type_id, container.bytes.data() + cursor, header.payload_size);
                cursor += header.payload_size;
            }
        }
        sent.send_ns = elapsed_ns(start);
        // The phase lasts until the collector has every payload. A sender that follows the collector
        // keeps polling it, so that the wait does not add the length of a sleep.
        progress = SteadyClock::now();
        // Whatever the socket accepted is awaited, also when a later container was not sent
        sent.delivered = wait_for(sent.payloads, interval_ns == 0 && flow);
        sent.wall_ns = elapsed_ns(start);
        return sent;
    }

    const Options &_options;
    Shared &_shared;
    int _socket = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    uint64_t _awaited = 0; ///< payloads of the previous phase the collector still has to receive
};

static void print_phase(const char *name, const Bench::Phase &phase, bool threads)
{
    const auto containers = static_cast<double>(std::max<uint64_t>(phase.sent.containers, 1));
    const auto payloads = static_cast<double>(std::max<uint64_t>(phase.sent.payloads, 1));
    const auto split = static_cast<double>(std::max<uint64_t>(phase.gateway.user_us + phase.gateway.system_us, 1));
    std::printf("%s containers=%llu payloads=%llu record_bytes=%llu wall_us_per_container=%.2f gw_cpu_us_per_container=%.3f gw_cpu_us_per_payload=%.3f", name,
        static_cast<unsigned long long>(phase.sent.containers), static_cast<unsigned long long>(phase.sent.payloads), static_cast<unsigned long long>(phase.sent.bytes),
        static_cast<double>(phase.sent.wall_ns) / 1e3 / containers, static_cast<double>(phase.gateway.cpu_ns) / 1e3 / containers, static_cast<double>(phase.gateway.cpu_ns) / 1e3 / payloads);
    std::printf(" user_share=%.2f switches_per_container=%.2f identical=%s", static_cast<double>(phase.gateway.user_us) / split,
        static_cast<double>(phase.gateway.voluntary + phase.gateway.involuntary) / containers, phase.identical ? "yes" : "NO");
    // What was asked for, what of it was never sent, and what the collector has of the payloads sent
    std::printf(" offered=%llu unsent=%llu delivered_payloads=%llu\n", static_cast<unsigned long long>(phase.sent.offered), static_cast<unsigned long long>(phase.sent.offered - phase.sent.containers),
        static_cast<unsigned long long>(phase.received_payloads));
    if(!threads)
        return;
    std::vector<std::pair<uint64_t, std::string>> rows;
    for(const auto &[thread, entry] : phase.threads)
    {
        if(entry.first != "bench_sender")
            rows.emplace_back(entry.second, entry.first + "/" + std::to_string(thread));
    }
    std::sort(rows.rbegin(), rows.rend());
    for(size_t i = 0; i < rows.size() && i < 6; ++i)
        std::printf("  thread %s cpu_us_per_container=%.3f\n", rows[i].second.c_str(), static_cast<double>(rows[i].first) / 1e3 / containers);
}

// Datagrams the kernel dropped at full UDP receive buffers, over all sockets of this network namespace
static uint64_t udp_receive_buffer_errors()
{
    std::ifstream snmp("/proc/net/snmp");
    std::string names;
    std::string values;
    while(std::getline(snmp, names))
    {
        if(names.rfind("Udp:", 0) != 0 || !std::getline(snmp, values))
            continue;
        std::istringstream name_stream(names);
        std::istringstream value_stream(values);
        std::string name;
        std::string value;
        while(name_stream >> name && value_stream >> value)
        {
            if(name == "RcvbufErrors")
                return std::strtoull(value.c_str(), nullptr, 10);
        }
    }
    return 0;
}

static uint16_t free_udp_port()
{
    const int fd = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if(socklen_t length = sizeof(address); fd < 0 || bind(fd, as_sockaddr(&address), sizeof(address)) != 0 || getsockname(fd, as_sockaddr(&address), &length) != 0)
        throw BenchError("no free UDP port");
    close(fd);
    return ntohs(address.sin_port);
}

static void check(nst_gateway_status_t status, const char *what)
{
    if(status != NST_GATEWAY_STATUS_OK)
        throw BenchError(std::string(what) + ": " + nst_gateway_status_string(status));
}

static int run(const Options &options)
{
    void *mapping = mmap(nullptr, sizeof(Shared), PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    if(mapping == MAP_FAILED)
        throw BenchError(std::string("mmap: ") + std::strerror(errno));
    auto *shared = new (mapping) Shared();
    std::string ca;
    std::string certificate;
    std::string key;
#ifndef NST_DISABLE_QUIC
    std::unique_ptr<qa::CertificateFiles> certificates;
    if(options.output == "quic")
    {
        certificates = std::make_unique<qa::CertificateFiles>(qa::GenerateCertificates());
        ca = certificates->ca_certificate.string();
        certificate = certificates->server_certificate.string();
        key = certificates->server_key.string();
    }
#endif

    // The collector is forked before this process has any other thread
    const pid_t collector = fork();
    if(collector < 0)
        throw BenchError("fork");
    if(collector == 0)
        collector_main(*shared, options, certificate, key);
    class StopCollector
    {
    public:
        StopCollector(Shared *shared, pid_t process)
            : _shared(shared)
            , _process(process)
        {
        }
        StopCollector(const StopCollector &) = delete;
        StopCollector &operator=(const StopCollector &) = delete;
        StopCollector(StopCollector &&) = delete;
        StopCollector &operator=(StopCollector &&) = delete;
        ~StopCollector()
        {
            _shared->stop.store(1);
            while(waitpid(_process, nullptr, 0) < 0 && errno == EINTR)
            {
                // A signal cut the wait short: the collector is not reaped yet
            }
        }

    private:
        Shared *_shared;
        pid_t _process;
    };
    const StopCollector stop_collector(shared, collector);
    for(int i = 0; shared->port.load() == 0; ++i)
    {
        if(i > 5000 || shared->failed.load() != 0)
            throw BenchError("the collector did not start");
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }

    const Fixtures fixtures = build_fixtures(options);
    uint64_t telemetry_payloads = 0;
    uint64_t telemetry_bytes = 0;
    for(const Container &container : fixtures.telemetry)
    {
        telemetry_payloads += container.payloads;
        telemetry_bytes += container.bytes.size();
    }
    uint64_t manifest_payloads = 0;
    uint64_t manifest_bytes = 0;
    for(const Container &container : fixtures.manifest)
    {
        manifest_payloads += container.payloads;
        manifest_bytes += container.bytes.size();
    }
    std::printf("config output=%s producers=%llu devices=%llu sensors=%llu batch=%llu spread=%llu packet_size=%llu log=%llu\n", options.output.c_str(),
        static_cast<unsigned long long>(options.producers), static_cast<unsigned long long>(options.devices), static_cast<unsigned long long>(options.sensors),
        static_cast<unsigned long long>(options.batch), static_cast<unsigned long long>(options.spread), static_cast<unsigned long long>(options.packet_size),
        static_cast<unsigned long long>(options.log));
    std::printf(
        "fixtures telemetry_values_per_container=%.2f telemetry_payloads_per_container=%.2f telemetry_bytes_per_container=%.1f manifest_containers=%zu manifest_payloads=%llu manifest_bytes=%llu\n",
        fixtures.values_per_container, static_cast<double>(telemetry_payloads) / static_cast<double>(fixtures.telemetry.size()),
        static_cast<double>(telemetry_bytes) / static_cast<double>(fixtures.telemetry.size()), fixtures.manifest.size(), static_cast<unsigned long long>(manifest_payloads),
        static_cast<unsigned long long>(manifest_bytes));

    // The gateway, configured the way the OpenBMC daemon configures it: one UDP input, a log callback, no system UUID
    pthread_setname_np(pthread_self(), "gateway");
    if(options.pin != 0)
        pin_to({ options.cpu_base, options.cpu_base + 1 });
#ifndef NST_DISABLE_QUIC
    if(options.output == "quic" && options.pin != 0)
        static_cast<void>(limit_quic_workers({ static_cast<uint16_t>(options.cpu_base), static_cast<uint16_t>(options.cpu_base + 1) }));
#endif
    const uint16_t input_port = free_udp_port();
    LogState log;
    nst_gateway_t *gateway = nullptr;
    check(nst_gateway_create(&gateway), "create");
    const std::unique_ptr<nst_gateway_t, void (*)(nst_gateway_t *)> owner(gateway, [](nst_gateway_t *handle) { nst_gateway_destroy(handle); });
    if(options.log != 0)
        check(nst_gateway_set_log_callback(gateway, &log_callback, &log), "set_log_callback");
    const std::string uri = (options.output == "quic" ? "quic://localhost:" : "udp://127.0.0.1:") + std::to_string(shared->port.load());
    check(nst_gateway_set_output_uri(gateway, uri.c_str()), "set_output_uri");
#ifndef NST_DISABLE_QUIC
    if(options.output == "quic")
    {
        check(nst_gateway_set_quic_mode(gateway, NST_GATEWAY_QUIC_MODE_STREAM), "set_quic_mode");
        check(nst_gateway_set_quic_tls(gateway, ca.c_str(), nullptr, nullptr, "localhost"), "set_quic_tls");
    }
#endif
    if(options.udp_rcvbuf != 0)
        check(nst_gateway_set_udp_receive_buffer_size(gateway, static_cast<uint32_t>(options.udp_rcvbuf)), "set_udp_receive_buffer_size");
    check(nst_gateway_add_input(gateway, "127.0.0.1", input_port), "add_input");
    check(nst_gateway_start(gateway), "start");
    pthread_setname_np(pthread_self(), "bench_main");

    Bench bench(options, *shared, input_port);
    bench.WaitConnected(fixtures.telemetry.front());

    // Phase 1: nothing arrives
    if(options.idle_seconds != 0)
    {
        const uint64_t ready = log.ready.load();
        const Usage before = process_usage();
        std::this_thread::sleep_for(std::chrono::seconds(options.idle_seconds));
        const Usage idle = process_usage() - before;
        const auto seconds = static_cast<double>(options.idle_seconds);
        std::printf("idle seconds=%llu gw_cpu_us_per_second=%.1f switches_per_second=%.1f reconnects=%llu\n", static_cast<unsigned long long>(options.idle_seconds),
            static_cast<double>(idle.cpu_ns) / 1e3 / seconds, static_cast<double>(idle.voluntary + idle.involuntary) / seconds, static_cast<unsigned long long>(log.ready.load() - ready));
        bench.WaitConnected(fixtures.telemetry.front());
    }

    // Phase 2: the rate of one BMC
    if(options.paced_seconds != 0)
    {
        const double rate = static_cast<double>(options.value_rate) / fixtures.values_per_container;
        const double containers = rate * static_cast<double>(options.paced_seconds);
        const double interval_ns = 1e9 / rate;
        // The count must fit its type and every container needs an interval of at least a nanosecond
        if(containers >= std::ldexp(1.0, 64) || interval_ns < 1.0)
            throw BenchError("the paced phase cannot run at this --value-rate and --paced-seconds");
        const auto count = static_cast<uint64_t>(containers);
        const Bench::Phase phase = bench.Run(fixtures.telemetry, std::max<uint64_t>(count, 1), static_cast<uint64_t>(interval_ns));
        print_phase("telemetry_paced", phase, false);
        std::printf("  rate containers_per_second=%.1f gw_cpu_percent_of_one_core=%.4f\n", rate, static_cast<double>(phase.gateway.cpu_ns) / static_cast<double>(phase.sent.wall_ns) * 100.0);
    }

    // Phase 3: as fast as the path takes it
    if(options.containers != 0)
    {
        if(!bench.Run(fixtures.telemetry, std::min<uint64_t>(options.containers, 20000), 0).identical)
            throw BenchError("the warm-up did not arrive complete");
        print_phase("telemetry_unpaced", bench.Run(fixtures.telemetry, options.containers, 0), true);
    }

    // Phase 4: every producer sends its manifest again, as it does on its timer. The first round fills the cache.
    std::vector<double> rounds;
    bool manifest_complete = true;
    for(uint64_t round = 0; round < options.manifest_rounds; ++round)
    {
        const Bench::Phase phase = bench.Run(fixtures.manifest, fixtures.manifest.size(), 0);
        manifest_complete = manifest_complete && phase.identical;
        if(round == 0)
            print_phase("manifest_first_round", phase, false);
        else
            rounds.push_back(static_cast<double>(phase.gateway.cpu_ns) / 1e6);
        if(!phase.identical)
            std::printf("manifest round %llu NOT identical\n", static_cast<unsigned long long>(round));
    }
    if(!rounds.empty())
    {
        std::sort(rounds.begin(), rounds.end());
        std::printf("manifest_round sensors=%llu gw_cpu_ms min=%.3f median=%.3f max=%.3f\n", static_cast<unsigned long long>(options.sensors), rounds.front(), rounds[rounds.size() / 2],
            rounds.back());
    }

    // Phase 5: the replay of the cached manifest that a collector gets when it connects. Only a cache that
    // holds the whole manifest is timed; without manifest rounds one untimed round fills it.
    if(options.cached_rounds != 0)
    {
        if(options.manifest_rounds == 0)
            manifest_complete = bench.Run(fixtures.manifest, fixtures.manifest.size(), 0).identical;
        if(!manifest_complete)
            throw BenchError("the manifest did not arrive complete, so the gateway's cache is not full");
    }
    std::vector<double> replays;
    for(uint64_t round = 0; round < options.cached_rounds; ++round)
    {
        bench.Reset();
        const Usage before = thread_usage();
        check(nst_gateway_dispatch_cached_manifest(gateway), "dispatch_cached_manifest");
        replays.push_back(static_cast<double>((thread_usage() - before).cpu_ns) / 1e6);
        bench.Reset();
        if(round + 1 == options.cached_rounds)
        {
            std::sort(replays.begin(), replays.end());
            std::printf("cached_manifest sensors=%llu caller_cpu_ms min=%.3f median=%.3f max=%.3f\n", static_cast<unsigned long long>(options.sensors), replays.front(), replays[replays.size() / 2],
                replays.back());
        }
    }
    // Reset() cleared the collector after the last replay; send it once more to report what a replay carries
    if(options.cached_rounds != 0)
    {
        check(nst_gateway_dispatch_cached_manifest(gateway), "dispatch_cached_manifest");
        std::this_thread::sleep_for(std::chrono::milliseconds(300));
        std::printf("cached_manifest_output payloads=%llu record_bytes=%llu hash=%016llx\n", static_cast<unsigned long long>(shared->payloads.load()),
            static_cast<unsigned long long>(shared->bytes.load()), static_cast<unsigned long long>(shared->hash.load()));
    }
    // Phase 6: a producer that sends its whole manifest back to back, and six times that. The input socket
    // holds what the gateway has not read yet; what does not fit is dropped by the kernel.
    for(const uint64_t datagrams : { uint64_t{ 500 }, uint64_t{ 3000 } })
    {
        if(options.burst == 0)
            break;
        const uint64_t dropped = udp_receive_buffer_errors();
        const Bench::Phase phase = bench.Run(fixtures.manifest, datagrams, 0, false);
        std::printf("burst offered_datagrams=%llu sent_datagrams=%llu unsent_datagrams=%llu bytes_per_datagram=%.0f send_us_per_datagram=%.2f", static_cast<unsigned long long>(phase.sent.offered),
            static_cast<unsigned long long>(phase.sent.containers), static_cast<unsigned long long>(phase.sent.offered - phase.sent.containers),
            static_cast<double>(manifest_bytes) / static_cast<double>(fixtures.manifest.size()),
            static_cast<double>(phase.sent.send_ns) / 1e3 / static_cast<double>(std::max<uint64_t>(phase.sent.containers, 1)));
        std::printf(" delivered_payloads=%llu lost_payloads=%llu rcvbuf_errors=%llu udp_rcvbuf=%llu\n", static_cast<unsigned long long>(phase.received_payloads),
            static_cast<unsigned long long>(phase.sent.payloads - phase.received_payloads), static_cast<unsigned long long>(udp_receive_buffer_errors() - dropped),
            static_cast<unsigned long long>(options.udp_rcvbuf));
    }
    std::printf("log messages=%llu\n", static_cast<unsigned long long>(log.messages.load()));
    check(nst_gateway_stop(gateway), "stop");
    // A failed worker is reported by the wait, not by the stop
    check(nst_gateway_wait(gateway), "wait");
    return shared->failed.load() == 0 ? 0 : 1;
}
}

int main(int argc, char **argv)
{
    try
    {
        return gateway_path_bench::run(gateway_path_bench::parse(argc, argv));
    }
    catch(const std::exception &error)
    {
        std::fprintf(stderr, "gateway_path_bench: %s\n", error.what());
        return 1;
    }
}
