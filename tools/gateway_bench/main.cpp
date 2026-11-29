// SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include <algorithm>
#include <atomic>
#include <charconv>
#include <cmath>
#include <cstring>
#include <iomanip>
#include <iostream>
#include <mutex>
#include <sstream>
#include <thread>
#include "../../tests/support/gateway_network.h"
#include "aggregation.h"
#include "fixtures.h"

namespace
{
using namespace nst::bench;
using namespace std::chrono_literals;

uint64_t number(std::string_view text)
{
    uint64_t value = 0;
    if(const auto result = std::from_chars(text.data(), text.data() + text.size(), value); result.ec != std::errc() || result.ptr != text.data() + text.size())
        throw std::invalid_argument("invalid unsigned integer");
    return value;
}

void wait_until(uint64_t deadline)
{
    if(const auto now = monotonic_ns(); deadline > now + 100000)
    {
        const auto sleep_deadline = deadline - 50000;
        const timespec time{ static_cast<time_t>(sleep_deadline / 1000000000), static_cast<long>(sleep_deadline % 1000000000) };
        int status;
        do
            status = clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &time, nullptr);
        while(status == EINTR);
        if(status != 0)
            throw std::system_error(status, std::generic_category(), "clock_nanosleep");
    }
    while(monotonic_ns() < deadline)
    {
        // Spin for the final interval to avoid oversleeping the packet deadline.
    }
}

class Measurements
{
public:
    void Arm(uint32_t phase, size_t count, size_t inputs)
    {
        if(count == 0 || count > 100000000 || inputs == 0)
            throw std::invalid_argument("invalid measurement dimensions");
        std::scoped_lock lock(_mutex);
        _phase = phase;
        _count = count;
        _inputs = inputs;
        _bits.assign((count + 63) / 64, 0);
        _latencies.clear();
        _latencies.reserve(count <= 10000 ? count : (count + 99) / 100);
        _representative.clear();
        _sources.assign(inputs, 0);
        _unique = _duplicates = _malformed = _bytes = 0;
    }

    void Record(const uint8_t *data, size_t size)
    {
        const uint64_t now = monotonic_ns();
        Metadata metadata;
        const bool valid = read_metadata(data, size, metadata);
        std::scoped_lock lock(_mutex);
        if(!valid)
        {
            ++_malformed;
            return;
        }
        if(metadata.phase != _phase)
            return;
        if(metadata.sequence >= _count || metadata.source >= _inputs || metadata.sequence % _inputs != metadata.source || metadata.sent_ns > now)
        {
            ++_malformed;
            return;
        }
        const uint64_t mask = uint64_t{ 1 } << (metadata.sequence % 64);
        auto &word = _bits[metadata.sequence / 64];
        if(word & mask)
        {
            ++_duplicates;
            return;
        }
        word |= mask;
        ++_unique;
        ++_sources[metadata.source];
        _bytes += size;
        if(_count <= 10000 || metadata.sequence % 100 == 0)
            _latencies.push_back(now - metadata.sent_ns);
        if(_representative.empty())
            _representative.assign(data, data + size);
    }

