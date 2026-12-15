// SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <csignal>
#include <cstdint>
#include <cstring>
#include <flatbuffers/flatbuffers.h>
#include <fmt/format.h>
#include <fmt/ranges.h>
#include <iostream>
#include <limits>
#include <mutex>
#include <sstream>
#include <string>
#include <string_view>
#include <vector>
#include "common/nst_statistics.h"
#include "network_transport.h"
#include "nst_defs.h"
#include "uri.h"
#include "v1/nst_generated.h"

// Require signal-safe atomic access when SIGINT is delivered to a transport worker.
static_assert(std::atomic<bool>::is_always_lock_free);
static std::atomic<bool> g_nstener_stop = false;

/// Request shutdown using only lock-free atomic access, including on worker threads.
static void nstener_on_sigint(int)
{
    g_nstener_stop.store(true, std::memory_order_relaxed);
}


namespace nst
{
namespace protocol = nst::schema::v1;

constexpr flatbuffers::uoffset_t kHexPreviewBytes = 32;
constexpr flatbuffers::uoffset_t kMaxValuesToPrint = 8;

using counters = Statistics;

/// Apply individual events and pre-counted reading totals to the shared statistics.
static void add_count(counters &counts, StatisticsCounter counter, uint64_t value = 1)
{
    counts.Add(counter, value);
}


struct output_options
{
    bool summary = false;
    bool print_timestamps = false;
};

struct AlignedPayloadView
{
    std::vector<uint64_t> storage;
    const uint8_t *data = nullptr;
    std::size_t size = 0;
};

/// Borrow aligned input, which must outlive decoding, or copy unaligned input into the returned view.
AlignedPayloadView MakeAlignedPayloadView(const uint8_t *payload, std::size_t payload_size)
{
    AlignedPayloadView view{};
    view.size = payload_size;

    if(!payload || payload_size == 0)
        return view;

    constexpr std::size_t required_alignment = alignof(uint64_t);
    if((reinterpret_cast<std::uintptr_t>(payload) % required_alignment) == 0)
    {
        view.data = payload;
        return view;
    }

    // Bound the copy for GCC object-size analysis; wire payload sizes are uint16_t.
    if(payload_size > std::numeric_limits<std::size_t>::max() / 2)
        return view;
    view.storage.resize((payload_size + sizeof(uint64_t) - 1) / sizeof(uint64_t));
    std::memcpy(view.storage.data(), payload, payload_size);
    view.data = reinterpret_cast<const uint8_t *>(view.storage.data());
    return view;
}

/// FlatBuffers verification accepts a union whose type is set but whose body is absent.
template<typename Type>
static bool missing_union_body(Type type, const void *body)
{
    return static_cast<int>(type) != 0 && body == nullptr;
}


static bool has_union_bodies(const protocol::Timeseries *ts)
{
    if(const auto *readings = ts->readings())
    {
        for(const auto *reading : *readings)
        {
            if(missing_union_body(reading->windows_type(), reading->windows()) || missing_union_body(reading->instances_type(), reading->instances()))
                return false;
        }
    }
    if(const auto *snapshots = ts->snapshots())
    {
        for(const auto *snapshot : *snapshots)
        {
            const auto *readings = snapshot->readings();
            if(!readings)
                continue;
            for(const auto *reading : *readings)
            {
                if(missing_union_body(reading->value_type(), reading->value()))
                    return false;
            }
        }
    }
    return true;
}


static bool has_union_bodies(const protocol::AggregateSystemReadings *aggregate)
{
    const auto *entries = aggregate->aggregate_readings();
    if(!entries)
        return true;
    for(const auto *entry : *entries)
    {
        if(missing_union_body(entry->value_type(), entry->value()))
            return false;
        if(const auto *timeseries = entry->value_as_Timeseries(); timeseries && !has_union_bodies(timeseries))
            return false;
        if(const auto *nested = entry->value_as_AggregateSystemReadings(); nested && !has_union_bodies(nested))
            return false;
    }
    return true;
}


static bool has_union_bodies(const protocol::SensorManifest *manifest)
{
    const auto *sensors = manifest->sensors();
    if(!sensors)
        return true;
    for(const auto *sensor : *sensors)
    {
        if(missing_union_body(sensor->unit_type(), sensor->unit()))
            return false;
    }
    return true;
}


/// Verify a FlatBuffer of type T inside an aligned view before rooting it.
/// Return nullptr for empty or invalid input, including a union type without its body; a valid root borrows the view's storage.
template<typename T>
const T *VerifiedRoot(const AlignedPayloadView &view)
{
    if(view.data == nullptr || view.size == 0)
        return nullptr;
    flatbuffers::Verifier verifier(view.data, view.size);
    if(!verifier.VerifyBuffer<T>(nullptr))
        return nullptr;
    const auto *root = flatbuffers::GetRoot<T>(view.data);
    return has_union_bodies(root) ? root : nullptr;
}

const protocol::Timeseries *verified_timeseries(const AlignedPayloadView &view)
{
    return VerifiedRoot<protocol::Timeseries>(view);
}

void handle_payload(uint32_t iana_id, uint32_t payload_type_id, const uint8_t *payload, uint16_t payload_size, counters &c, const output_options &out, uint64_t recv_mono_ns);
void run_receiver(const std::string &uri, const output_options &out, counters &counts, bool connect);
void print_summary(const counters &counts);

}

