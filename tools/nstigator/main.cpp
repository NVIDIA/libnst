// SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include <algorithm>
#include <arpa/inet.h>
#include <array>
#include <atomic>
#include <chrono>
#include <csignal>
#include <cstdlib>
#include <cstring>
#include <fmt/format.h>
#include <fmt/ranges.h>
#include <iostream>
#include <limits>
#include <memory>
#include <netinet/in.h>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <sys/socket.h>
#include <system_error>
#include <thread>
#include <unistd.h>
#include <variant>
#include <vector>
#include "../uuid.h"
#include "nst_api.h"
#include "nst_defs.h"
#include "uri.h"

static std::atomic<bool> g_nstigator_stop = false;

static void nstigator_on_signal(int)
{
    g_nstigator_stop.store(true, std::memory_order_relaxed);
}

namespace
{

constexpr uint16_t kDefaultQAPort = 29437;
constexpr uint32_t kDeviceSchemaId = 1;
constexpr uint64_t kDeviceId = 1;
constexpr auto TCP_MANIFEST_INTERVAL = std::chrono::seconds(5);
// After a stall, a paced burst makes up at most this many dispatches back-to-back.
constexpr int PACE_MAX_CATCH_UP = 32;
// The HMC device of schema_db/nvidia-5703.json; its schema ID binds it to the root instance.
constexpr uint32_t kHmcSchemaId = 393473;
constexpr uint64_t kAutoManifestIntervalMs = 500;
constexpr uint64_t kAutoTelemetryIntervalMs = 100;

uint16_t default_port_from_env()
{
    const char *e = std::getenv("NSTIGATOR_PORT");
    if(!e || !e[0])
        return kDefaultQAPort;
    char *end = nullptr;
    unsigned long v = std::strtoul(e, &end, 10);
    // Require the whole string to be a valid number in range (reject trailing junk).
    if(end == e || *end != '\0' || v < 1024 || v > 65535)
        return kDefaultQAPort;
    return static_cast<uint16_t>(v);
}

void print_usage(const char *argv0)
{
    std::cerr << "Usage: " << std::endl
              << "\t" << std::string(argv0) << " <mode> [options]" << std::endl
              << "Mode:" << std::endl
              << "  correctness Print a correctness summary" << std::endl
              << "  burst       Run a timed burst" << std::endl
              << "  throughput  Run a timed burst with throughput" << std::endl
              << "  negative    Send negative probes (malformed UDP payloads)" << std::endl
              << "  latency     Run a timed burst with latency" << std::endl
              << "  soak        Run a timed soak" << std::endl
              << "  devices     Two devices, signed sensor IDs, a partial manifest, interval readings, RemoveDevice" << std::endl
              << "  actuation   Register CPU and GPU power knobs on tcp://host:port and print each request" << std::endl
              << "  schema      Resolve one sensor through a schema database and send a reading" << std::endl
              << "Options:" << std::endl
              << "  --host | -h <address>       Destination address (default: 127.0.0.1)" << std::endl
              << "  --port | -p <port>          Destination port (default: 29437)" << std::endl
#ifndef NST_DISABLE_QUIC
              << "  --transport <udp|tcp|quic>  Transport protocol (default: udp; negative requires udp)" << std::endl
              << "  --ca <file>                 quic: CA file that verifies the server" << std::endl
              << "  --cert <file>               quic: PEM client certificate (with --key)" << std::endl
              << "  --key <file>                quic: PEM client private key (with --cert)" << std::endl
              << "  --server-name <name>        quic: TLS server name (default: the host)" << std::endl
              << "  --quic-mode <mode>          quic: datagram or stream (default: datagram)" << std::endl
#else
              << "  --transport <udp|tcp>       Transport protocol (default: udp; negative requires udp)" << std::endl
#endif
              << "  --listen                    tcp and actuation: listen for the peer instead of connecting" << std::endl
              << "  --count <count>             Count of dispatches (default: 12000)" << std::endl
              << "  --case <case>               Case number for throughput mode (1..6)" << std::endl
              << "  --seconds <seconds>         Seconds to run soak or actuation mode (default: 60)" << std::endl
              << "  --rate <rate>               Dispatches per second (burst, throughput, latency: unlimited; soak: 500)" << std::endl
              << "  --soak-manifest-every <N>   Extra DispatchManifest every N payload iterations (0 = no iteration-based refresh)" << std::endl
              << "  --system-uuid <uuid>        Send telemetry as type 3 aggregates with this system UUID" << std::endl
              << "  --auto-send                 burst: let the worker dispatch telemetry and manifests" << std::endl
              << "  --continue-on-failure       burst and soak: count failed dispatches instead of exiting" << std::endl
              << "  --device-id <id>            actuation: device ID of the knobs' device (default: 1)" << std::endl
              << "  --schema-db <file>          schema: compiled schema database (required)" << std::endl
              << "  --instance <path>           schema: child instance (default: GPU_1)" << std::endl
              << "  --sensor <name>             schema: sensor name (default: temp)" << std::endl;
}

struct app_config
{
    std::string host = "127.0.0.1";
    std::string transport = "udp";
    uint16_t port = kDefaultQAPort;
    std::string mode;
    uint64_t count = 0;
    unsigned throughput_case = 0;
    unsigned soak_seconds = 60;
    std::optional<unsigned> rate;
    /// Extra DispatchManifest every N payload iterations (i>0 && i%N==0). 0 disables iteration-based refreshes.
    unsigned soak_manifest_every = 0;
    bool listen = false;
    std::string ca;
    std::string cert;
    std::string key;
    std::string server_name;
    std::string quic_mode = "datagram";
    std::optional<nst::SystemUUID> system_uuid;
    bool auto_send = false;
    bool continue_on_failure = false;
    uint64_t device_id = kDeviceId;
    std::string schema_db;
    std::string instance = "GPU_1";
    std::string sensor = "temp";
};

struct throughput_spec
{
    uint64_t count = 0;
    /// Extra DispatchManifest every N payload iterations (i>0 && i%N==0). 0 disables iteration-based refreshes.
    uint64_t manifest_every = 0;
};

std::optional<throughput_spec> throughput_spec_for_case(unsigned case_id)
{
    switch(case_id)
    {
    case 1:
        return throughput_spec{ 11000, 400 };
    case 2:
        return throughput_spec{ 11000, 800 };
    case 3:
        return throughput_spec{ 11000, 1000 };
    case 4:
        return throughput_spec{ 11000, 0 };
    case 5:
        return throughput_spec{ 11500, 0 };
    case 6:
        return throughput_spec{ 12000, 0 };
    default:
        return std::nullopt;
    }
}

uint64_t parse_arg_value(const char *arg, std::string_view name)
{
    try
    {
        const std::string value(arg);
        // Reject signed input and trailing characters (std::stoull would otherwise
        // accept "-5" as a wrapped value and "5x" as 5).
        if(value.find('-') != std::string::npos)
        {
            std::cerr << fmt::format("error: invalid argument {}: '{}' is not a non-negative integer\n", name, value);
            return 0;
        }
        std::size_t pos = 0;
        const uint64_t result = std::stoull(value, &pos);
        if(pos != value.size())
        {
            std::cerr << fmt::format("error: invalid argument {}: trailing characters in '{}'\n", name, value);
            return 0;
        }
        return result;
    }
    catch(const std::invalid_argument &e)
    {
        std::cerr << fmt::format("error: invalid argument {}: {}\n", name, e.what());
    }
    catch(const std::out_of_range &e)
    {
        std::cerr << fmt::format("error: {}: out of range: {}\n", name, e.what());
    }
    return 0;
}

#ifndef NST_DISABLE_QUIC
/// The QUIC TLS or mode setting an option names, or nullptr.
std::string *quic_option(app_config &cfg, std::string_view option)
{
    if(option == "--ca")
        return &cfg.ca;
    if(option == "--cert")
        return &cfg.cert;
    if(option == "--key")
        return &cfg.key;
    if(option == "--server-name")
        return &cfg.server_name;
    if(option == "--quic-mode")
        return &cfg.quic_mode;
    return nullptr;
}
#endif

/// The schema mode setting an option names, or nullptr.
std::string *schema_option(app_config &cfg, std::string_view option)
{
    if(option == "--schema-db")
        return &cfg.schema_db;
    if(option == "--instance")
        return &cfg.instance;
    if(option == "--sensor")
        return &cfg.sensor;
    return nullptr;
}

bool parse_args(int argc, char *argv[], app_config &cfg)
{
    const std::vector<std::string> modes = { "correctness", "burst", "throughput", "negative", "latency", "soak", "devices", "actuation", "schema" };
    if(argc < 2)
        return false;
    cfg.mode = std::string(argv[1]);
    if(std::find(modes.begin(), modes.end(), cfg.mode) == modes.end())
        return false;
    cfg.port = default_port_from_env();
    for(int i = 2; i < argc;)
    {
        std::string_view a = argv[i];
        if(a == "--host" || a == "-h")
        {
            if(i + 1 >= argc)
                return false;
            cfg.host = argv[i + 1];
            i += 2;
        }
        else if(a == "--transport")
        {
            // Require an explicit supported protocol before constructing the endpoint.
            if(i + 1 >= argc)
                return false;
            cfg.transport = argv[i + 1];
#ifndef NST_DISABLE_QUIC
            if(cfg.transport != "udp" && cfg.transport != "tcp" && cfg.transport != "quic")
#else
            if(cfg.transport != "udp" && cfg.transport != "tcp")
#endif
            {
                std::cerr << fmt::format("error: unknown transport '{}'\n", cfg.transport);
                return false;
            }
            i += 2;
        }
#ifndef NST_DISABLE_QUIC
        else if(std::string *tls = quic_option(cfg, a); tls)
        {
            if(i + 1 >= argc)
                return false;
            *tls = argv[i + 1];
            i += 2;
        }
#endif
        else if(a == "--listen")
        {
            cfg.listen = true;
            ++i;
        }
        else if(a == "--auto-send")
        {
            cfg.auto_send = true;
            ++i;
        }
        else if(a == "--continue-on-failure")
        {
            cfg.continue_on_failure = true;
            ++i;
        }
        else if(a == "--system-uuid")
        {
            nst::SystemUUID uuid{};
            if(i + 1 >= argc || cfg.system_uuid || !parse_system_uuid(argv[i + 1], uuid.data()))
                return false;
            cfg.system_uuid = uuid;
            i += 2;
        }
        else if(a == "--device-id")
        {
            if(i + 1 >= argc)
                return false;
            cfg.device_id = parse_arg_value(argv[i + 1], a);
            if(cfg.device_id == 0)
                return false;
            i += 2;
        }
        else if(std::string *schema = schema_option(cfg, a); schema)
        {
            if(i + 1 >= argc)
                return false;
            *schema = argv[i + 1];
            i += 2;
        }
        else if(a == "--port" || a == "-p")
        {
            if(i + 1 >= argc)
                return false;
            unsigned long pv = parse_arg_value(argv[i + 1], a);
            if(pv == 0)
                return false;
            if(pv < 1024 || pv > 65535)
                return false;
            cfg.port = static_cast<uint16_t>(pv);
            i += 2;
        }
        else if(a == "--count")
        {
            if(i + 1 >= argc)
                return false;
            cfg.count = parse_arg_value(argv[i + 1], a);
            if(cfg.count == 0)
                return false;
            i += 2;
        }
        else if(a == "--case")
        {
            if(i + 1 >= argc)
                return false;
            cfg.throughput_case = static_cast<unsigned int>(parse_arg_value(argv[i + 1], a));
            if(cfg.throughput_case == 0)
                return false;
            i += 2;
        }
        else if(a == "--seconds")
        {
            if(i + 1 >= argc)
                return false;
            cfg.soak_seconds = static_cast<unsigned int>(parse_arg_value(argv[i + 1], a));
            if(cfg.soak_seconds == 0)
                return false;
            i += 2;
        }
        else if(a == "--rate")
        {
            if(i + 1 >= argc)
                return false;
            const uint64_t rate = parse_arg_value(argv[i + 1], a);
            if(rate == 0 || rate > std::numeric_limits<unsigned>::max())
                return false;
            cfg.rate = static_cast<unsigned>(rate);
            i += 2;
        }
        else if(a == "--soak-manifest-every")
        {
            if(i + 1 >= argc)
                return false;
            cfg.soak_manifest_every = static_cast<unsigned int>(parse_arg_value(argv[i + 1], a));
            i += 2;
        }
        else
            return false;
    }
    const bool tls_given = !cfg.ca.empty() || !cfg.cert.empty() || !cfg.key.empty() || !cfg.server_name.empty() || cfg.quic_mode != "datagram";
    if(cfg.transport != "quic" && tls_given)
    {
        std::cerr << "error: --ca, --cert, --key, --server-name, and --quic-mode require --transport quic\n";
        return false;
    }
    if(cfg.quic_mode != "datagram" && cfg.quic_mode != "stream")
        return false;
    if(cfg.listen && cfg.transport != "tcp" && cfg.mode != "actuation")
    {
        std::cerr << "error: --listen requires --transport tcp\n";
        return false;
    }
    if(cfg.mode == "schema" && cfg.schema_db.empty())
    {
        std::cerr << "error: schema mode requires --schema-db\n";
        return false;
    }
    // Malformed datagram probes exercise UDP framing only.
    return cfg.mode != "negative" || cfg.transport == "udp";
}

void send_negative_probes(const std::string &host, uint16_t port)
{
    int fd = socket(AF_INET, SOCK_DGRAM, 0);
    if(fd < 0)
    {
        std::cerr << fmt::format("error: socket: {}\n", strerror(errno));
        std::exit(2);
    }
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(port);
    if(inet_pton(AF_INET, host.c_str(), &addr.sin_addr) != 1)
    {
        std::cerr << fmt::format("error: invalid host {}\n", host);
        close(fd);
        std::exit(2);
    }

    std::vector<std::vector<uint8_t>> probes;
    {
        std::vector<uint8_t> p = { 0xde, 0xad, 0x01 }; // too short
        probes.push_back(std::move(p));
    }
    {
        std::vector<uint8_t> p = { 'X', 'Y', 'Z', 1 }; // wrong magic
        probes.push_back(std::move(p));
    }
    {
        std::vector<uint8_t> p = { 'T', 'E', 'L', 99 }; // bad container version
        probes.push_back(std::move(p));
    }
    {
        std::vector<uint8_t> p = { 'T', 'E', 'L', nst::CONTAINER_VERSION }; // nothing in container
        probes.push_back(std::move(p));
    }
    {
        std::vector<uint8_t> p;
        p.push_back('T');
        p.push_back('E');
        p.push_back('L');
        p.push_back(nst::CONTAINER_VERSION);
        uint32_t iana = nst::IANA_OCP_ID;
        uint32_t ptype = nst::PAYLOAD_TYPE_TIMESERIES_V1;
        uint16_t psz = 65000;
        for(int b = 0; b < 4; ++b)
            p.push_back(static_cast<uint8_t>(iana >> (8 * b)));
        for(int b = 0; b < 4; ++b)
            p.push_back(static_cast<uint8_t>(ptype >> (8 * b)));
        for(int b = 0; b < 2; ++b)
            p.push_back(static_cast<uint8_t>(psz >> (8 * b)));
        p.push_back(0xab);
        probes.push_back(std::move(p));
    }

    size_t sent = 0;
    for(const auto &payload : probes)
    {
        ssize_t n = sendto(fd, payload.data(), payload.size(), 0, reinterpret_cast<sockaddr *>(&addr), sizeof(addr));
        if(n < 0)
        {
            std::cerr << fmt::format("error: sendto: {}\n", strerror(errno));
            close(fd);
            std::exit(2);
        }
        ++sent;
    }
    close(fd);
    std::cout << fmt::format("nstigator_negative_probes_sent={}\n", sent);
}

/// Build scheme://host:port with the role and QUIC settings as URI query keys.
std::string endpoint_url(const app_config &cfg, std::string_view scheme)
{
    const auto host = cfg.host.find(':') != std::string::npos && cfg.host.front() != '[' ? fmt::format("[{}]", cfg.host) : cfg.host;
    std::vector<std::string> query;
    if(cfg.listen)
        query.emplace_back("listen");
    if(scheme == "quic")
    {
        if(cfg.quic_mode == "stream")
            query.emplace_back("mode=stream");
        // TLS file paths and names are query values, so they must be percent-encoded.
        for(const auto &[name, value] : {
                std::pair{ "ca",          &cfg.ca          },
                std::pair{ "cert",        &cfg.cert        },
                std::pair{ "key",         &cfg.key         },
                std::pair{ "server_name", &cfg.server_name }
        })
        {
            if(!value->empty())
                query.push_back(fmt::format("{}={}", name, nst::network::percent_encode(*value)));
        }
    }
    const std::string url = fmt::format("{}://{}:{}", scheme, host, cfg.port);
    return query.empty() ? url : fmt::format("{}?{}", url, fmt::join(query, "&"));
}

/// Create an active publisher with manual manifests unless --auto-send; connection readiness is checked by the initial manifest send.
nst::NstPtr make_nst(const app_config &cfg)
{
    nst::NstPtr z = nst::Nst::Create();
    if(!z)
        throw std::runtime_error("make_nst: Nst::Create() returned null");
    // Configure every publishing mode through one endpoint construction site.
    z->SetConfig(nst::ConfigKey::ENDPOINT_URL, endpoint_url(cfg, cfg.transport));
    z->SetConfig(nst::ConfigKey::ACTIVE, true);
    // A QUIC datagram must fit the negotiated MaxSendLength, so keep the transport's own limit there.
    if(cfg.transport != "quic" || cfg.quic_mode == "stream")
        z->SetConfig(nst::ConfigKey::TRANSPORT_PACKET_SIZE, 10240ULL);
    z->SetConfig(nst::ConfigKey::MANIFEST_AUTO_SEND, cfg.auto_send);
    if(cfg.auto_send)
    {
        z->SetConfig(nst::ConfigKey::MANIFEST_INTERVAL_MS, kAutoManifestIntervalMs);
        z->SetConfig(nst::ConfigKey::TELEMETRY_INTERVAL_MS, kAutoTelemetryIntervalMs);
        z->SetConfig(nst::ConfigKey::TELEMETRY_AUTO_SEND, true);
    }
    if(cfg.system_uuid)
        z->SetConfig(nst::ConfigKey::SYSTEM_UUID, cfg.system_uuid);
    return z;
}

/// Retry only ENOTCONN for up to five seconds while TCP connects and handshakes; propagate other send failures.
static void dispatch_initial_manifest(nst::Nst *publisher)
{
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while(true)
    {
        try
        {
            publisher->DispatchManifest();
            return;
        }
        catch(const std::system_error &error)
        {
            // Retry only startup readiness failures and preserve all other errors.
            if(error.code() != std::errc::not_connected || std::chrono::steady_clock::now() >= deadline)
                throw;
            std::this_thread::sleep_until(std::min(deadline, std::chrono::steady_clock::now() + std::chrono::milliseconds(10)));
        }
    }
}


/// Throw on a failed telemetry send so callers cannot report discarded readings as successful dispatches,
/// unless the caller tolerates failures, in which case report them.
static bool dispatch_telemetry(nst::Nst *publisher, bool tolerate_failure = false)
{
    // Reject dropped telemetry before counting a dispatch or reporting a successful run.
    if(publisher->Dispatch())
        return true;
    if(!tolerate_failure)
        throw std::runtime_error("telemetry dispatch failed");
    return false;
}


/// Send the manifest; with tolerate_failure, report a disconnected peer instead of throwing.
static bool dispatch_manifest(nst::Nst *publisher, bool tolerate_failure)
{
    if(!tolerate_failure)
    {
        publisher->DispatchManifest();
        return true;
    }
    try
    {
        publisher->DispatchManifest();
        return true;
    }
    catch(const std::system_error &)
    {
        return false;
    }
}


/// Pick the variant alternative that matches each precision so AddValue selects the right on-wire type.
nst::Reading::Precision make_value(nst::Nst::Precision p, uint32_t i)
{
    switch(p)
    {
    case nst::Nst::Precision::INT16:
        return static_cast<int16_t>(-1000 + static_cast<int>(i));
    case nst::Nst::Precision::UINT16:
        return static_cast<uint16_t>(3000 + i);
    case nst::Nst::Precision::INT32:
        return static_cast<int32_t>(-100000 + static_cast<int>(i));
    case nst::Nst::Precision::UINT32:
        return static_cast<uint32_t>(100000 + i);
    case nst::Nst::Precision::FLOAT32:
        return 1.5f + static_cast<float>(i);
    case nst::Nst::Precision::FLOAT64:
        return 200.1 + static_cast<double>(i);
    case nst::Nst::Precision::BYTE:
        return static_cast<uint8_t>(100 + i);
    case nst::Nst::Precision::BOOL:
        return (i % 2) == 0;
    case nst::Nst::Precision::INT64:
        return int64_t{ -5000000000 } + i;
    case nst::Nst::Precision::UINT64:
        return uint64_t{ 5000000000 } + i;
    default:
        return static_cast<int32_t>(0);
    }
}

/// Publish the typed correctness fixture and print expectations only after all dispatches succeed.
void run_correctness(const app_config &cfg)
{
    auto nst = make_nst(cfg);
    nst::Device *device = nst->AddDevice(nst::IANA_NVIDIA_ID, kDeviceSchemaId, kDeviceId);

    // One sensor per Nst::Precision type so the correctness scenario exercises every typed
    // InstanceReadings and SnapshotValue union end-to-end (Reading->AddValue and Snapshot->AddValue).
    struct PrecisionSensor
    {
        uint16_t sensor_id;
        nst::Nst::Precision precision;
        nst::PLDMSensorUnits unit;
        const char *model;
    };
    static constexpr std::array<PrecisionSensor, 10> sensors = {
        {
         { 1, nst::Nst::Precision::INT16, nst::PLDMSensorUnits::DegreesC, "Int16Probe" },
         { 2, nst::Nst::Precision::UINT16, nst::PLDMSensorUnits::RPM, "Uint16Probe" },
         { 3, nst::Nst::Precision::INT32, nst::PLDMSensorUnits::Volts, "Int32Probe" },
         { 4, nst::Nst::Precision::UINT32, nst::PLDMSensorUnits::Counts, "Uint32Probe" },
         { 5, nst::Nst::Precision::FLOAT32, nst::PLDMSensorUnits::Amps, "Float32Probe" },
         { 6, nst::Nst::Precision::FLOAT64, nst::PLDMSensorUnits::Watts, "Float64Probe" },
         { 7, nst::Nst::Precision::BYTE, nst::PLDMSensorUnits::Percentage, "ByteProbe" },
         { 8, nst::Nst::Precision::BOOL, nst::PLDMSensorUnits::None, "BoolProbe" },
         { 9, nst::Nst::Precision::INT64, nst::PLDMSensorUnits::Counts, "Int64Probe" },
         { 10, nst::Nst::Precision::UINT64, nst::PLDMSensorUnits::Counts, "Uint64Probe" },
         }
    };

    for(const auto &s : sensors)
    {
        nst::SensorInfo si;
        si.sensor_id = s.sensor_id;
        si.unit = s.unit;
        si.device_detail = nst::DeviceDetail{ "QA", "", "", s.model, "", "", "" };
        device->AddSensor(std::move(si));
    }

    dispatch_initial_manifest(nst.get());

    std::vector<nst::Reading *> readings;
    readings.reserve(sensors.size());
    for(const auto &s : sensors)
        readings.push_back(device->AcquireReading(s.sensor_id, s.precision));

    nst::Snapshot *snap = device->AcquireSnapshot();

    constexpr uint32_t kTimeseriesDispatchCount = 5;
    for(uint32_t i = 0; i < kTimeseriesDispatchCount; ++i)
    {
        for(size_t s = 0; s < sensors.size(); ++s)
        {
            readings[s]->AddValue(make_value(sensors[s].precision, i));
            snap->AddValue(sensors[s].sensor_id, make_value(sensors[s].precision, i));
        }
        dispatch_telemetry(nst.get());
    }

    device->ReleaseSnapshot(snap);

    // Window readings are valid for every precision except bool; exercise both a signed (INT16, index 0)
    // and an unsigned 16-bit (UINT16, index 1) window so the typed WindowReadings unions round-trip.
    nst::WindowReading wr{};
    wr.nsamples = 2;
    wr.min = 1.0;
    wr.max = 9.0;
    wr.average = 5.0;
    wr.start_ms = 1000;
    wr.end_ms = 2000;
    readings[0]->AddWindowReading(wr);
    readings[1]->AddWindowReading(wr);
    dispatch_telemetry(nst.get());

    for(auto *r : readings)
        device->ReleaseReading(r);

    const uint32_t raw_iana = 12345;
    const uint32_t raw_a = 2;
    const uint32_t raw_b = 3;
    std::string raw_a_data(256, 'A');
    std::string raw_b_data(128, 'B');
    auto pa = std::make_unique<uint8_t[]>(raw_a_data.size());
    auto pb = std::make_unique<uint8_t[]>(raw_b_data.size());
    memcpy(pa.get(), raw_a_data.data(), raw_a_data.size());
    memcpy(pb.get(), raw_b_data.data(), raw_b_data.size());
    nst->AddRawPayload(raw_iana, raw_b, pb.get(), static_cast<uint16_t>(raw_b_data.size()));
    nst->AddRawPayload(raw_iana, raw_a, pa.get(), static_cast<uint16_t>(raw_a_data.size()));
    dispatch_telemetry(nst.get());

    constexpr unsigned kSensors = 10;
    constexpr unsigned kManifestDg = 1;
    constexpr unsigned kTimeseriesDispatches = 5;
    constexpr unsigned kWindowDispatches = 1;
    constexpr unsigned kRawPayloadsInLastDispatch = 2;
    constexpr unsigned kRawDispatches = 1;
    const auto expected_total = static_cast<uint64_t>(kManifestDg + kTimeseriesDispatches + kWindowDispatches + kRawDispatches);

    std::cout << fmt::format("nstigator_correctness_sensors={}\n", kSensors);
    std::cout << fmt::format("nstigator_correctness_manifest_datagrams={}\n", kManifestDg);
    std::cout << fmt::format("nstigator_correctness_timeseries_dispatches={}\n", kTimeseriesDispatches);
    std::cout << fmt::format("nstigator_correctness_window_dispatches={}\n", kWindowDispatches);
    std::cout << fmt::format("nstigator_correctness_raw_payloads_in_last_dispatch={}\n", kRawPayloadsInLastDispatch);
    std::cout << fmt::format("nstigator_correctness_raw_dispatches={}\n", kRawDispatches);
    std::cout << fmt::format("nstigator_correctness_expected_total_datagrams={}\n", expected_total);
    std::cout << fmt::format("nstigator_expected_total_datagrams={}\n", expected_total);
    std::cout << "nstigator_correctness_done=1\n";
}

/// Register one power sensor and send its manifest; the returned device remains owned by the publisher.
nst::Device *setup_minimal_telemetry(nst::Nst *nst)
{
    const uint16_t sensor_id = 0x0001;
    nst::Device *device = nst->AddDevice(nst::IANA_NVIDIA_ID, kDeviceSchemaId, kDeviceId);

    nst::SensorInfo s1;
    s1.sensor_id = sensor_id;
    s1.unit = nst::PLDMSensorUnits::Watts;
    s1.device_detail = nst::DeviceDetail{ "QA", "", "", "Burst", "", "", "" };
    device->AddSensor(std::move(s1));
    dispatch_initial_manifest(nst);
    return device;
}

/// Send count samples with optional manifest refreshes; expectation counters count dispatches, not TCP containers.
void run_timed_burst(const app_config &cfg, uint64_t count, uint64_t manifest_every, bool print_latency, std::optional<unsigned> throughput_case_id)
{
    const uint16_t sensor_id = 0x0001;
    auto nst = make_nst(cfg);
    nst::Device *device = setup_minimal_telemetry(nst.get());
    nst::Reading *r = device->AcquireReading(sensor_id, nst::Nst::Precision::FLOAT64);

    uint64_t dispatches = 0;
    uint64_t failed_dispatches = 0;
    uint64_t mid_manifest_datagrams = 0;
    auto nextManifest = std::chrono::steady_clock::now() + TCP_MANIFEST_INTERVAL;
    // Absolute deadlines keep the requested rate: a relative sleep loses the kernel's timer slack on every wakeup.
    const bool paced = cfg.rate.has_value();
    const auto interval = std::chrono::duration_cast<std::chrono::steady_clock::duration>(std::chrono::duration<double>(paced ? 1.0 / static_cast<double>(*cfg.rate) : 0.0));
    auto nextDispatch = std::chrono::steady_clock::now();
    for(uint64_t i = 0; i < count; ++i)
    {
        // Refresh TCP metadata after reconnects even when no iteration cadence was requested; the worker refreshes it with --auto-send.
        const bool tcp_refresh = cfg.transport == "tcp" && !cfg.auto_send && std::chrono::steady_clock::now() >= nextManifest;
        if((manifest_every > 0 && i > 0 && (i % manifest_every == 0)) || tcp_refresh)
        {
            if(dispatch_manifest(nst.get(), cfg.continue_on_failure))
                ++mid_manifest_datagrams;
            nextManifest = std::chrono::steady_clock::now() + TCP_MANIFEST_INTERVAL;
        }
        r->AddValue(static_cast<double>(i));
        if(print_latency)
        {
            const auto send_ns = static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::system_clock::now().time_since_epoch()).count());
            std::cout << fmt::format("latency_send seq={} send_ns={}\n", i, send_ns);
            std::cout.flush();
        }
        if(!cfg.auto_send)
        {
            if(dispatch_telemetry(nst.get(), cfg.continue_on_failure))
                ++dispatches;
            else
                ++failed_dispatches;
        }
        if(paced)
        {
            nextDispatch = std::max(nextDispatch + interval, std::chrono::steady_clock::now() - PACE_MAX_CATCH_UP * interval);
            std::this_thread::sleep_until(nextDispatch);
        }
    }
    if(cfg.auto_send)
    {
        // The worker sends buffered telemetry within its interval; it does not flush at shutdown.
        std::this_thread::sleep_for(std::chrono::milliseconds(3 * kAutoTelemetryIntervalMs));
        device->ReleaseReading(r);
        std::cout << fmt::format("nstigator_auto_send_values={}\n", count);
        return;
    }
    device->ReleaseReading(r);

    constexpr uint64_t kLeadManifest = 1;
    const auto expected_total = kLeadManifest + mid_manifest_datagrams + dispatches;

    if(cfg.continue_on_failure)
        std::cout << fmt::format("nstigator_failed_dispatches={}\n", failed_dispatches);
    if(throughput_case_id.has_value())
        std::cout << fmt::format("nstigator_throughput_case={}\n", *throughput_case_id);
    std::cout << fmt::format("nstigator_throughput_kind={}\n", manifest_every > 0 ? "metadata" : "payload");
    std::cout << fmt::format("nstigator_metadata_datagrams={}\n", kLeadManifest + mid_manifest_datagrams);
    std::cout << fmt::format("nstigator_mid_manifest_datagrams={}\n", mid_manifest_datagrams);
    std::cout << fmt::format("nstigator_payload_dispatches={}\n", dispatches);
    std::cout << fmt::format("nstigator_expected_total_datagrams={}\n", expected_total);
}