    void Report(size_t sensors, bool aggregate)
    {
        std::scoped_lock lock(_mutex);
        std::sort(_latencies.begin(), _latencies.end());
        const auto percentile = [this](double fraction) -> uint64_t
        {
            if(_latencies.empty())
                return 0;
            return _latencies[static_cast<size_t>(std::ceil(fraction * _latencies.size())) - 1];
        };
        const bool verified = !_representative.empty() && verify_output(sensors, _representative.data(), _representative.size(), aggregate);
        std::cout << R"({"event":"received","unique":)" << _unique << R"(,"duplicates":)" << _duplicates << R"(,"malformed":)" << _malformed << R"(,"bytes":)" << _bytes << R"(,"verified":)"
                  << (verified ? "true" : "false") << R"(,"latency_samples":)" << _latencies.size() << R"(,"latency_p50_ns":)" << percentile(0.5) << R"(,"latency_p95_ns":)" << percentile(0.95)
                  << R"(,"latency_p99_ns":)" << percentile(0.99) << R"(,"per_source":[)";
        for(size_t source = 0; source < _sources.size(); ++source)
            std::cout << (source == 0 ? "" : ",") << _sources[source];
        std::cout << "]}" << std::endl;
    }

private:
    std::mutex _mutex;
    uint32_t _phase = UINT32_MAX;
    size_t _count = 0;
    size_t _inputs = 1;
    std::vector<uint64_t> _bits;
    std::vector<uint64_t> _latencies;
    std::vector<uint64_t> _sources;
    std::vector<uint8_t> _representative;
    uint64_t _unique = 0;
    uint64_t _duplicates = 0;
    uint64_t _malformed = 0;
    uint64_t _bytes = 0;
};

void receive_udp(int socket_fd, Measurements &measurements, std::atomic<bool> &stopped, std::exception_ptr &error) noexcept
{
    try
    {
        std::array<uint8_t, 65535> buffer{};
        while(!stopped.load())
        {
            pollfd descriptor{ socket_fd, POLLIN, 0 };
            const int status = poll(&descriptor, 1, 100);
            if(status < 0 && errno == EINTR)
                continue;
            if(status < 0)
                throw std::system_error(errno, std::generic_category(), "receiver poll");
            if(status == 0)
                continue;
            const ssize_t size = recv(socket_fd, buffer.data(), buffer.size(), 0);
            if(size < 0)
                throw std::system_error(errno, std::generic_category(), "receiver recv");
            measurements.Record(buffer.data(), static_cast<size_t>(size));
        }
    }
    catch(...)
    {
        error = std::current_exception();
    }
}

void receiver(std::string_view transport, size_t sensors, bool aggregate)
{
    Measurements measurements;
    std::atomic stopped{ false };
    std::exception_ptr receive_error;
    std::unique_ptr<nst::qa::QuicReceiver> quic;
    nst::qa::CertificateFiles certificates;
    nst::qa::BoundSocket udp;
    std::thread worker;
    uint16_t port;
    if(transport == "quic")
    {
        certificates = nst::qa::GenerateCertificates(std::filesystem::temp_directory_path()); // NOSONAR cpp:S5443: helper creates a private mkdtemp directory (0700).
        quic = std::make_unique<nst::qa::QuicReceiver>(certificates, false, 0, true, [&measurements](const uint8_t *data, size_t size) { measurements.Record(data, size); });
        port = quic->Port();
    }
    else if(transport == "udp")
    {
        udp = nst::qa::BindLoopback();
        port = udp.port;
        worker = std::thread([&udp, &measurements, &stopped, &receive_error] { receive_udp(udp.descriptor.Get(), measurements, stopped, receive_error); });
    }
    else
        throw std::invalid_argument("transport must be udp or quic");

    const auto cleanup = [&stopped, &worker, &quic]
    {
        stopped.store(true);
        if(worker.joinable())
            worker.join();
        quic.reset();
    };
    try
    {
        std::cout << R"({"event":"ready","port":)" << port << R"(,"ca":")" << certificates.ca_certificate.string() << R"("})" << std::endl;
        std::string line;
        while(std::getline(std::cin, line))
        {
            if(quic)
                quic->CheckFailure();
            std::istringstream command(line);
            std::string action;
            command >> action;
            if(action == "arm")
            {
                uint32_t phase;
                size_t count;
                size_t inputs;
                if(!(command >> phase >> count >> inputs))
                    throw std::invalid_argument("arm requires phase, count, inputs");
                measurements.Arm(phase, count, inputs);
                std::cout << R"({"event":"armed"})" << std::endl;
            }
            else if(action == "report")
                measurements.Report(sensors, aggregate);
            else if(action == "stop")
                break;
            else
                throw std::invalid_argument("unknown receiver command");
        }
        cleanup();
    }
    catch(...)
    {
        cleanup();
        throw;
    }
    if(receive_error)
        std::rethrow_exception(receive_error);
}