int main(int argc, char *argv[])
{
    uint16_t port = 9091;
    std::string bind_host = "0.0.0.0";
    std::string transport = "udp";
#ifndef NST_DISABLE_QUIC
    std::string certificate;
    std::string private_key;
    std::string client_ca;
    std::string quic_mode = "datagram";
    bool quic_mode_given = false;
    std::string server_name;
#endif
    bool connect = false;
    nst::output_options out{};

    auto usage = [&]
    {
        std::stringstream ss;
        ss << "Usage:" << std::string(argv[0]) << " [options]" << std::endl
           << "Options:" << std::endl
           << "  --port | -p <port>          Bind to port (default: 9091)" << std::endl
           << "  --host | -b <bind_address>  Bind to address (default: 0.0.0.0)" << std::endl
#ifndef NST_DISABLE_QUIC
           << "  --transport <udp|tcp|quic>  Transport protocol (default: udp)" << std::endl
           << "  --connect                   tcp or quic: connect to a listening publisher at --host and --port" << std::endl
           << "  --cert <file>               PEM certificate (required to listen with quic)" << std::endl
           << "  --key <file>                PEM private key (required to listen with quic)" << std::endl
           << "  --ca <file>                 CA file; listening: require a QUIC client certificate, connecting: verify the server" << std::endl
           << "  --server-name <name>        quic --connect: TLS server name (default: the host)" << std::endl
           << "  --quic-mode <mode>          datagram or stream (default: datagram)" << std::endl
#else
           << "  --transport <udp|tcp>       Transport protocol (default: udp)" << std::endl
           << "  --connect                   tcp: connect to a listening publisher at --host and --port" << std::endl
#endif
           << "  --summary | -q              Suppress per-payload decode output (counters still updated)" << std::endl
           << "  --print-timestamps | -t     With timeseries, emit latency_recv lines" << std::endl
           << "  --help | -h                  Show this help message" << std::endl;
        return ss.str();
    };

    for(int i = 1; i < argc;)
    {
        std::string_view arg = argv[i];
        if(arg == "--port" || arg == "-p")
        {
            if(i + 1 >= argc)
            {
                std::cerr << "error: missing value for --port\n";
                std::cerr << usage();
                return 1;
            }
            unsigned long port_val;
            try
            {
                const std::string port_str(argv[i + 1]);
                std::size_t pos = 0;
                port_val = std::stoul(port_str, &pos);
                if(pos != port_str.size())
                {
                    throw std::invalid_argument("trailing characters after number");
                }
            }
            catch(const std::exception &e)
            {
                std::cerr << fmt::format("error: invalid port value '{}': {}\n", argv[i + 1], e.what());
                return 1;
            }
            if(port_val > 65535 || port_val < 1024)
            {
                std::cerr << "error: port must be between 1024 and 65535\n";
                return 1;
            }
            port = static_cast<uint16_t>(port_val);
            i += 2;
        }
        else if(arg == "--host" || arg == "-b")
        {
            if(i + 1 >= argc)
            {
                std::cerr << "error: missing value for --host\n";
                std::cerr << usage();
                return 1;
            }
            bind_host = argv[i + 1];
            i += 2;
        }
        else if(arg == "--transport")
        {
            // Require a supported transport before binding.
            if(i + 1 >= argc)
            {
                std::cerr << "error: missing value for --transport\n";
                return 1;
            }
            transport = argv[i + 1];
#ifndef NST_DISABLE_QUIC
            if(transport != "udp" && transport != "tcp" && transport != "quic")
            {
                std::cerr << fmt::format("error: unknown transport '{}' (expected udp, tcp, or quic)\n", transport);
                return 1;
            }
#else
            if(transport != "udp" && transport != "tcp")
            {
                std::cerr << fmt::format("error: unknown transport '{}' (expected udp or tcp)\n", transport);
                return 1;
            }
#endif
            i += 2;
        }
#ifndef NST_DISABLE_QUIC
        else if(arg == "--cert" || arg == "--key" || arg == "--ca" || arg == "--quic-mode" || arg == "--server-name")
        {
            if(i + 1 >= argc)
            {
                std::cerr << fmt::format("error: missing value for {}\n", arg);
                return 1;
            }
            const std::string value = argv[i + 1];
            if(arg == "--cert")
                certificate = value;
            else if(arg == "--key")
                private_key = value;
            else if(arg == "--ca")
                client_ca = value;
            else if(arg == "--server-name")
                server_name = value;
            else
            {
                quic_mode = value;
                quic_mode_given = true;
            }
            i += 2;
        }
#endif
        else if(arg == "--connect")
        {
            connect = true;
            ++i;
        }
        else if(arg == "--summary" || arg == "-q")
        {
            out.summary = true;
            ++i;
        }
        else if(arg == "--print-timestamps" || arg == "-t")
        {
            out.print_timestamps = true;
            ++i;
        }
        else if(arg == "--help" || arg == "-h")
        {
            std::cout << usage();
            return 0;
        }
        else
        {
            std::cerr << fmt::format("error: unknown option {}\n", arg);
            std::cerr << usage();
            return 1;
        }
    }

    if(connect && transport == "udp")
    {
        std::cerr << "error: --connect requires --transport tcp or quic\n";
        return 1;
    }
#ifndef NST_DISABLE_QUIC
    const bool quic_material = !certificate.empty() || !private_key.empty() || !client_ca.empty() || !server_name.empty() || quic_mode_given;
    if(transport == "quic")
    {
        // A listener needs a server certificate; a connecting client's certificate is optional (mutual TLS).
        if((!connect && (certificate.empty() || private_key.empty())) || certificate.empty() != private_key.empty())
        {
            std::cerr << "error: quic requires --cert and --key, which are optional together with --connect\n";
            return 1;
        }
        if(!connect && !server_name.empty())
        {
            std::cerr << "error: --server-name requires --connect\n";
            return 1;
        }
        if(quic_mode != "datagram" && quic_mode != "stream")
        {
            std::cerr << fmt::format("error: unknown QUIC mode '{}' (expected datagram or stream)\n", quic_mode);
            return 1;
        }
    }
    else if(quic_material)
    {
        std::cerr << "error: --cert, --key, --ca, --server-name, and --quic-mode require --transport quic\n";
        return 1;
    }
#endif

    nst::counters counts;
    try
    {
        // Bracket IPv6 literals when constructing the URI.
        const std::string host = bind_host.find(':') != std::string::npos && bind_host.front() != '[' ? "[" + bind_host + "]" : bind_host;
        std::vector<std::string> query;
        if(!connect)
            query.emplace_back("listen");
        // Collect concurrent TCP producers without inheriting the publisher's single-collector policy.
        if(transport == "tcp" && !connect)
            query.insert(query.end(), { "max_clients=256", "when_full=reject" });
#ifndef NST_DISABLE_QUIC
        if(transport == "quic")
        {
            // TLS file paths and names are query values, so they must be percent-encoded.
            for(const auto &[name, value] : {
                    std::pair{ "cert",        &certificate },
                    std::pair{ "key",         &private_key },
                    std::pair{ "ca",          &client_ca   },
                    std::pair{ "server_name", &server_name }
            })
            {
                if(!value->empty())
                    query.push_back(fmt::format("{}={}", name, nst::network::percent_encode(*value)));
            }
            if(quic_mode == "stream")
                query.emplace_back("mode=stream");
        }
#endif
        const std::string uri = fmt::format("{}://{}:{}", transport, host, port);
        nst::run_receiver(query.empty() ? uri : fmt::format("{}?{}", uri, fmt::join(query, "&")), out, counts, connect);
    }
    catch(const std::exception &error)
    {
        std::cerr << fmt::format("error: {}\n", error.what());
        nst::print_summary(counts);
        return 1;
    }
    nst::print_summary(counts);
    return 0;
}