void run_burst_or_loss(const app_config &cfg, bool print_latency)
{
    run_timed_burst(cfg, cfg.count, 0, print_latency, std::nullopt);
}

void run_throughput_case(const app_config &cfg, unsigned case_id)
{
    const auto spec = throughput_spec_for_case(case_id);
    if(!spec.has_value())
    {
        std::cerr << fmt::format("error: invalid throughput case {}\n", case_id);
        std::exit(1);
    }
    run_timed_burst(cfg, spec->count, spec->manifest_every, false, case_id);
}

/// Pace telemetry until the steady-clock deadline and report dispatch totals only if every send succeeds.
void run_soak(const app_config &cfg)
{
    const uint16_t sensor_id = 0x0001;
    auto nst = make_nst(cfg);
    nst::Device *device = setup_minimal_telemetry(nst.get());
    nst::Reading *r = device->AcquireReading(sensor_id, nst::Nst::Precision::FLOAT64);

    const auto interval = std::chrono::duration<double>(1.0 / static_cast<double>(cfg.rate.value_or(500)));
    const auto end = std::chrono::steady_clock::now() + std::chrono::seconds(cfg.soak_seconds);

    uint64_t dispatches = 0;
    uint64_t failed_dispatches = 0;
    uint64_t mid_manifest_datagrams = 0;
    uint64_t iter = 0;
    auto nextManifest = std::chrono::steady_clock::now() + TCP_MANIFEST_INTERVAL;
    while(std::chrono::steady_clock::now() < end)
    {
        const auto iter_start = std::chrono::steady_clock::now();
        // Refresh TCP metadata after reconnects even when no iteration cadence was requested.
        if((cfg.soak_manifest_every > 0 && iter > 0 && (iter % cfg.soak_manifest_every == 0)) || (cfg.transport == "tcp" && iter_start >= nextManifest))
        {
            if(dispatch_manifest(nst.get(), cfg.continue_on_failure))
                ++mid_manifest_datagrams;
            nextManifest = std::chrono::steady_clock::now() + TCP_MANIFEST_INTERVAL;
        }
        r->AddValue(static_cast<double>(iter & 0xffff));
        if(dispatch_telemetry(nst.get(), cfg.continue_on_failure))
            ++dispatches;
        else
            ++failed_dispatches;
        ++iter;
        const auto next = iter_start + std::chrono::duration_cast<std::chrono::steady_clock::duration>(interval);
        std::this_thread::sleep_until(next);
    }
    device->ReleaseReading(r);

    constexpr uint64_t kLeadManifest = 1;
    const uint64_t metadata_dgrams = kLeadManifest + mid_manifest_datagrams;
    const uint64_t expected_total = metadata_dgrams + dispatches;
    if(cfg.continue_on_failure)
        std::cout << fmt::format("nstigator_failed_dispatches={}\n", failed_dispatches);
    std::cout << fmt::format("nstigator_metadata_datagrams={}\n", metadata_dgrams);
    std::cout << fmt::format("nstigator_mid_manifest_datagrams={}\n", mid_manifest_datagrams);
    std::cout << fmt::format("nstigator_payload_dispatches={}\n", dispatches);
    std::cout << fmt::format("nstigator_expected_total_datagrams={}\n", expected_total);
}