struct SendPhase
{
    uint32_t phase;
    uint64_t start;
    uint64_t count;
    uint64_t interval_ns;
    uint64_t duration_ns;
};

struct SendCounters
{
    std::atomic<uint64_t> sent{ 0 };
    std::atomic<uint64_t> failed{ 0 };
    std::vector<uint64_t> first;
    std::vector<uint64_t> last;
    std::vector<uint64_t> per_source;
};

void send_all(int socket_fd, const uint8_t *data, size_t size)
{
    size_t written = 0;
    while(written < size)
    {
        const ssize_t count = send(socket_fd, data + written, size - written, MSG_NOSIGNAL);
        if(count < 0 && errno == EINTR)
            continue;
        if(count <= 0)
            throw std::system_error(count < 0 ? errno : EPIPE, std::generic_category(), "TCP benchmark send");
        written += static_cast<size_t>(count);
    }
}

void send_packets(Fixture fixture, int socket_fd, bool tcp, size_t source, size_t inputs, const SendPhase &settings, SendCounters &counters, std::exception_ptr &error) noexcept
{
    try
    {
        // A TCP stream carries the container header once, then only payload records.
        const size_t skipped = tcp ? sizeof(nst::ContainerHeader) : 0;
        std::vector<uint8_t> packet(fixture.data.size() - skipped);
        if(tcp)
            send_all(socket_fd, fixture.data.data(), skipped);
        uint64_t local_sent = 0;
        uint64_t local_failed = 0;
        uint64_t first_sent = 0;
        uint64_t last_sent = 0;
        Metadata metadata;
        metadata.phase = settings.phase;
        metadata.source = static_cast<uint32_t>(source);
        const uint64_t end = settings.start + settings.duration_ns;
        for(uint64_t sequence = source; sequence < settings.count; sequence += inputs)
        {
            const uint64_t slot = sequence / inputs;
            if(slot > (settings.duration_ns - 1) / settings.interval_ns)
                break;
            const uint64_t deadline = settings.start + slot * settings.interval_ns;
            if(monotonic_ns() >= end)
                break;
            wait_until(deadline);
            const uint64_t now = monotonic_ns();
            if(now >= end)
                break;
            if(now - deadline >= settings.interval_ns)
                continue;
            metadata.sequence = sequence;
            metadata.sent_ns = monotonic_ns();
            update_fixture(fixture, metadata);
            std::memcpy(packet.data(), fixture.data.data() + skipped, packet.size());
            bool sent = false;
            if(tcp)
            {
                send_all(socket_fd, packet.data(), packet.size());
                sent = true;
            }
            else
                sent = send(socket_fd, packet.data(), packet.size(), 0) == static_cast<ssize_t>(packet.size());
            if(sent)
            {
                ++local_sent;
                const uint64_t completed = monotonic_ns();
                if(first_sent == 0)
                    first_sent = completed;
                last_sent = completed;
            }
            else
                ++local_failed;
        }
        counters.sent.fetch_add(local_sent);
        counters.failed.fetch_add(local_failed);
        counters.first[source] = first_sent;
        counters.last[source] = last_sent;
        counters.per_source[source] = local_sent;
    }
    catch(...)
    {
        error = std::current_exception();
    }
}