namespace nst
{

/// Run a listening or connecting transport until SIGINT or worker failure; join callbacks before returning or rethrowing.
void run_receiver(const std::string &uri, const output_options &out, counters &counts, bool connect)
{
    // Keep worker failures synchronized with the main thread's shutdown wait.
    std::mutex failureMutex;
    std::condition_variable failureReady;
    std::exception_ptr failure;
    std::mutex outputMutex;
    NetworkHandlers handlers;
    handlers.log = [&](const std::string &message)
    {
        if(!out.summary)
        {
            std::scoped_lock lock(outputMutex);
            std::cout << fmt::format("transport: {}\n", message);
        }
    };
    handlers.receive = [&](const NetworkPeer &, uint32_t ianaId, uint32_t payloadTypeId, const uint8_t *data, uint16_t size)
    {
        // Timestamp arrival before another socket's decode output can delay this callback.
        const auto receiveNs = static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::system_clock::now().time_since_epoch()).count());
        // Keep each payload's output together across UDP socket workers.
        std::scoped_lock lock(outputMutex);
        handle_payload(ianaId, payloadTypeId, data, size, counts, out, receiveNs);
        // Flush so a pipe sees each payload before the process exits.
        std::cout.flush();
    };
    handlers.failure = [&](std::exception_ptr error)
    {
        // Preserve the first terminal worker error and wake the shutdown wait.
        std::scoped_lock lock(failureMutex);
        if(!failure)
            failure = error;
        failureReady.notify_one();
    };

    // Bind statistics before starting workers, and keep their owner alive through Join.
    auto transport = NetworkTransport::Create(uri, std::move(handlers));
    transport->SetStatistics(counts);
    g_nstener_stop.store(false, std::memory_order_relaxed);
    std::signal(SIGINT, nstener_on_sigint);
    transport->Start();
    {
        // Keep the startup message together with concurrent receive output.
        std::scoped_lock lock(outputMutex);
        std::cout << fmt::format("nstener {} {}\n--Press Ctrl-C to stop--\n", connect ? "connecting to" : "listening on", uri);
        std::cout.flush();
    }
    {
        // Poll the signal-safe flag while worker errors wake this wait immediately.
        std::unique_lock lock(failureMutex);
        while(!g_nstener_stop.load(std::memory_order_relaxed) && !failure)
            failureReady.wait_for(lock, std::chrono::milliseconds(100));
    }
    // Drain callbacks before reporting errors or reading final statistics.
    transport->Stop();
    transport->Join();
    if(failure)
        std::rethrow_exception(failure);
}