/// Add one FLOAT64 sensor whose device detail names its device, so a receiver can tell devices apart.
void add_float64_sensor(nst::Device *device, int32_t sensor_id, const char *model)
{
    nst::SensorInfo info;
    info.sensor_id = sensor_id;
    info.unit = nst::PLDMSensorUnits::Watts;
    info.device_detail = nst::DeviceDetail{ "QA", "", "", model, "", "", "" };
    device->AddSensor(std::move(info));
}

/// Add one value to a new reading of a sensor; the caller releases the reading after dispatch.
nst::Reading *add_float64_value(nst::Device *device, int32_t sensor_id, double value)
{
    nst::Reading *reading = device->AcquireReading(sensor_id, nst::Nst::Precision::FLOAT64);
    reading->AddValue(value);
    return reading;
}

/// Exercise device identity: two devices sharing signed boundary sensor IDs, a composite manifest,
/// an interval reading, a partial manifest for a late sensor, and a manifest after RemoveDevice.
void run_devices(const app_config &cfg)
{
    static constexpr std::array<int32_t, 4> kSharedIds = { 0, -1, std::numeric_limits<int32_t>::min(), std::numeric_limits<int32_t>::max() };
    constexpr int32_t kIntervalSensor = 42;
    constexpr int32_t kLateSensor = 7;
    constexpr uint16_t kIntervalMs = 250;

    auto nst = make_nst(cfg);
    nst::Device *first = nst->AddDevice(nst::IANA_NVIDIA_ID, kDeviceSchemaId, 1);
    nst::Device *second = nst->AddDevice(nst::IANA_NVIDIA_ID, kDeviceSchemaId, 2);
    for(const int32_t id : kSharedIds)
    {
        add_float64_sensor(first, id, "DeviceOne");
        add_float64_sensor(second, id, "DeviceTwo");
    }
    add_float64_sensor(first, kIntervalSensor, "DeviceOne");
    dispatch_initial_manifest(nst.get());

    // Values identify the device: 10.5.. on the first device and 20.5.. on the second.
    std::vector<std::pair<nst::Device *, nst::Reading *>> readings;
    for(size_t k = 0; k < kSharedIds.size(); ++k)
    {
        readings.emplace_back(first, add_float64_value(first, kSharedIds[k], 10.5 + static_cast<double>(k)));
        readings.emplace_back(second, add_float64_value(second, kSharedIds[k], 20.5 + static_cast<double>(k)));
    }
    nst::Reading *interval = first->AcquireReading(kIntervalSensor, nst::Nst::Precision::FLOAT64, kIntervalMs);
    for(const double value : { 1.25, 2.25, 3.25 })
        interval->AddValue(value);
    readings.emplace_back(first, interval);
    dispatch_telemetry(nst.get());
    for(const auto &[device, reading] : readings)
        device->ReleaseReading(reading);

    // Announce a sensor added after the full manifest without resending the rest.
    add_float64_sensor(second, kLateSensor, "DeviceTwo");
    second->DispatchSensorManifest(&kLateSensor, 1);

    // After removal only the second device remains in the manifest and the telemetry.
    nst->RemoveDevice(first);
    nst->DispatchManifest();
    nst::Reading *late = add_float64_value(second, kLateSensor, 77.5);
    dispatch_telemetry(nst.get());
    second->ReleaseReading(late);

    std::cout << fmt::format("nstigator_devices_full_manifest_sensors={}\n", 2 * kSharedIds.size() + 1);
    std::cout << fmt::format("nstigator_devices_final_manifest_sensors={}\n", kSharedIds.size() + 1);
    std::cout << "nstigator_devices_manifest_payloads=3\n";
    std::cout << "nstigator_devices_timeseries_payloads=3\n";
    std::cout << "nstigator_devices_expected_total_payloads=6\n";
}