void sender(size_t sensors, const std::vector<uint16_t> &ports, bool tcp)
{
    std::vector<Fixture> fixtures;
    for(size_t source = 0; source < ports.size(); ++source)
        fixtures.push_back(make_fixture(sensors, static_cast<uint32_t>(source)));
    std::vector<nst::qa::FileDescriptor> sockets;
    for(const auto port : ports)
    {
        nst::qa::FileDescriptor socket_fd(socket(AF_INET, (tcp ? SOCK_STREAM : SOCK_DGRAM) | SOCK_CLOEXEC, 0));
        if(socket_fd.Get() < 0)
            throw std::system_error(errno, std::generic_category(), "sender socket");
        sockaddr_in address{};
        address.sin_family = AF_INET;
        address.sin_port = htons(port);
        address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        for(size_t attempt = 0;; ++attempt)
        {
            if(connect(socket_fd.Get(), reinterpret_cast<const sockaddr *>(&address), sizeof(address)) == 0) // NOSONAR cpp:S3630: POSIX connect requires sockaddr for sockaddr_in.
                break;
            if(!tcp || errno != ECONNREFUSED || attempt == 49)
                throw std::system_error(errno, std::generic_category(), "sender connect");
            std::this_thread::sleep_for(20ms);
        }
        sockets.push_back(std::move(socket_fd));
    }
    std::cout << R"({"event":"ready","input_bytes":)" << fixtures.front().data.size() << "}" << std::endl;
    std::string line;
    while(std::getline(std::cin, line))
    {
        std::istringstream command(line);
        std::string action;
        command >> action;
        if(action == "stop")
            return;
        SendPhase settings{};
        if(action != "send" || !(command >> settings.phase >> settings.start >> settings.count >> settings.interval_ns >> settings.duration_ns) || settings.count == 0 || settings.count > 100000000
            || settings.count % ports.size() != 0 || settings.interval_ns == 0 || settings.duration_ns == 0 || settings.start > UINT64_MAX - settings.duration_ns)
            throw std::invalid_argument("send requires phase, start_ns, count, interval_ns, duration_ns");
        SendCounters counters;
        counters.first.resize(ports.size());
        counters.last.resize(ports.size());
        counters.per_source.resize(ports.size());
        std::vector<std::thread> workers;
        std::vector<std::exception_ptr> errors(ports.size());
        try
        {
            for(size_t source = 0; source < ports.size(); ++source)
                workers.emplace_back([&fixtures, &sockets, &settings, &counters, &errors, source, tcp]
                    { send_packets(fixtures[source], sockets[source].Get(), tcp, source, sockets.size(), settings, counters, errors[source]); });
        }
        catch(...)
        {
            for(auto &worker : workers)
                worker.join();
            throw;
        }
        std::cout << R"({"event":"armed"})" << std::endl;
        for(auto &worker : workers)
            worker.join();
        for(const auto &error : errors)
            if(error)
                std::rethrow_exception(error);
        wait_until(settings.start + settings.duration_ns);
        const auto end = monotonic_ns();
        uint64_t cadence_span = 0;
        uint64_t cadence_intervals = 0;
        for(size_t source = 0; source < ports.size(); ++source)
            if(counters.per_source[source] > 1)
            {
                cadence_span += counters.last[source] - counters.first[source];
                cadence_intervals += counters.per_source[source] - 1;
            }
        std::cout << R"({"event":"sent","sent":)" << counters.sent.load() << R"(,"send_failures":)" << counters.failed.load() << R"(,"start_ns":)" << settings.start << R"(,"end_ns":)" << end
                  << R"(,"unsent":)" << settings.count - counters.sent.load() - counters.failed.load() << R"(,"achieved_interval_ns":)" << (cadence_intervals ? cadence_span / cadence_intervals : 0)
                  << "}" << std::endl;
    }
}

class FixtureVerificationError : public std::logic_error
{
public:
    using std::logic_error::logic_error;
};