/// Print final framing and payload totals after the transport's workers have joined.
void print_summary(const counters &counts)
{
    // Include transport framing totals separately from decoded payload totals.
    std::cout << "\nsummary:\n";
    std::cout << fmt::format("  total datagrams:\t{}\n", counts.Get(NST_STATISTICS_TOTAL_DATAGRAMS));
    std::cout << fmt::format("  invalid datagrams:\t{}\n", counts.Get(NST_STATISTICS_INVALID_DATAGRAMS));
    std::cout << fmt::format("  total payloads:\t{}\n", counts.Get(NST_STATISTICS_TOTAL_PAYLOADS));
    std::cout << fmt::format("  invalid payloads:\t{}\n", counts.Get(NST_STATISTICS_INVALID_PAYLOADS));
    std::cout << fmt::format("  sensor payloads:\t{}\n", counts.Get(NST_STATISTICS_SENSOR_PAYLOADS));
    std::cout << fmt::format("  timeseries payloads:\t{}\n", counts.Get(NST_STATISTICS_TIMESERIES_PAYLOADS));
    std::cout << fmt::format("  aggregate payloads:\t{}\n", counts.Get(NST_STATISTICS_AGGREGATE_PAYLOADS));
    std::cout << fmt::format("    window reading:\t{}\n", counts.Get(NST_STATISTICS_WINDOW_READING));
    std::cout << fmt::format("    instance reading:\t{}\n", counts.Get(NST_STATISTICS_INSTANCE_READING));
    std::cout << fmt::format("    snapshot:\t\t{}\n", counts.Get(NST_STATISTICS_SNAPSHOT));
    std::cout << fmt::format("  raw payloads:\t\t{}\n", counts.Get(NST_STATISTICS_RAW_PAYLOADS));
    std::cout.flush();
}


std::string format_sensor_id(int32_t sid)
{
    return fmt::format("0x{:08x}", static_cast<uint32_t>(sid));
}

/// Print a DeviceURN as its 16 little-endian wire bytes in hex, as actuate prints device URNs.
std::string format_device_urn(const protocol::DeviceURN *urn)
{
    if(!urn)
        return "(none)";
    std::array<uint8_t, sizeof(protocol::DeviceURN)> bytes{};
    std::memcpy(bytes.data(), urn, bytes.size());
    return fmt::format("{:02x}", fmt::join(bytes, ""));
}

std::string hex_preview(const uint8_t *p, size_t n)
{
    flatbuffers::uoffset_t m = std::min(static_cast<flatbuffers::uoffset_t>(n), kHexPreviewBytes);
    std::string s = "0x";
    for(flatbuffers::uoffset_t i = 0; i < m; ++i)
        s += fmt::format("{:02x}", p[i]);
    if(n > m)
        s += "...";
    return s;
}

template<typename ArrayT>
void print_window_array(const ArrayT *a, const char *type_label)
{
    const auto *items = a ? a->items() : nullptr;
    if(!items || items->size() == 0)
    {
        std::cout << "    window: (none)\n";
        return;
    }
    std::cout << fmt::format("    window ({}): {} entries\n", type_label, items->size());
    for(flatbuffers::uoffset_t i = 0; i < items->size(); ++i)
    {
        const auto *wr = items->Get(i);
        if(!wr)
            continue;
        std::cout << fmt::format("      [{}] start_ms={} end_ms={} nsamples={} min={} max={} avg={}\n", i, wr->start_ms(), wr->end_ms(), wr->nsamples(), +wr->min(), +wr->max(), wr->average());
    }
}

void print_window_summary(const nst::protocol::Reading *r)
{
    using namespace nst::protocol;
    switch(r->windows_type())
    {
    case WindowReadings_NONE:
        std::cout << "    window: (none)\n";
        return;
    case WindowReadings_WindowReadingsArrayInt16:
        print_window_array(r->windows_as_WindowReadingsArrayInt16(), "int16");
        return;
    case WindowReadings_WindowReadingsArrayUint16:
        print_window_array(r->windows_as_WindowReadingsArrayUint16(), "uint16");
        return;
    case WindowReadings_WindowReadingsArrayInt32:
        print_window_array(r->windows_as_WindowReadingsArrayInt32(), "int32");
        return;
    case WindowReadings_WindowReadingsArrayUint32:
        print_window_array(r->windows_as_WindowReadingsArrayUint32(), "uint32");
        return;
    case WindowReadings_WindowReadingsArrayInt64:
        print_window_array(r->windows_as_WindowReadingsArrayInt64(), "int64");
        return;
    case WindowReadings_WindowReadingsArrayUint64:
        print_window_array(r->windows_as_WindowReadingsArrayUint64(), "uint64");
        return;
    case WindowReadings_WindowReadingsArrayFloat32:
        print_window_array(r->windows_as_WindowReadingsArrayFloat32(), "float32");
        return;
    case WindowReadings_WindowReadingsArrayFloat64:
        print_window_array(r->windows_as_WindowReadingsArrayFloat64(), "float64");
        return;
    case WindowReadings_WindowReadingsArrayByte:
        print_window_array(r->windows_as_WindowReadingsArrayByte(), "byte");
        return;
    }
}