/// Print each knob request and accept positive limits.
nst::PowerKnobCallback print_knob(std::string_view kind)
{
    return [kind](const nst::DeviceLocator &device, float watts)
    {
        const bool valid = watts > 0.0F;
        std::cout << fmt::format("nstigator_actuation kind={} locator={:02x}:{} watts={:.1f} status={}\n", kind, fmt::join(device.uuid, ""), device.index, watts, valid ? "OK" : "INVALID_VALUE")
                  << std::flush;
        return valid ? nst::ActuationStatus::OK : nst::ActuationStatus::INVALID_VALUE;
    };
}

nst::DeviceLocator make_locator(uint8_t fill, uint32_t index)
{
    nst::DeviceLocator device{ {}, index };
    device.uuid.fill(fill);
    return device;
}

/// Announce a CPU knob (c0..c0:0) and two GPU knobs (a0..a0:0 and :1) on the actuation channel until
/// --seconds elapse or SIGINT/SIGTERM.
void run_actuation(const app_config &cfg)
{
    auto nst = nst::Nst::Create();
    nst::Device *device = nst->AddDevice(nst::IANA_NVIDIA_ID, kDeviceSchemaId, cfg.device_id);
    device->SetPowerKnobs(nst::KnobType::CPU_POWER, { make_locator(0xC0, 0) }, print_knob("CPU"));
    device->SetPowerKnobs(nst::KnobType::GPU_POWER, { make_locator(0xA0, 0), make_locator(0xA0, 1) }, print_knob("GPU"));
    std::signal(SIGINT, nstigator_on_signal);
    std::signal(SIGTERM, nstigator_on_signal);
    nst->SetConfig(nst::ConfigKey::ACTUATION_ENDPOINT_URL, endpoint_url(cfg, "tcp"));
    std::cout << fmt::format("nstigator_actuation_ready device_id={}\n", cfg.device_id) << std::flush;
    const auto end = std::chrono::steady_clock::now() + std::chrono::seconds(cfg.soak_seconds);
    while(!g_nstigator_stop.load(std::memory_order_relaxed) && std::chrono::steady_clock::now() < end)
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
}