void selftest()
{
    for(const size_t sensors : { 1U, 10U })
        for(const uint32_t source : { 0U, 1U })
        {
            auto fixture = make_fixture(sensors, source);
            std::vector<uint8_t> first;
            for(const uint64_t sequence : { 0ULL, 2ULL })
            {
                Metadata metadata;
                metadata.source = source;
                metadata.sequence = sequence + source;
                metadata.sent_ns = monotonic_ns();
                update_fixture(fixture, metadata);
                nst::PayloadHeader payload;
                std::memcpy(&payload, fixture.data.data() + sizeof(nst::ContainerHeader), sizeof(payload));
                std::vector<uint64_t> aligned((payload.payload_size + 7) / 8);
                std::memcpy(aligned.data(), fixture.data.data() + sizeof(nst::ContainerHeader) + sizeof(payload), payload.payload_size);
                const auto *timeseries = flatbuffers::GetRoot<nst::schema::v1::Timeseries>(aligned.data());
                if(timeseries->device_uuidv8()->device_id() != (0x8000000000000000ULL | (static_cast<uint64_t>(source) + 1)) || timeseries->readings()->size() != sensors)
                    throw FixtureVerificationError("incorrect sender identity or sensor count");
                for(size_t sensor = 0; sensor < sensors; ++sensor)
                {
                    const auto *reading = timeseries->readings()->Get(sensor);
                    const double value = reading->instance_as_InstanceReadingsArrayFloat64()->items()->Get(0)->values()->Get(0);
                    if(reading->sensor_id() != static_cast<int32_t>(sensor) || value != static_cast<double>(metadata.sequence + sensor))
                        throw FixtureVerificationError("incorrect sensor value");
                }
                if(!first.empty() && first == fixture.data)
                    throw FixtureVerificationError("sensor values did not change");
                first = fixture.data;
                for(const bool aggregate : { false, true })
                {
                    auto output = expected_output(fixture, aggregate);
                    if(!verify_output(sensors, output.data(), output.size(), aggregate))
                        throw FixtureVerificationError("invalid sensor telemetry");
                    Measurements measurements;
                    measurements.Arm(0, 4, 2);
                    measurements.Record(output.data(), output.size());
                    measurements.Record(output.data(), output.size());
                    measurements.Record(output.data(), 3);
                    measurements.Report(sensors, aggregate);
                    output[output.size() - sizeof(Metadata)] ^= 0xff;
                    if(verify_output(sensors, output.data(), output.size(), aggregate))
                        throw FixtureVerificationError("corrupt metadata accepted");
                }
            }
        }
}
void inspect_fixture(const Fixture &fixture)
{
    try
    {
        const auto output = expected_output(fixture, true);
        std::cout << R"({"aggregate_supported":true,"input_bytes":)" << fixture.data.size() << R"(,"output_bytes":)" << output.size() << "}" << std::endl;
    }
    catch(const std::invalid_argument &error)
    {
        std::cout << R"({"aggregate_supported":false,"input_bytes":)" << fixture.data.size() << R"(,"reason":")" << error.what() << R"("})" << std::endl;
    }
}
}

int main(int argc, char **argv)
{
    try
    {
        if(argc == 2 && std::string_view(argv[1]) == "selftest")
            selftest();
        else if(argc == 3 && std::string_view(argv[1]) == "inspect")
            inspect_fixture(make_fixture(number(argv[2]), 0));
        else if(argc == 5 && std::string_view(argv[1]) == "receive")
            receiver(argv[2], number(argv[3]), number(argv[4]) != 0);
        else if(argc >= 4 && (std::string_view(argv[1]) == "send" || std::string_view(argv[1]) == "send-tcp"))
        {
            std::vector<uint16_t> ports;
            for(int index = 3; index < argc; ++index)
            {
                const auto port = number(argv[index]);
                if(port == 0 || port > UINT16_MAX)
                    throw std::invalid_argument("invalid port");
                ports.push_back(static_cast<uint16_t>(port));
            }
            sender(number(argv[2]), ports, std::string_view(argv[1]) == "send-tcp");
        }
        else
            throw std::invalid_argument("use the Python benchmark runner; helper roles: inspect, send, receive, selftest");
        return 0;
    }
    catch(const std::exception &error)
    {
        std::cerr << "gateway benchmark: " << error.what() << '\n';
        return 1;
    }
}