template<typename T>
size_t count_instance_values(const T *a)
{
    if(!a || !a->items())
        return 0;
    size_t n = 0;
    for(flatbuffers::uoffset_t i = 0; i < a->items()->size(); ++i)
    {
        const auto *ir = a->items()->Get(i);
        if(ir && ir->values())
            n += ir->values()->size();
    }
    return n;
}

size_t count_instance_values(const nst::protocol::Reading *r)
{
    using namespace nst::protocol;
    switch(r->instances_type())
    {
    case InstanceReadings_NONE:
        return 0;
    case InstanceReadings_InstanceReadingsArrayInt16:
        return count_instance_values(r->instances_as_InstanceReadingsArrayInt16());
    case InstanceReadings_InstanceReadingsArrayUint16:
        return count_instance_values(r->instances_as_InstanceReadingsArrayUint16());
    case InstanceReadings_InstanceReadingsArrayInt32:
        return count_instance_values(r->instances_as_InstanceReadingsArrayInt32());
    case InstanceReadings_InstanceReadingsArrayUint32:
        return count_instance_values(r->instances_as_InstanceReadingsArrayUint32());
    case InstanceReadings_InstanceReadingsArrayInt64:
        return count_instance_values(r->instances_as_InstanceReadingsArrayInt64());
    case InstanceReadings_InstanceReadingsArrayUint64:
        return count_instance_values(r->instances_as_InstanceReadingsArrayUint64());
    case InstanceReadings_InstanceReadingsArrayFloat32:
        return count_instance_values(r->instances_as_InstanceReadingsArrayFloat32());
    case InstanceReadings_InstanceReadingsArrayFloat64:
        return count_instance_values(r->instances_as_InstanceReadingsArrayFloat64());
    case InstanceReadings_InstanceReadingsArrayByte:
        return count_instance_values(r->instances_as_InstanceReadingsArrayByte());
    case InstanceReadings_InstanceReadingsArrayBool:
        return count_instance_values(r->instances_as_InstanceReadingsArrayBool());
    }
    return 0;
}

template<typename ArrayT>
void print_instance_array_summary(const ArrayT *a, const char *value_type_label)
{
    if(!a || !a->items() || a->items()->size() == 0)
        return;
    const auto *ir = a->items()->Get(0);
    if(!ir || !ir->values() || ir->values()->size() == 0)
        return;
    flatbuffers::uoffset_t lim = std::min(ir->values()->size(), kMaxValuesToPrint);
    std::cout << fmt::format("    first_instance_values({}): ", value_type_label);
    for(flatbuffers::uoffset_t i = 0; i < lim; ++i)
    {
        if(i)
            std::cout << ", ";
        // unary + promotes byte/bool to an integer so they print as numbers
        std::cout << +ir->values()->Get(i);
    }
    if(ir->values()->size() > lim)
        std::cout << ", ...";
    std::cout << '\n';
    if(ir->interval_ms() != 0)
        std::cout << fmt::format("    first_instance_interval_ms: {}\n", ir->interval_ms());
}

void print_instance_summary(const nst::protocol::Reading *r)
{
    using namespace nst::protocol;
    const char *type_name = EnumNameInstanceReadings(r->instances_type());
    if(!type_name || !type_name[0])
        type_name = "(unknown)";
    std::cout << fmt::format("    instance_type: {} ({})\n", static_cast<int>(r->instances_type()), type_name);
    std::cout << fmt::format("    instance_value_count: {}\n", count_instance_values(r));

    switch(r->instances_type())
    {
    case InstanceReadings_NONE:
        break;
    case InstanceReadings_InstanceReadingsArrayInt16:
        print_instance_array_summary(r->instances_as_InstanceReadingsArrayInt16(), "int16");
        break;
    case InstanceReadings_InstanceReadingsArrayUint16:
        print_instance_array_summary(r->instances_as_InstanceReadingsArrayUint16(), "uint16");
        break;
    case InstanceReadings_InstanceReadingsArrayInt32:
        print_instance_array_summary(r->instances_as_InstanceReadingsArrayInt32(), "int32");
        break;
    case InstanceReadings_InstanceReadingsArrayUint32:
        print_instance_array_summary(r->instances_as_InstanceReadingsArrayUint32(), "uint32");
        break;
    case InstanceReadings_InstanceReadingsArrayInt64:
        print_instance_array_summary(r->instances_as_InstanceReadingsArrayInt64(), "int64");
        break;
    case InstanceReadings_InstanceReadingsArrayUint64:
        print_instance_array_summary(r->instances_as_InstanceReadingsArrayUint64(), "uint64");
        break;
    case InstanceReadings_InstanceReadingsArrayFloat32:
        print_instance_array_summary(r->instances_as_InstanceReadingsArrayFloat32(), "float32");
        break;
    case InstanceReadings_InstanceReadingsArrayFloat64:
        print_instance_array_summary(r->instances_as_InstanceReadingsArrayFloat64(), "float64");
        break;
    case InstanceReadings_InstanceReadingsArrayByte:
        print_instance_array_summary(r->instances_as_InstanceReadingsArrayByte(), "byte");
        break;
    case InstanceReadings_InstanceReadingsArrayBool:
        print_instance_array_summary(r->instances_as_InstanceReadingsArrayBool(), "bool");
        break;
    }
}