/// Resolve one sensor through the schema database, announce it, and send one reading of its type.
void run_schema(const app_config &cfg)
{
    auto nst = make_nst(cfg);
    nst->SetSchemaDatabase(nst::SchemaDatabase::Load(cfg.schema_db));
    nst::Device *device = nst->AddDevice(nst::IANA_NVIDIA_ID, kHmcSchemaId, kDeviceId);
    const auto sensor = device->FindSensor(cfg.instance, cfg.sensor);
    if(!sensor)
        throw std::runtime_error(fmt::format("no active sensor '{}' at instance '{}'", cfg.sensor, cfg.instance));

    nst::SensorInfo info;
    info.sensor_id = sensor->sensor_id;
    info.unit = sensor->unit;
    info.device_detail = nst::DeviceDetail{ "QA", "", "", "SchemaProbe", "", "", "" };
    device->AddSensor(std::move(info));
    dispatch_initial_manifest(nst.get());

    nst::Reading *reading = device->AcquireReading(sensor->sensor_id, sensor->precision);
    reading->AddValue(make_value(sensor->precision, 0));
    dispatch_telemetry(nst.get());
    device->ReleaseReading(reading);

    std::cout << fmt::format("nstigator_schema_sensor_id=0x{:08x}\n", static_cast<uint32_t>(sensor->sensor_id));
    std::cout << fmt::format("nstigator_schema_precision={}\n", static_cast<int>(sensor->precision));
    std::cout << fmt::format("nstigator_schema_manifest_json_bytes={}\n", nst->GetSensorManifestJson().size());
}

} // namespace