bool timeseries_first_float64(const protocol::Timeseries *ts, double *out_val)
{
    if(!ts)
        return false;
    const auto *readings = ts->readings();
    if(!readings || readings->size() == 0)
        return false;
    const auto *r = readings->Get(0);
    if(!r)
        return false;
    const auto *a64 = r->instances_as_InstanceReadingsArrayFloat64();
    if(!a64 || !a64->items() || a64->items()->size() == 0)
        return false;
    const auto *ir = a64->items()->Get(0);
    if(!ir || !ir->values() || ir->values()->size() == 0)
        return false;
    *out_val = ir->values()->Get(0);
    return true;
}

std::string format_snapshot_value(const nst::protocol::SnapshotReading *sr)
{
    using namespace nst::protocol;
    switch(sr->value_type())
    {
    case SnapshotValue_NONE:
        return "(none)";
    case SnapshotValue_SnapshotValueInt16:
        return fmt::format("int16:{}", sr->value_as_SnapshotValueInt16()->value());
    case SnapshotValue_SnapshotValueUint16:
        return fmt::format("uint16:{}", sr->value_as_SnapshotValueUint16()->value());
    case SnapshotValue_SnapshotValueInt32:
        return fmt::format("int32:{}", sr->value_as_SnapshotValueInt32()->value());
    case SnapshotValue_SnapshotValueUint32:
        return fmt::format("uint32:{}", sr->value_as_SnapshotValueUint32()->value());
    case SnapshotValue_SnapshotValueInt64:
        return fmt::format("int64:{}", sr->value_as_SnapshotValueInt64()->value());
    case SnapshotValue_SnapshotValueUint64:
        return fmt::format("uint64:{}", sr->value_as_SnapshotValueUint64()->value());
    case SnapshotValue_SnapshotValueFloat32:
        return fmt::format("float32:{}", sr->value_as_SnapshotValueFloat32()->value());
    case SnapshotValue_SnapshotValueFloat64:
        return fmt::format("float64:{}", sr->value_as_SnapshotValueFloat64()->value());
    case SnapshotValue_SnapshotValueByte:
        return fmt::format("byte:{}", +sr->value_as_SnapshotValueByte()->value());
    case SnapshotValue_SnapshotValueBool:
        return fmt::format("bool:{}", sr->value_as_SnapshotValueBool()->value());
    }
    return "(unknown)";
}

/// Count every entry in a verified typed window vector, including repeated references.
template<typename ArrayT>
static uint64_t count_window_readings(const ArrayT *array)
{
    return array && array->items() ? array->items()->size() : 0;
}


/// Select the window vector using the schema's verified union discriminator.
static uint64_t count_window_readings(const protocol::Reading *reading)
{
    using namespace protocol;
    switch(reading->windows_type())
    {
    case WindowReadings_NONE:
        return 0;
    case WindowReadings_WindowReadingsArrayInt16:
        return count_window_readings(reading->windows_as_WindowReadingsArrayInt16());
    case WindowReadings_WindowReadingsArrayUint16:
        return count_window_readings(reading->windows_as_WindowReadingsArrayUint16());
    case WindowReadings_WindowReadingsArrayInt32:
        return count_window_readings(reading->windows_as_WindowReadingsArrayInt32());
    case WindowReadings_WindowReadingsArrayUint32:
        return count_window_readings(reading->windows_as_WindowReadingsArrayUint32());
    case WindowReadings_WindowReadingsArrayInt64:
        return count_window_readings(reading->windows_as_WindowReadingsArrayInt64());
    case WindowReadings_WindowReadingsArrayUint64:
        return count_window_readings(reading->windows_as_WindowReadingsArrayUint64());
    case WindowReadings_WindowReadingsArrayFloat32:
        return count_window_readings(reading->windows_as_WindowReadingsArrayFloat32());
    case WindowReadings_WindowReadingsArrayFloat64:
        return count_window_readings(reading->windows_as_WindowReadingsArrayFloat64());
    case WindowReadings_WindowReadingsArrayByte:
        return count_window_readings(reading->windows_as_WindowReadingsArrayByte());
    }
    return 0;
}


/// Count individual windows and timeseries containing instance or snapshot vectors in a verified root.
void count_timeseries_types(const protocol::Timeseries *ts, counters &c)
{
    if(!ts)
        return;
    const auto *readings = ts->readings();
    // count the reading types in this payload, if any
    if(readings)
    {
        uint64_t windowCount = 0;
        bool saw_instance = false;
        for(flatbuffers::uoffset_t i = 0; i < readings->size(); ++i)
        {
            const auto *r = readings->Get(i);
            if(!r)
                continue;
            windowCount += count_window_readings(r);
            if(r->instances())
                saw_instance = true;
        }
        // Add individual window records while retaining per-timeseries instance totals.
        if(windowCount != 0)
            add_count(c, NST_STATISTICS_WINDOW_READING, windowCount);
        if(saw_instance)
            add_count(c, NST_STATISTICS_INSTANCE_READING);
    }
    const auto *snapshots = ts->snapshots();
    // count the snapshot types in this payload, if any
    if(snapshots)
        add_count(c, NST_STATISTICS_SNAPSHOT);
}

void print_snapshots(const nst::protocol::Timeseries *ts)
{
    const auto *snapshots = ts->snapshots();
    if(!snapshots || snapshots->size() == 0)
    {
        std::cout << "  Snapshots: 0 snapshot(s)\n";
        return;
    }
    size_t total_readings = 0;
    for(flatbuffers::uoffset_t si = 0; si < snapshots->size(); ++si)
    {
        const auto *snap = snapshots->Get(si);
        if(snap && snap->readings())
            total_readings += snap->readings()->size();
    }
    std::cout << fmt::format("  Snapshots: {} snapshot(s), {} reading(s) total\n", snapshots->size(), total_readings);
    for(flatbuffers::uoffset_t si = 0; si < snapshots->size(); ++si)
    {
        const auto *snap = snapshots->Get(si);
        if(!snap)
            continue;
        const auto *readings = snap->readings();
        std::cout << fmt::format("  Snapshot [{}] timestamp_ms={} reading(s)={}\n", si, snap->timestamp_ms(), readings ? readings->size() : 0);
        if(!readings)
            continue;
        for(flatbuffers::uoffset_t i = 0; i < readings->size(); ++i)
        {
            const auto *sr = readings->Get(i);
            if(!sr)
                continue;
            std::cout << fmt::format("    [{}] sensor_id={} value={}\n", i, format_sensor_id(sr->sensor_id()), format_snapshot_value(sr));
        }
    }
}

void print_timeseries(const protocol::Timeseries *ts)
{
    if(!ts)
    {
        std::cout << "  FlatBuffer verify failed (Timeseries)\n";
        return;
    }
    const auto *readings = ts->readings();
    if(!readings)
    {
        std::cout << "  Timeseries: readings=null\n";
        return;
    }
    std::cout << fmt::format("  Timeseries: {} reading(s) device_urn={}\n", readings->size(), format_device_urn(ts->device_uuidv8()));
    for(flatbuffers::uoffset_t ri = 0; ri < readings->size(); ++ri)
    {
        const auto *r = readings->Get(ri);
        if(!r)
            continue;
        std::cout << fmt::format("  Reading [{}] sensor_id={}\n", ri, format_sensor_id(r->sensor_id()));
        print_window_summary(r);
        print_instance_summary(r);
    }
    print_snapshots(ts);
}

void print_sensor_manifest(const uint8_t *payload, size_t payload_size)
{
    using namespace nst::protocol;
    const auto aligned = MakeAlignedPayloadView(payload, payload_size);
    const auto *man = VerifiedRoot<nst::protocol::SensorManifest>(aligned);
    if(!man)
    {
        std::cout << "  FlatBuffer verify failed (SensorManifest)\n";
        return;
    }
    const auto *sensors = man->sensors();
    if(!sensors)
    {
        std::cout << "  SensorManifest: sensors=null\n";
        return;
    }
    std::cout << fmt::format("  SensorManifest: {} sensor(s)\n", sensors->size());
    for(flatbuffers::uoffset_t si = 0; si < sensors->size(); ++si)
    {
        const auto *s = sensors->Get(si);
        if(!s)
            continue;
        std::cout << fmt::format("  Sensor [{}] sensor_id={} device_urn={}\n", si, format_sensor_id(s->sensor_id()), format_device_urn(s->device_uuidv8()));
        switch(s->unit_type())
        {
        default:
            std::cout << "    unit: (unknown)\n";
            break;
        case Unit_NONE:
            std::cout << "    unit: (none)\n";
            break;
        case Unit_PLDMUnit:
        {
            auto u = s->unit_as_PLDMUnit()->unit();
            const char *name = EnumNamePLDMSensorUnits(u);
            std::cout << fmt::format("    unit: PLDM {} ({})\n", static_cast<int>(u), (name && name[0]) ? name : "(unknown)");
            break;
        }
        case Unit_GPUMgmtUnit:
        {
            auto u = s->unit_as_GPUMgmtUnit()->unit();
            const char *name = EnumNameGPUMgmtUnits(u);
            std::cout << fmt::format("    unit: GPUMgmt {} ({})\n", static_cast<int>(u), (name && name[0]) ? name : "(unknown)");
            break;
        }
        }
        if(const auto *dd = s->device_detail(); dd)
        {
            auto safe = [](const flatbuffers::String *fs) { return fs ? fs->str() : std::string(); };
            std::cout << fmt::format("    device_detail: type={} id={} manufacturer={} model_name={} model_version={} serial={} hw_revision={}\n", safe(dd->type()), safe(dd->id()),
                safe(dd->manufacturer()), safe(dd->model_name()), safe(dd->model_version()), safe(dd->serial_number()), safe(dd->hw_revision()));
        }
        else
            std::cout << "    device_detail: (null)\n";
        const auto *rf = s->redfish_metadata();
        if(rf && rf->path())
            std::cout << fmt::format("    redfish path: {}\n", rf->path()->str());
    }
}