int main(int argc, char *argv[])
{
    app_config cfg;
    if(!parse_args(argc, argv, cfg))
    {
        print_usage(argv[0]);
        return 1;
    }

    if(cfg.count == 0)
    {
        if(cfg.mode == "burst")
            cfg.count = 12000;
        else if(cfg.mode == "latency")
            cfg.count = 12000;
    }

    if(cfg.mode == "throughput" && (cfg.throughput_case < 1 || cfg.throughput_case > 6))
    {
        std::cerr << "error: throughput mode requires --case in 1..6\n";
        return 1;
    }

    try
    {
        if(cfg.mode == "correctness")
            run_correctness(cfg);
        else if(cfg.mode == "burst")
            run_burst_or_loss(cfg, false);
        else if(cfg.mode == "throughput")
            run_throughput_case(cfg, cfg.throughput_case);
        else if(cfg.mode == "negative")
            send_negative_probes(cfg.host, cfg.port);
        else if(cfg.mode == "latency")
            run_burst_or_loss(cfg, true);
        else if(cfg.mode == "soak")
            run_soak(cfg);
        else if(cfg.mode == "devices")
            run_devices(cfg);
        else if(cfg.mode == "actuation")
            run_actuation(cfg);
        else if(cfg.mode == "schema")
            run_schema(cfg);
        else
        {
            print_usage(argv[0]);
            return 1;
        }
    }
    catch(const std::exception &e)
    {
        std::cerr << fmt::format("error: {}\n", e.what());
        return 2;
    }
    return 0;
}