/// Decode one verified timeseries leaf, preserving the enclosing payload's arrival timestamp.
void handle_timeseries(const protocol::Timeseries *ts, counters &c, const output_options &out, uint64_t recv_mono_ns)
{
    // Count each verified timeseries once, whether standalone or an aggregate leaf.
    add_count(c, NST_STATISTICS_TIMESERIES_PAYLOADS);
    if(out.print_timestamps)
    {
        double seq_val = 0;
        if(timeseries_first_float64(ts, &seq_val))
        {
            std::cout << fmt::format("latency_recv seq={} recv_ns={}\n", static_cast<uint64_t>(seq_val), recv_mono_ns);
            std::cout.flush();
        }
    }
    if(!out.summary)
        print_timeseries(ts);
    count_timeseries_types(ts, c);
}

void handle_aggregate(const protocol::AggregateSystemReadings *aggregate, counters &c, const output_options &out, uint64_t recv_mono_ns, unsigned depth = 0)
{
    if(!out.summary)
    {
        std::cout << fmt::format("  AggregateSystemReadings: depth={} system_id=", depth);
        if(const auto *id = aggregate->system_id())
        {
            for(flatbuffers::uoffset_t i = 0; i < id->size(); ++i)
            {
                if(id->size() == 16 && (i == 4 || i == 6 || i == 8 || i == 10))
                    std::cout << '-';
                std::cout << fmt::format("{:02x}", id->Get(i));
            }
        }
        std::cout << '\n';
    }
    if(const auto *entries = aggregate->aggregate_readings())
    {
        for(const auto *entry : *entries)
        {
            if(const auto *device = entry->value_as_Timeseries())
                handle_timeseries(device, c, out, recv_mono_ns);
            else if(const auto *nested = entry->value_as_AggregateSystemReadings())
                handle_aggregate(nested, c, out, recv_mono_ns, depth + 1);
        }
    }
}

/// Verify recognized payload bodies before decoding, even in summary mode; count unknown IANA/type pairs as raw.
void handle_payload(uint32_t iana_id, uint32_t payload_type_id, const uint8_t *payload, uint16_t payload_size, counters &c, const output_options &out, uint64_t recv_mono_ns)
{
    if(!out.summary)
        std::cout << fmt::format("  payload: iana_id={} payload_type_id={} size={}\n", iana_id, payload_type_id, payload_size);

    add_count(c, NST_STATISTICS_TOTAL_PAYLOADS);

    if(payload_size == 0)
    {
        if(!out.summary)
            std::cout << "  (empty payload body, skipping)\n";
        add_count(c, NST_STATISTICS_INVALID_PAYLOADS);
        return;
    }
    else if(iana_id == nst::IANA_OCP_ID && payload_type_id == nst::PAYLOAD_TYPE_TIMESERIES_V1)
    {
        // Verify the Timeseries FlatBuffer before trusting or
        // counting it. Runs in --summary mode too (unlike print_timeseries).
        const auto aligned = MakeAlignedPayloadView(payload, payload_size);
        const auto *timeseries = verified_timeseries(aligned);
        if(!timeseries)
        {
            if(!out.summary)
                std::cout << "  FlatBuffer verify failed (Timeseries)\n";
            add_count(c, NST_STATISTICS_INVALID_PAYLOADS);
            return;
        }
        handle_timeseries(timeseries, c, out, recv_mono_ns);
        return;
    }
    else if(iana_id == nst::IANA_NVIDIA_ID && payload_type_id == nst::PAYLOAD_TYPE_AGGREGATE_TIMESERIES_V1)
    {
        const auto aligned = MakeAlignedPayloadView(payload, payload_size);
        const auto *aggregate = VerifiedRoot<protocol::AggregateSystemReadings>(aligned);
        if(!aggregate)
        {
            if(!out.summary)
                std::cout << "  FlatBuffer verify failed (AggregateSystemReadings)\n";
            add_count(c, NST_STATISTICS_INVALID_PAYLOADS);
            return;
        }
        handle_aggregate(aggregate, c, out, recv_mono_ns);
        add_count(c, NST_STATISTICS_AGGREGATE_PAYLOADS);
        return;
    }
    else if(iana_id == nst::IANA_OCP_ID && payload_type_id == nst::PAYLOAD_TYPE_SENSOR_MANIFEST_V1)
    {
        // Verify before counting, and keep verifying in --summary mode where
        // print_sensor_manifest (which would otherwise do it) is skipped.
        const auto aligned = MakeAlignedPayloadView(payload, payload_size);
        if(!VerifiedRoot<nst::protocol::SensorManifest>(aligned))
        {
            if(!out.summary)
                std::cout << "  FlatBuffer verify failed (SensorManifest)\n";
            add_count(c, NST_STATISTICS_INVALID_PAYLOADS);
            return;
        }
        if(!out.summary)
            print_sensor_manifest(payload, payload_size);
        add_count(c, NST_STATISTICS_SENSOR_PAYLOADS);
        return;
    }
    if(!out.summary)
        std::cout << fmt::format("  (raw payload) hex_preview: {}\n", hex_preview(payload, payload_size));
    add_count(c, NST_STATISTICS_RAW_PAYLOADS);
}

}
