// SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include <algorithm>
#include <arpa/inet.h>
#include <array>
#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <csignal>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <filesystem>
#include <flatbuffers/flatbuffers.h>
#include <fstream>
#include <initializer_list>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <poll.h>
#include <set>
#include <stdexcept>
#include <string>
#include <string_view>
#include <sys/socket.h>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>
#include <utility>
#include <vector>
#ifndef NST_DISABLE_QUIC
#include "network_transport_quic.h"
#endif
#include "network_transport_tcp.h"
#include "nst_defs.h"
#include "nst_gateway.h"
#include "output.h"
#include "support/gateway_network.h"
#include "support/tcp_peer.h"
#include "support/tcp_port.h"
#include "uri.h"
#include "v1/actuation_generated.h"
#include "v1/nst_generated.h"

namespace
{

using namespace std::chrono_literals;
namespace protocol = nst::schema::v1;

constexpr uint8_t FIRST_INPUT_MARKER = 0xa1;
constexpr uint8_t SECOND_INPUT_MARKER = 0xa2;
constexpr int32_t POWER_SENSOR_ID = 1;
// Device ids as libnst packs them: bits 61..6 move up two bits around the UUIDv8 variant 10b at bits 7..6
constexpr uint64_t packed_device_id(uint64_t device_id)
{
    return ((device_id >> 6U) << 8U) | 0x80U | (device_id & 0x3FU);
}
constexpr uint64_t FIRST_SENDER_DEVICE_ID = packed_device_id(11223344);
constexpr uint64_t SECOND_SENDER_DEVICE_ID = packed_device_id(1);
constexpr std::string_view SYSTEM_UUID_TEXT = "00112233-4455-6677-8899-aAbBcCdDeEfF";
constexpr std::array<uint8_t, 16> SYSTEM_UUID{ 0x00, 0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77, 0x88, 0x99, 0xaa, 0xbb, 0xcc, 0xdd, 0xee, 0xff };

using namespace nst::qa;

size_t CountSubstring(const std::string &text, std::string_view needle)
{
    size_t count = 0;
    size_t position = 0;
    while((position = text.find(needle, position)) != std::string::npos)
    {
        ++count;
        position += needle.size();
    }
    return count;
}

std::string WaitForGatewayInputs(int log_descriptor, size_t input_count, std::string_view additional_message = {})
{
    std::string diagnostics;
    const auto deadline = std::chrono::steady_clock::now() + 5s;
    while(CountSubstring(diagnostics, " bound to ") < input_count || (!additional_message.empty() && diagnostics.find(additional_message) == std::string::npos))
    {
        const auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - std::chrono::steady_clock::now());
        if(remaining <= 0ms)
            throw std::runtime_error("gateway did not bind all inputs before timeout: " + diagnostics);

        pollfd descriptor{ log_descriptor, POLLIN, 0 };
        const int poll_status = poll(&descriptor, 1, static_cast<int>(remaining.count()));
        if(poll_status < 0)
        {
            if(errno == EINTR)
                continue;
            throw std::runtime_error("poll failed while waiting for gateway: " + std::string(strerror(errno)));
        }
        if(poll_status == 0)
            continue;

        std::array<char, 1024> buffer{};
        const ssize_t size = read(log_descriptor, buffer.data(), buffer.size());
        if(size < 0)
        {
            if(errno == EINTR)
                continue;
            throw std::runtime_error("read failed while waiting for gateway: " + std::string(strerror(errno)));
        }
        if(size == 0)
            throw std::runtime_error("gateway exited before binding all inputs: " + diagnostics);
        diagnostics.append(buffer.data(), static_cast<size_t>(size));
    }
    return diagnostics;
}

void WaitForMessage(int log_descriptor, std::string &diagnostics, std::string_view message, size_t count = 1)
{
    const auto deadline = std::chrono::steady_clock::now() + 5s;
    while(CountSubstring(diagnostics, message) < count)
    {
        const auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - std::chrono::steady_clock::now());
        if(remaining <= 0ms)
            throw std::runtime_error("child output did not arrive before timeout: " + diagnostics);
        pollfd descriptor{ log_descriptor, POLLIN, 0 };
        const int status = poll(&descriptor, 1, static_cast<int>(remaining.count()));
        if(status < 0)
        {
            if(errno == EINTR)
                continue;
            throw std::runtime_error("poll failed while waiting for child output: " + std::string(strerror(errno)));
        }
        if(status == 0)
            continue;

        std::array<char, 1024> buffer{};
        const ssize_t size = read(log_descriptor, buffer.data(), buffer.size());
        if(size < 0)
        {
            if(errno == EINTR)
                continue;
            throw std::runtime_error("read failed while waiting for child output: " + std::string(strerror(errno)));
        }
        if(size == 0)
            throw std::runtime_error("child exited while waiting for output: " + diagnostics);
        diagnostics.append(buffer.data(), static_cast<size_t>(size));
    }
}

void ReleaseInputReservations(int log_descriptor, std::string &diagnostics, std::initializer_list<BoundSocket *> inputs)
{
    WaitForMessage(log_descriptor, diagnostics, " bind is busy; retrying");
    for(BoundSocket *input : inputs)
        input->descriptor.Close();
}

template<typename Root>
const Root *VerifyPayload(const uint8_t *payload, size_t size, std::vector<uint8_t> &aligned)
{
    aligned.assign(payload, payload + size);
    flatbuffers::Verifier verifier(aligned.data(), aligned.size());
    if(!verifier.VerifyBuffer<Root>(nullptr))
        return nullptr;
    return flatbuffers::GetRoot<Root>(aligned.data());
}

void ObserveTimeseries(const protocol::Timeseries &timeseries, std::set<int32_t> &sensor_ids, std::set<uint64_t> &device_ids)
{
    REQUIRE(timeseries.device_uuidv8() != nullptr);
    if(const auto *readings = timeseries.readings())
    {
        for(flatbuffers::uoffset_t index = 0; index < readings->size(); ++index)
        {
            if(const protocol::Reading *reading = readings->Get(index))
            {
                sensor_ids.insert(reading->sensor_id());
                if(reading->sensor_id() == POWER_SENSOR_ID && reading->instances() != nullptr)
                    device_ids.insert(timeseries.device_uuidv8()->device_id());
            }
        }
    }

    if(const auto *snapshots = timeseries.snapshots())
    {
        for(flatbuffers::uoffset_t snapshot_index = 0; snapshot_index < snapshots->size(); ++snapshot_index)
        {
            const protocol::Snapshot *snapshot = snapshots->Get(snapshot_index);
            if(snapshot == nullptr || snapshot->readings() == nullptr)
                continue;
            for(flatbuffers::uoffset_t reading_index = 0; reading_index < snapshot->readings()->size(); ++reading_index)
            {
                if(const protocol::SnapshotReading *reading = snapshot->readings()->Get(reading_index))
                    sensor_ids.insert(reading->sensor_id());
            }
        }
    }
}

void ObserveDatagram(const uint8_t *data, size_t size, std::set<int32_t> &sensor_ids, std::set<uint8_t> &markers, std::set<uint64_t> &device_ids, bool aggregation = false)
{
    if(size < sizeof(nst::ContainerHeader))
        return;

    nst::ContainerHeader container{};
    std::memcpy(&container, data, sizeof(container));
    if(std::memcmp(container.identifier, nst::NST_CONTAINER_ID.data(), nst::NST_CONTAINER_ID.size()) != 0 || container.container_version != nst::CONTAINER_VERSION)
        return;

    size_t cursor = sizeof(container);
    std::vector<uint8_t> aligned;
    while(cursor < size)
    {
        if(size - cursor < sizeof(nst::PayloadHeader))
            return;

        nst::PayloadHeader header{};
        std::memcpy(&header, data + cursor, sizeof(header));
        cursor += sizeof(header);
        if(header.payload_size > size - cursor)
            return;

        const uint8_t *payload = data + cursor;
        if(header.iana_id == 32473 && header.payload_type_id == 99 && header.payload_size == 1)
            markers.insert(payload[0]);
        if(header.iana_id == nst::IANA_OCP_ID && header.payload_type_id == nst::PAYLOAD_TYPE_TIMESERIES_V1)
        {
            REQUIRE_FALSE(aggregation);
            const auto *timeseries = VerifyPayload<protocol::Timeseries>(payload, header.payload_size, aligned);
            REQUIRE(timeseries != nullptr);
            ObserveTimeseries(*timeseries, sensor_ids, device_ids);
        }
        else if(header.iana_id == nst::IANA_NVIDIA_ID && header.payload_type_id == nst::PAYLOAD_TYPE_AGGREGATE_TIMESERIES_V1)
        {
            REQUIRE(aggregation);
            const auto *aggregate = VerifyPayload<protocol::AggregateSystemReadings>(payload, header.payload_size, aligned);
            REQUIRE(aggregate != nullptr);
            REQUIRE(aggregate->system_id() != nullptr);
            REQUIRE(aggregate->system_id()->size() == SYSTEM_UUID.size());
            CHECK(std::memcmp(aggregate->system_id()->data(), SYSTEM_UUID.data(), SYSTEM_UUID.size()) == 0);
            REQUIRE(aggregate->aggregate_readings() != nullptr);
            REQUIRE(aggregate->aggregate_readings()->size() != 0);
            for(const auto *reading : *aggregate->aggregate_readings())
            {
                const auto *device = reading->value_as_Timeseries();
                REQUIRE(device != nullptr);
                ObserveTimeseries(*device, sensor_ids, device_ids);
            }
        }
        cursor += header.payload_size;
    }
}

void ReceiveBothSources(int descriptor, std::set<int32_t> &sensor_ids, std::set<uint8_t> &markers, std::set<uint64_t> &device_ids, bool aggregation = false)
{
    const auto deadline = std::chrono::steady_clock::now() + 8s;
    std::array<uint8_t, 65535> buffer{};

    while(markers.count(FIRST_INPUT_MARKER) == 0 || markers.count(SECOND_INPUT_MARKER) == 0 || device_ids.count(FIRST_SENDER_DEVICE_ID) == 0 || device_ids.count(SECOND_SENDER_DEVICE_ID) == 0)
    {
        const auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - std::chrono::steady_clock::now());
        if(remaining <= 0ms)
            return;

        pollfd output{ descriptor, POLLIN, 0 };
        const int poll_status = poll(&output, 1, static_cast<int>(remaining.count()));
        if(poll_status < 0)
        {
            if(errno == EINTR)
                continue;
            throw std::runtime_error("output poll failed: " + std::string(strerror(errno)));
        }
        if(poll_status == 0)
            return;

        const ssize_t size = recv(descriptor, buffer.data(), buffer.size(), 0);
        if(size < 0)
        {
            if(errno == EINTR)
                continue;
            throw std::runtime_error("output receive failed: " + std::string(strerror(errno)));
        }
        ObserveDatagram(buffer.data(), static_cast<size_t>(size), sensor_ids, markers, device_ids, aggregation);
    }
}

#ifndef NST_DISABLE_QUIC
void ReceiveBothQuicSources(QuicReceiver &receiver, std::set<int32_t> &sensor_ids, std::set<uint8_t> &markers, std::set<uint64_t> &device_ids, bool aggregation = false)
{
    const auto deadline = std::chrono::steady_clock::now() + 8s;
    size_t requested_count = 1;

    while(markers.count(FIRST_INPUT_MARKER) == 0 || markers.count(SECOND_INPUT_MARKER) == 0 || device_ids.count(FIRST_SENDER_DEVICE_ID) == 0 || device_ids.count(SECOND_SENDER_DEVICE_ID) == 0)
    {
        const auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - std::chrono::steady_clock::now());
        if(remaining <= 0ms)
            return;
        const std::vector<std::vector<uint8_t>> datagrams = receiver.WaitForPackets(requested_count, remaining);
        for(const std::vector<uint8_t> &datagram : datagrams)
            ObserveDatagram(datagram.data(), datagram.size(), sensor_ids, markers, device_ids, aggregation);
        requested_count = datagrams.size() + 1;
    }
}

#endif

void SendUdpPacket(uint16_t port, const std::vector<uint8_t> &payload)
{
    FileDescriptor descriptor(socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0));
    if(descriptor.Get() < 0)
        throw std::runtime_error("socket failed: " + std::string(strerror(errno)));
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_port = htons(port);
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if(sendto(descriptor.Get(), payload.data(), payload.size(), 0, reinterpret_cast<const sockaddr *>(&address), sizeof(address)) != static_cast<ssize_t>(payload.size()))
        throw std::runtime_error("sendto failed: " + std::string(strerror(errno)));
}

std::vector<uint8_t> OpaqueContainer(size_t payload_size, uint8_t value = 0x54)
{
    std::vector<uint8_t> packet{ 'T', 'E', 'L', nst::CONTAINER_VERSION };
    const nst::PayloadHeader header{ 32473, 99, static_cast<uint16_t>(payload_size) };
    const auto *bytes = reinterpret_cast<const uint8_t *>(&header);
    packet.insert(packet.end(), bytes, bytes + sizeof(header));
    packet.insert(packet.end(), payload_size, value);
    return packet;
}

// Inputs drop datagrams that are not NST containers, so opaque test traffic is one payload.
void SendUdp(uint16_t port, size_t size, uint8_t value = 0x54)
{
    SendUdpPacket(port, OpaqueContainer(size, value));
}

#ifndef NST_DISABLE_QUIC
// One container carrying the finished flatbuffer as its only payload.
std::vector<uint8_t> ContainerDatagram(uint32_t iana_id, uint32_t payload_type_id, const flatbuffers::FlatBufferBuilder &builder)
{
    const nst::ContainerHeader container{
        { 'T', 'E', 'L' },
        nst::CONTAINER_VERSION
    };
    const nst::PayloadHeader header{ iana_id, payload_type_id, static_cast<uint16_t>(builder.GetSize()) };
    std::vector<uint8_t> datagram(sizeof(container) + sizeof(header) + builder.GetSize());
    std::memcpy(datagram.data(), &container, sizeof(container));
    std::memcpy(datagram.data() + sizeof(container), &header, sizeof(header));
    std::memcpy(datagram.data() + sizeof(container) + sizeof(header), builder.GetBufferPointer(), builder.GetSize());
    return datagram;
}

std::vector<uint8_t> BuildManifestDatagram(int32_t first_sensor_id = POWER_SENSOR_ID, int32_t sensor_count = 1, protocol::PLDMSensorUnits units = protocol::PLDMSensorUnits_Watts)
{
    flatbuffers::FlatBufferBuilder builder;
    const protocol::Namespace device_namespace(nst::IANA_NVIDIA_ID, 1);
    const protocol::DeviceURN urn(device_namespace, FIRST_SENDER_DEVICE_ID);
    const auto unit = protocol::CreatePLDMUnit(builder, units);
    std::vector<flatbuffers::Offset<protocol::Sensor>> sensors;
    for(int32_t id = first_sensor_id; id < first_sensor_id + sensor_count; ++id)
        sensors.push_back(protocol::CreateSensor(builder, id, &urn, 0, protocol::Unit_PLDMUnit, unit.Union()));
    builder.Finish(protocol::CreateSensorManifest(builder, builder.CreateVector(sensors)));
    return ContainerDatagram(nst::IANA_OCP_ID, nst::PAYLOAD_TYPE_SENSOR_MANIFEST_V1, builder);
}

// One reading of the power sensor from the first producer device, the telemetry a collector names with the manifest.
std::vector<uint8_t> BuildTimeseriesDatagram()
{
    flatbuffers::FlatBufferBuilder builder;
    const protocol::Namespace device_namespace(nst::IANA_NVIDIA_ID, 1);
    const protocol::DeviceURN urn(device_namespace, FIRST_SENDER_DEVICE_ID);
    const std::vector<flatbuffers::Offset<protocol::Reading>> readings{ protocol::CreateReading(builder, POWER_SENSOR_ID) };
    builder.Finish(protocol::CreateTimeseries(builder, &urn, builder.CreateVector(readings)));
    return ContainerDatagram(nst::IANA_OCP_ID, nst::PAYLOAD_TYPE_TIMESERIES_V1, builder);
}

struct QuicReadySignal
{
    std::mutex mutex;
    std::condition_variable condition;
    bool ready = false;
};

void CaptureQuicReady(void *user_data, const char *message)
{
    if(std::string_view(message).find(" is ready with ") == std::string_view::npos)
        return;
    auto &signal = *static_cast<QuicReadySignal *>(user_data);
    {
        std::scoped_lock lock(signal.mutex);
        signal.ready = true;
    }
    signal.condition.notify_one();
}

// Every gateway log line, for tests that wait until the gateway has handled a payload or a connection change.
struct GatewayLog
{
    std::mutex mutex;
    std::condition_variable condition;
    std::vector<std::string> lines;

    bool WaitFor(std::string_view text, size_t count, std::chrono::milliseconds timeout)
    {
        std::unique_lock lock(mutex);
        return condition.wait_for(lock, timeout, [&] { return CountLocked(text) >= count; });
    }

    size_t Count(std::string_view text)
    {
        std::scoped_lock lock(mutex);
        return CountLocked(text);
    }

private:
    size_t CountLocked(std::string_view text) const
    {
        return static_cast<size_t>(std::count_if(lines.begin(), lines.end(), [&](const std::string &line) { return line.find(text) != std::string::npos; }));
    }
};

void CaptureGatewayLog(void *user_data, const char *message)
{
    auto &log = *static_cast<GatewayLog *>(user_data);
    {
        std::scoped_lock lock(log.mutex);
        log.lines.emplace_back(message);
    }
    log.condition.notify_all();
}

// The sensor ids of a SensorManifest container, or none for any other payload.
std::set<int32_t> ManifestSensorIds(const std::vector<uint8_t> &packet)
{
    std::set<int32_t> ids;
    if(packet.size() < sizeof(nst::ContainerHeader) + sizeof(nst::PayloadHeader))
        return ids;
    nst::PayloadHeader header{};
    std::memcpy(&header, packet.data() + sizeof(nst::ContainerHeader), sizeof(header));
    if(header.payload_type_id != nst::PAYLOAD_TYPE_SENSOR_MANIFEST_V1)
        return ids;
    std::vector<uint8_t> aligned;
    const auto *manifest = VerifyPayload<protocol::SensorManifest>(packet.data() + sizeof(nst::ContainerHeader) + sizeof(header), header.payload_size, aligned);
    if(manifest == nullptr || manifest->sensors() == nullptr)
        return ids;
    for(const auto *sensor : *manifest->sensors())
        ids.insert(sensor->sensor_id());
    return ids;
}

// The payload type of a single-payload container, or 0 when the packet is too short to carry one.
uint32_t PayloadTypeId(const std::vector<uint8_t> &packet)
{
    if(packet.size() < sizeof(nst::ContainerHeader) + sizeof(nst::PayloadHeader))
        return 0;
    nst::PayloadHeader header{};
    std::memcpy(&header, packet.data() + sizeof(nst::ContainerHeader), sizeof(header));
    return header.payload_type_id;
}

// The PLDM units in a SensorManifest container, optionally limited to one fixture sensor.
std::set<protocol::PLDMSensorUnits> ManifestUnits(const std::vector<uint8_t> &packet, std::optional<int32_t> sensor_id = std::nullopt)
{
    std::set<protocol::PLDMSensorUnits> units;
    if(PayloadTypeId(packet) != nst::PAYLOAD_TYPE_SENSOR_MANIFEST_V1)
        return units;
    nst::PayloadHeader header{};
    std::memcpy(&header, packet.data() + sizeof(nst::ContainerHeader), sizeof(header));
    std::vector<uint8_t> aligned;
    const auto *manifest = VerifyPayload<protocol::SensorManifest>(packet.data() + sizeof(nst::ContainerHeader) + sizeof(header), header.payload_size, aligned);
    if(manifest == nullptr || manifest->sensors() == nullptr)
        return units;
    for(const auto *sensor : *manifest->sensors())
    {
        if(sensor_id && sensor->sensor_id() != *sensor_id)
            continue;
        if(const auto *unit = sensor->unit_as_PLDMUnit())
            units.insert(unit->unit());
    }
    return units;
}

// Receives until the manifest payloads together name every expected sensor id, then returns everything received.
std::vector<std::vector<uint8_t>> ReceiveManifestsNaming(QuicReceiver &collector, const std::set<int32_t> &expected, std::chrono::milliseconds timeout)
{
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    size_t requested_count = 1;
    for(;;)
    {
        const auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - std::chrono::steady_clock::now());
        if(remaining <= 0ms)
            throw std::runtime_error("manifest payloads did not name every expected sensor before timeout");
        const std::vector<std::vector<uint8_t>> packets = collector.WaitForPackets(requested_count, remaining);
        std::set<int32_t> named;
        for(const std::vector<uint8_t> &packet : packets)
            named.merge(ManifestSensorIds(packet));
        if(std::includes(named.begin(), named.end(), expected.begin(), expected.end()))
            return packets;
        requested_count = packets.size() + 1;
    }
}
#endif

std::string Endpoint(uint16_t port)
{
    return "127.0.0.1:" + std::to_string(port);
}

void RequireSuccessfulExit(int status)
{
    REQUIRE(WIFEXITED(status));
    CHECK(WEXITSTATUS(status) == 0);
}

#ifndef NST_DISABLE_QUIC
class StreamOutput
{
public:
    StreamOutput(const CertificateFiles &certificates, uint16_t port, nst::gateway::OutputRequestCallback request = {})
    {
        nst::gateway::OutputConfig config;
        config.transport = nst::gateway::OutputTransport::QUIC;
        config.endpoint = { "127.0.0.1", port };
        config.quic_tls.ca_path = certificates.ca_certificate.string();
        config.quic_tls.server_name = "localhost";
        _output = nst::gateway::create_quic_output(
            config,
            [this](const std::string &message)
            {
                std::scoped_lock lock(_mutex);
                _diagnostics += message + '\n';
                _condition.notify_all();
            },
            [this](std::exception_ptr failure)
            {
                std::scoped_lock lock(_mutex);
                _failure = failure;
                _condition.notify_all();
            },
            std::move(request));
#ifdef NST_ENABLE_STATISTICS
        _output->SetStatistics(_statistics);
#endif
        _output->Start();
    }

    ~StreamOutput()
    {
        Stop();
    }

    void Stop()
    {
        _output->Stop();
        _output->Wait();
    }

    // Sends each payload of a well-formed container the way the gateway runtime forwards them
    bool Send(const std::vector<uint8_t> &packet)
    {
        bool sent = true;
        for(size_t cursor = sizeof(nst::ContainerHeader); cursor < packet.size();)
        {
            nst::PayloadHeader header{};
            REQUIRE(packet.size() - cursor >= sizeof(header));
            std::memcpy(&header, packet.data() + cursor, sizeof(header));
            cursor += sizeof(header);
            REQUIRE(packet.size() - cursor >= header.payload_size);
            sent = _output->Send(header.iana_id, header.payload_type_id, packet.data() + cursor, header.payload_size, "test input") == nst::gateway::Output::SendResult::SENT && sent;
            cursor += header.payload_size;
        }
        return sent;
    }

    // Hands the payloads of a well-formed container to the output together, the way the gateway runtime
    // forwards those of one datagram; returns how many the output sent
    size_t SendBatch(const std::vector<uint8_t> &packet)
    {
        std::vector<nst::gateway::Output::Payload> payloads;
        for(size_t cursor = sizeof(nst::ContainerHeader); cursor < packet.size();)
        {
            nst::PayloadHeader header{};
            REQUIRE(packet.size() - cursor >= sizeof(header));
            std::memcpy(&header, packet.data() + cursor, sizeof(header));
            cursor += sizeof(header);
            REQUIRE(packet.size() - cursor >= header.payload_size);
            payloads.push_back(nst::gateway::Output::Payload{ header.iana_id, header.payload_type_id, packet.data() + cursor, header.payload_size });
            cursor += header.payload_size;
        }
        return _output->SendBatch(payloads.data(), payloads.size(), "test input");
    }

#ifdef NST_ENABLE_STATISTICS
    uint64_t Counter(StatisticsCounter counter) const
    {
        return _statistics.Get(counter);
    }
#endif

    void WaitFor(std::string_view message, size_t count = 1)
    {
        std::unique_lock lock(_mutex);
        const bool arrived = _condition.wait_for(lock, 5s, [this, message, count] { return _failure || CountSubstring(_diagnostics, message) >= count; });
        if(_failure)
            std::rethrow_exception(_failure);
        if(!arrived)
            throw std::runtime_error("QUIC output diagnostic did not arrive: " + _diagnostics);
    }

private:
    std::mutex _mutex;
    std::condition_variable _condition;
    std::string _diagnostics;
    std::exception_ptr _failure;

#ifdef NST_ENABLE_STATISTICS
    nst::Statistics _statistics;
#endif
    // Destroy the output before its callbacks' synchronization state.
    std::unique_ptr<nst::gateway::Output> _output;
};

// Send raw bytes, including malformed framing that the production gateway rejects.
class RawQuicStream
{
public:
    RawQuicStream(const CertificateFiles &certificates, uint16_t port)
    {
        try
        {
            CheckStatus(MsQuicOpen2(&_api));
            const QUIC_REGISTRATION_CONFIG registration{ "nst_receiver_test", QUIC_EXECUTION_PROFILE_LOW_LATENCY };
            CheckStatus(_api->RegistrationOpen(&registration, &_registration));
            std::array<uint8_t, QUIC_ALPN.size()> alpn_storage{};
            std::copy(QUIC_ALPN.begin(), QUIC_ALPN.end(), alpn_storage.begin());
            QUIC_BUFFER alpn{ static_cast<uint32_t>(alpn_storage.size()), alpn_storage.data() };
            CheckStatus(_api->ConfigurationOpen(_registration, &alpn, 1, nullptr, 0, nullptr, &_configuration));
            const std::string ca = certificates.ca_certificate.string();
            QUIC_CREDENTIAL_CONFIG credentials{};
            credentials.Flags =
                static_cast<QUIC_CREDENTIAL_FLAGS>(QUIC_CREDENTIAL_FLAG_CLIENT | QUIC_CREDENTIAL_FLAG_SET_CA_CERTIFICATE_FILE | QUIC_CREDENTIAL_FLAG_USE_TLS_BUILTIN_CERTIFICATE_VALIDATION);
            credentials.CaCertificateFile = ca.c_str();
            CheckStatus(_api->ConfigurationLoadCredential(_configuration, &credentials));
            CheckStatus(_api->ConnectionOpen(_registration, &ConnectionCallback, this, &_connection));
            QUIC_ADDR address{};
            address.Ipv4.sin_family = AF_INET;
            address.Ipv4.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
            address.Ipv4.sin_port = htons(port);
            CheckStatus(_api->SetParam(_connection, QUIC_PARAM_CONN_REMOTE_ADDRESS, sizeof(address), &address));
            CheckStatus(_api->ConnectionStart(_connection, _configuration, QUIC_ADDRESS_FAMILY_INET, "localhost", port));
        }
        catch(...)
        {
            Cleanup();
            throw;
        }
    }

    ~RawQuicStream()
    {
        Cleanup();
    }

    void Send(std::vector<uint8_t> bytes)
    {
        WaitFor(_connected);
        _bytes = std::move(bytes);
        _buffer = { static_cast<uint32_t>(_bytes.size()), _bytes.data() };
        CheckStatus(_api->StreamOpen(_connection, QUIC_STREAM_OPEN_FLAG_NONE, &StreamCallback, this, &_stream));
        CheckStatus(_api->StreamSend(_stream, &_buffer, 1, static_cast<QUIC_SEND_FLAGS>(QUIC_SEND_FLAG_START | QUIC_SEND_FLAG_FIN), nullptr));
        WaitFor(_sendFinished);
    }

    void Close()
    {
        _api->ConnectionShutdown(_connection, QUIC_CONNECTION_SHUTDOWN_FLAG_NONE, 0);
        WaitFor(_shutdownComplete);
    }

    void SendAndClose(std::vector<uint8_t> bytes)
    {
        Send(std::move(bytes));
        Close();
    }

private:
    static void CheckStatus(QUIC_STATUS status)
    {
        if(QUIC_FAILED(status))
            throw std::runtime_error("raw QUIC stream operation failed: " + std::to_string(status));
    }

    void WaitFor(const bool &completed)
    {
        std::unique_lock lock(_mutex);
        if(!_condition.wait_for(lock, 5s, [&completed, this] { return completed || _shutdownComplete; }) || !completed)
            throw std::runtime_error("raw QUIC stream operation did not complete");
    }

    static QUIC_STATUS QUIC_API ConnectionCallback(HQUIC, void *context, QUIC_CONNECTION_EVENT *event)
    {
        auto &client = *static_cast<RawQuicStream *>(context);
        std::scoped_lock lock(client._mutex);
        if(event->Type == QUIC_CONNECTION_EVENT_CONNECTED)
            client._connected = true;
        else if(event->Type == QUIC_CONNECTION_EVENT_SHUTDOWN_COMPLETE)
            client._shutdownComplete = true;
        client._condition.notify_all();
        return QUIC_STATUS_SUCCESS;
    }

    static QUIC_STATUS QUIC_API StreamCallback(HQUIC, void *context, QUIC_STREAM_EVENT *event)
    {
        auto &client = *static_cast<RawQuicStream *>(context);
        if(event->Type == QUIC_STREAM_EVENT_SEND_SHUTDOWN_COMPLETE && event->SEND_SHUTDOWN_COMPLETE.Graceful)
        {
            std::scoped_lock lock(client._mutex);
            client._sendFinished = true;
            client._condition.notify_all();
        }
        return QUIC_STATUS_SUCCESS;
    }

    void Cleanup() noexcept
    {
        if(_api == nullptr)
            return;
        if(_connection != nullptr)
        {
            _api->ConnectionShutdown(_connection, QUIC_CONNECTION_SHUTDOWN_FLAG_SILENT, 0);
            // ConnectionClose completes callbacks even on an early test failure.
            _api->ConnectionClose(_connection);
        }
        if(_stream != nullptr)
            _api->StreamClose(_stream);
        if(_configuration != nullptr)
            _api->ConfigurationClose(_configuration);
        if(_registration != nullptr)
            _api->RegistrationClose(_registration);
        MsQuicClose(_api);
    }

    const QUIC_API_TABLE *_api = nullptr;
    HQUIC _registration = nullptr;
    HQUIC _configuration = nullptr;
    HQUIC _connection = nullptr;
    HQUIC _stream = nullptr;
    std::vector<uint8_t> _bytes;
    QUIC_BUFFER _buffer{};
    std::mutex _mutex;
    std::condition_variable _condition;
    bool _connected = false;
    bool _sendFinished = false;
    bool _shutdownComplete = false;
};

#endif

std::vector<std::vector<uint8_t>> CaptureDemo(const std::string &executable, bool aggregation, int standard_output)
{
    BoundSocket output = BindLoopback();
    std::vector<std::string> arguments{ "--host", "127.0.0.1", "--port", std::to_string(output.port) };
    if(aggregation)
        arguments.insert(arguments.end(), { "--system-uuid", std::string(SYSTEM_UUID_TEXT) });
    ChildProcess sender = Spawn(executable, arguments, -1, standard_output);
    // The demos emit a small bounded batch that fits in the receiver's queue.
    RequireSuccessfulExit(sender.WaitFor(10s));

    std::vector<std::vector<uint8_t>> packets;
    std::array<uint8_t, 65535> buffer{};
    for(;;)
    {
        pollfd descriptor{ output.descriptor.Get(), POLLIN, 0 };
        const int status = poll(&descriptor, 1, 100);
        if(status == 0)
            break;
        if(status < 0)
        {
            if(errno == EINTR)
                continue;
            throw std::runtime_error("demo output poll failed: " + std::string(strerror(errno)));
        }
        const ssize_t size = recv(output.descriptor.Get(), buffer.data(), buffer.size(), 0);
        if(size < 0)
        {
            if(errno == EINTR)
                continue;
            throw std::runtime_error("demo output receive failed: " + std::string(strerror(errno)));
        }
        packets.emplace_back(buffer.begin(), buffer.begin() + size);
    }
    return packets;
}

void CheckDemoPackets(const std::vector<std::vector<uint8_t>> &packets, bool aggregation, uint64_t device_id)
{
    size_t telemetry_count = 0;
    size_t manifest_count = 0;
    size_t raw_count = 0;
    std::set<int32_t> sensor_ids;
    std::set<uint8_t> markers;
    std::set<uint64_t> device_ids;
    for(const auto &packet : packets)
    {
        REQUIRE(packet.size() >= sizeof(nst::ContainerHeader));
        REQUIRE(std::memcmp(packet.data(), nst::NST_CONTAINER_ID.data(), nst::NST_CONTAINER_ID.size()) == 0);
        REQUIRE(packet[nst::NST_CONTAINER_ID.size()] == nst::CONTAINER_VERSION);
        size_t cursor = sizeof(nst::ContainerHeader);
        while(cursor < packet.size())
        {
            REQUIRE(packet.size() - cursor >= sizeof(nst::PayloadHeader));
            nst::PayloadHeader header{};
            std::memcpy(&header, packet.data() + cursor, sizeof(header));
            cursor += sizeof(header);
            REQUIRE(header.payload_size > 0);
            REQUIRE(header.payload_size <= packet.size() - cursor);
            if((header.iana_id == nst::IANA_OCP_ID && header.payload_type_id == nst::PAYLOAD_TYPE_TIMESERIES_V1)
                || (header.iana_id == nst::IANA_NVIDIA_ID && header.payload_type_id == nst::PAYLOAD_TYPE_AGGREGATE_TIMESERIES_V1))
                ++telemetry_count;
            else if(header.iana_id == nst::IANA_OCP_ID && header.payload_type_id == nst::PAYLOAD_TYPE_SENSOR_MANIFEST_V1)
                ++manifest_count;
            else if(header.iana_id == 12345)
                ++raw_count;
            cursor += header.payload_size;
        }
        ObserveDatagram(packet.data(), packet.size(), sensor_ids, markers, device_ids, aggregation);
    }
    CHECK(telemetry_count >= 10);
    CHECK(manifest_count > 0);
    CHECK(raw_count > 0);
    CHECK(sensor_ids.count(POWER_SENSOR_ID) == 1);
    CHECK(device_ids == std::set<uint64_t>{ device_id });
}

void ReplayReceiver(const std::vector<std::vector<uint8_t>> &packets, bool aggregation)
{
    // Wait for every payload because containers may carry several payload records.
    size_t payload_count = 0;
    for(const auto &packet : packets)
    {
        for(size_t cursor = sizeof(nst::ContainerHeader); cursor < packet.size();)
        {
            REQUIRE(packet.size() - cursor >= sizeof(nst::PayloadHeader));
            nst::PayloadHeader header{};
            std::memcpy(&header, packet.data() + cursor, sizeof(header));
            cursor += sizeof(header);
            REQUIRE(header.payload_size <= packet.size() - cursor);
            cursor += header.payload_size;
            ++payload_count;
        }
    }
    BoundSocket reservation = BindLoopback();
    const uint16_t port = reservation.port;
    reservation.descriptor.Close();
    Pipe log = CreatePipe();
    ChildProcess receiver = Spawn(STDBUF_EXECUTABLE_PATH, { "-oL", NSTENER_EXECUTABLE_PATH, "--host", "127.0.0.1", "--port", std::to_string(port) }, log.write.Get(), log.write.Get());
    log.write.Close();
    std::string diagnostics;
    WaitForMessage(log.read.Get(), diagnostics, "nstener listening");

    FileDescriptor sender(socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0));
    REQUIRE(sender.Get() >= 0);
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_port = htons(port);
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    for(const auto &packet : packets)
        REQUIRE(sendto(sender.Get(), packet.data(), packet.size(), 0, reinterpret_cast<const sockaddr *>(&address), sizeof(address)) == static_cast<ssize_t>(packet.size()));
    WaitForMessage(log.read.Get(), diagnostics, "  payload: iana_id=", payload_count);
    REQUIRE(kill(receiver.Pid(), SIGINT) == 0);
    RequireSuccessfulExit(receiver.WaitFor(5s));
    for(;;)
    {
        std::array<char, 1024> buffer{};
        const ssize_t size = read(log.read.Get(), buffer.data(), buffer.size());
        if(size == 0)
            break;
        if(size < 0)
        {
            if(errno == EINTR)
                continue;
            throw std::runtime_error("receiver output read failed: " + std::string(strerror(errno)));
        }
        diagnostics.append(buffer.data(), static_cast<size_t>(size));
    }
    INFO(diagnostics);
    CHECK(CountSubstring(diagnostics, "  payload: iana_id=") == payload_count);
    CHECK(diagnostics.find("total payloads:\t" + std::to_string(payload_count) + "\n") != std::string::npos);
    CHECK(diagnostics.find("FlatBuffer verify failed") == std::string::npos);
    CHECK(diagnostics.find("invalid payloads:\t0") != std::string::npos);
    for(const auto expected : { "InstanceReadingsArrayFloat64", "Snapshots: 1", "window (int16)" })
        CHECK(diagnostics.find(expected) != std::string::npos);
    if(aggregation)
    {
        CHECK(diagnostics.find("system_id=00112233-4455-6677-8899-aabbccddeeff") != std::string::npos);
        const size_t timeseries_count = CountSubstring(diagnostics, "  Timeseries: ");
        CHECK(timeseries_count > 0);
        CHECK(diagnostics.find("timeseries payloads:\t" + std::to_string(timeseries_count) + "\n") != std::string::npos);
    }
    else
        CHECK(diagnostics.find("aggregate payloads:\t0") != std::string::npos);
}

}

TEST_CASE("C and C++ demo UUID options produce telemetry accepted by nstener", "[core][integration][aggregate]")
{
    FileDescriptor null_output(open("/dev/null", O_WRONLY | O_CLOEXEC));
    REQUIRE(null_output.Get() >= 0);
    const std::vector<std::vector<std::string>> invalid_options{
        { "--system-uuid" },
        { "--system-uuid", "" },
        { "--system-uuid", "00112233445566778899aabbccddeeff" },
        { "--system-uuid", "00112233-4455-6677-8899-aabbccddeefg" },
        { "--system-uuid", std::string(SYSTEM_UUID_TEXT), "--system-uuid", std::string(SYSTEM_UUID_TEXT) },
    };
    for(const auto *executable : { API_DEMO_EXECUTABLE_PATH, API_DEMO_C_EXECUTABLE_PATH })
    {
        INFO("demo=" << executable);
        for(const auto &options : invalid_options)
        {
            CAPTURE(options);
            ChildProcess demo = Spawn(executable, options, null_output.Get(), null_output.Get());
            const int status = demo.WaitFor(5s);
            REQUIRE(WIFEXITED(status));
            CHECK(WEXITSTATUS(status) != 0);
        }
        for(const bool aggregation : { false, true })
        {
            INFO("aggregation=" << aggregation);
            const auto packets = CaptureDemo(executable, aggregation, null_output.Get());
            const auto device_id = std::string_view(executable) == API_DEMO_EXECUTABLE_PATH ? FIRST_SENDER_DEVICE_ID : SECOND_SENDER_DEVICE_ID;
            CheckDemoPackets(packets, aggregation, device_id);
            ReplayReceiver(packets, aggregation);
        }
    }
}

TEST_CASE("Gateway executable multiplexes C and C++ demo senders", "[gateway][integration]")
{
    for(const bool aggregation : { false, true })
    {
        INFO("aggregation=" << aggregation);
        BoundSocket output = BindLoopback();
        BoundSocket first_input = BindLoopback();
        BoundSocket second_input = BindLoopback();
        const uint16_t first_input_port = first_input.port;
        const uint16_t second_input_port = second_input.port;

        Pipe gateway_log = CreatePipe();
        std::vector<std::string> gateway_arguments{
            "--debug",
            "--output",
            "udp://" + Endpoint(output.port),
            "--input",
            Endpoint(first_input_port),
            "--input",
            Endpoint(second_input_port),
        };
        if(aggregation)
            gateway_arguments.insert(gateway_arguments.end(), { "--system-uuid", std::string(SYSTEM_UUID_TEXT) });
        ChildProcess gateway = Spawn(GATEWAY_EXECUTABLE_PATH, gateway_arguments, gateway_log.write.Get());
        gateway_log.write.Close();
        std::string diagnostics;
        ReleaseInputReservations(gateway_log.read.Get(), diagnostics, { &first_input, &second_input });
        diagnostics += WaitForGatewayInputs(gateway_log.read.Get(), 2);
        INFO(diagnostics);

        ChildProcess first_sender = Spawn(API_DEMO_EXECUTABLE_PATH, { "--host", "127.0.0.1", "--port", std::to_string(first_input_port) });
        ChildProcess second_sender = Spawn(API_DEMO_C_EXECUTABLE_PATH, { "--host", "127.0.0.1", "--port", std::to_string(second_input_port) });

        SendUdp(first_input_port, 1, FIRST_INPUT_MARKER);
        SendUdp(second_input_port, 1, SECOND_INPUT_MARKER);
        std::set<int32_t> sensor_ids;
        std::set<uint8_t> markers;
        std::set<uint64_t> device_ids;
        ReceiveBothSources(output.descriptor.Get(), sensor_ids, markers, device_ids, aggregation);
        CAPTURE(sensor_ids, markers, device_ids);
        CHECK(markers == std::set<uint8_t>{ FIRST_INPUT_MARKER, SECOND_INPUT_MARKER });
        CHECK(sensor_ids.count(POWER_SENSOR_ID) == 1);
        CHECK(device_ids == std::set<uint64_t>{ FIRST_SENDER_DEVICE_ID, SECOND_SENDER_DEVICE_ID });

        RequireSuccessfulExit(first_sender.WaitFor(5s));
        RequireSuccessfulExit(second_sender.WaitFor(5s));

        REQUIRE(kill(gateway.Pid(), SIGINT) == 0);
        RequireSuccessfulExit(gateway.WaitFor(5s));
    }
}

#ifndef NST_DISABLE_QUIC
TEST_CASE("Gateway executable multiplexes C and C++ demo senders over QUIC", "[gateway][integration][quic]")
{
    const CertificateFiles certificates = GenerateCertificates();
    for(const bool stream_mode : { false, true })
    {
        INFO("stream mode=" << stream_mode);
        for(const bool mutual_tls : { false, true })
        {
            INFO("mutual TLS=" << mutual_tls);
            for(const bool aggregation : { false, true })
            {
                INFO("aggregation=" << aggregation);
                QuicReceiver output(certificates, mutual_tls, 0, !stream_mode, {}, stream_mode);
                BoundSocket first_input = BindLoopback();
                BoundSocket second_input = BindLoopback();
                const uint16_t first_input_port = first_input.port;
                const uint16_t second_input_port = second_input.port;

                std::string output_uri = "quic://localhost:" + std::to_string(output.Port());
                if(stream_mode)
                {
                    output_uri += "?server_name=wrong.example&ca=" + nst::network::percent_encode(certificates.ca_certificate.string());
                    if(mutual_tls)
                        output_uri += "&cert=" + nst::network::percent_encode(certificates.client_certificate.string()) + "&key=" + nst::network::percent_encode(certificates.client_key.string());
                }
                std::vector<std::string> gateway_arguments{
                    "--debug",
                    "--output",
                    std::move(output_uri),
                    "--quic-server-name",
                    "localhost",
                    "--input",
                    Endpoint(first_input_port),
                    "--input",
                    Endpoint(second_input_port),
                };
                if(!stream_mode)
                    gateway_arguments.insert(gateway_arguments.end(), { "--quic-ca", certificates.ca_certificate.string() });
                if(!stream_mode || mutual_tls)
                    gateway_arguments.insert(gateway_arguments.end(), { "--quic-mode", stream_mode ? "stream" : "datagram" });
                if(aggregation)
                    gateway_arguments.insert(gateway_arguments.end(), { "--system-uuid", std::string(SYSTEM_UUID_TEXT) });
                if(mutual_tls && !stream_mode)
                {
                    gateway_arguments.insert(gateway_arguments.end(), { "--quic-client-cert", certificates.client_certificate.string(), "--quic-client-key", certificates.client_key.string() });
                }

                Pipe gateway_log = CreatePipe();
                ChildProcess gateway = Spawn(GATEWAY_EXECUTABLE_PATH, gateway_arguments, gateway_log.write.Get());
                gateway_log.write.Close();
                std::string diagnostics;
                ReleaseInputReservations(gateway_log.read.Get(), diagnostics, { &first_input, &second_input });
                diagnostics += WaitForGatewayInputs(gateway_log.read.Get(), 2, stream_mode ? " is ready with stream mode" : " is ready with MaxSendLength ");
                INFO(diagnostics);

                if(stream_mode)
                {
                    const auto large = OpaqueContainer(60000);
                    SendUdpPacket(first_input_port, large);
                    const auto received = output.WaitForPackets(1, 5s);
                    REQUIRE(received.size() == 1);
                    CHECK(received.front() == large);
                }
                else
                {
                    SendUdp(first_input_port, 2000);
                    WaitForMessage(gateway_log.read.Get(), diagnostics, "because QUIC MaxSendLength is");
                }

                ChildProcess first_sender = Spawn(API_DEMO_EXECUTABLE_PATH, { "--host", "127.0.0.1", "--port", std::to_string(first_input_port) });
                ChildProcess second_sender = Spawn(API_DEMO_C_EXECUTABLE_PATH, { "--host", "127.0.0.1", "--port", std::to_string(second_input_port) });

                SendUdp(first_input_port, 1, FIRST_INPUT_MARKER);
                SendUdp(second_input_port, 1, SECOND_INPUT_MARKER);
                std::set<int32_t> sensor_ids;
                std::set<uint8_t> markers;
                std::set<uint64_t> device_ids;
                ReceiveBothQuicSources(output, sensor_ids, markers, device_ids, aggregation);
                CAPTURE(sensor_ids, markers, device_ids);
                CHECK(markers == std::set<uint8_t>{ FIRST_INPUT_MARKER, SECOND_INPUT_MARKER });
                CHECK(sensor_ids.count(POWER_SENSOR_ID) == 1);
                CHECK(device_ids == std::set<uint64_t>{ FIRST_SENDER_DEVICE_ID, SECOND_SENDER_DEVICE_ID });

                CHECK(output.StreamCount() == (stream_mode ? 1 : 0));
                RequireSuccessfulExit(first_sender.WaitFor(5s));
                RequireSuccessfulExit(second_sender.WaitFor(5s));
                REQUIRE(kill(gateway.Pid(), SIGINT) == 0);
                RequireSuccessfulExit(gateway.WaitFor(5s));
            }
        }
    }

    {
        INFO("peer becomes available after the gateway starts");
        BoundSocket reserved_output = BindLoopback();
        const uint16_t output_port = reserved_output.port;
        BoundSocket input = BindLoopback();
        const uint16_t input_port = input.port;

        Pipe gateway_log = CreatePipe();
        ChildProcess gateway = Spawn(GATEWAY_EXECUTABLE_PATH,
            {
                "--debug",
                "--output",
                "quic://127.0.0.1:" + std::to_string(output_port),
                "--quic-mode",
                "datagram",
                "--quic-ca",
                certificates.ca_certificate.string(),
                "--quic-server-name",
                "localhost",
                "--input",
                Endpoint(input_port),
            },
            gateway_log.write.Get());
        gateway_log.write.Close();
        std::string diagnostics;
        ReleaseInputReservations(gateway_log.read.Get(), diagnostics, { &input });
        diagnostics += WaitForGatewayInputs(gateway_log.read.Get(), 1);

        SendUdp(input_port, 32);
        WaitForMessage(gateway_log.read.Get(), diagnostics, "because QUIC output is unavailable");

        reserved_output.descriptor.Close();
        QuicReceiver output(certificates, false, output_port);
        WaitForMessage(gateway_log.read.Get(), diagnostics, " is ready with MaxSendLength ");
        SendUdp(input_port, 32);
        const std::vector<std::vector<uint8_t>> datagrams = output.WaitForPackets(1, 8s);
        REQUIRE_FALSE(datagrams.empty());
        CHECK(datagrams.front() == OpaqueContainer(32));

        REQUIRE(kill(gateway.Pid(), SIGINT) == 0);
        RequireSuccessfulExit(gateway.WaitFor(5s));
    }

    {
        INFO("peer without DATAGRAM support is rejected");
        QuicReceiver output(certificates, false, 0, false);
        BoundSocket input = BindLoopback();
        const uint16_t input_port = input.port;

        Pipe gateway_log = CreatePipe();
        ChildProcess gateway = Spawn(GATEWAY_EXECUTABLE_PATH,
            {
                "--debug",
                "--output",
                "quic://127.0.0.1:" + std::to_string(output.Port()),
                "--quic-mode",
                "datagram",
                "--quic-ca",
                certificates.ca_certificate.string(),
                "--quic-server-name",
                "localhost",
                "--input",
                Endpoint(input_port),
            },
            gateway_log.write.Get());
        gateway_log.write.Close();
        std::string diagnostics;
        ReleaseInputReservations(gateway_log.read.Get(), diagnostics, { &input });
        diagnostics += WaitForGatewayInputs(gateway_log.read.Get(), 1, "did not negotiate DATAGRAM support");
        INFO(diagnostics);

        REQUIRE(kill(gateway.Pid(), SIGINT) == 0);
        RequireSuccessfulExit(gateway.WaitFor(5s));
    }
}

TEST_CASE("QUIC test receiver reports truncated stream tails at shutdown", "[gateway][integration][quic][stream][receiver]")
{
    const auto certificates = GenerateCertificates();
    const auto complete = OpaqueContainer(20);
    std::vector<std::vector<uint8_t>> truncated{
        { 'T' },
        { 'T', 'E', 'L' }
    };
    for(const size_t tail_size : { size_t{ 1 }, sizeof(nst::PayloadHeader) - 1, sizeof(nst::PayloadHeader), sizeof(nst::PayloadHeader) + 10 })
    {
        auto bytes = complete;
        bytes.insert(bytes.end(), complete.begin() + sizeof(nst::ContainerHeader), complete.begin() + sizeof(nst::ContainerHeader) + tail_size);
        truncated.push_back(std::move(bytes));
    }
    for(const auto &bytes : truncated)
    {
        CAPTURE(bytes.size());
        QuicReceiver receiver(certificates, false, 0, false, {}, true);
        RawQuicStream sender(certificates, receiver.Port());
        sender.SendAndClose(bytes);
        REQUIRE_THROWS_WITH(receiver.WaitForPackets(2, 5s), "truncated QUIC stream container");
        REQUIRE_THROWS_WITH(receiver.CheckFailure(), "truncated QUIC stream container");
    }

    // A complete payload followed by FIN must still be accepted.
    QuicReceiver receiver(certificates, false, 0, false, {}, true);
    RawQuicStream sender(certificates, receiver.Port());
    sender.SendAndClose(complete);
    CHECK(receiver.WaitForPackets(1, 5s) == std::vector<std::vector<uint8_t>>{ complete });
    CHECK_NOTHROW(receiver.CheckFailure());
}

TEST_CASE("Gateway QUIC stream frames each payload and reconnects", "[gateway][integration][quic][stream]")
{
    const auto certificates = GenerateCertificates();
    QuicReceiver receiver(certificates, false, 0, false, {}, true);
    StreamOutput output(certificates, receiver.Port());
    output.WaitFor(" is ready with stream mode");

    const auto first = OpaqueContainer(1, FIRST_INPUT_MARKER);
    const auto second = OpaqueContainer(65535, SECOND_INPUT_MARKER);
    auto multiple = first;
    multiple.insert(multiple.end(), second.begin() + sizeof(nst::ContainerHeader), second.end());

    REQUIRE(output.Send(multiple));
    const auto third = OpaqueContainer(20, 0x33);
    REQUIRE(output.Send(third));
    auto packets = receiver.WaitForPackets(3, 5s);
    REQUIRE(packets.size() == 3);
    CHECK(packets == std::vector<std::vector<uint8_t>>{ first, second, third });
    CHECK(receiver.StreamCount() == 1);

    receiver.CancelNextStreamReceive();
    REQUIRE(output.Send(OpaqueContainer(100, 0x44)));
    output.WaitFor("QUIC stream was closed");
    output.WaitFor(" is ready with stream mode", 2);
    const auto after_reconnect = OpaqueContainer(30, 0x55);
    REQUIRE(output.Send(after_reconnect));
    packets = receiver.WaitForPackets(4, 5s);
    REQUIRE(packets.size() == 4);
    CHECK(packets.back() == after_reconnect);
    CHECK(receiver.StreamCount() == 2);
#ifdef NST_ENABLE_STATISTICS
    CHECK(output.Counter(NST_STATISTICS_SEND_FAILURES) == 0);
    CHECK(output.Counter(NST_STATISTICS_PACKETS_SENT) == 5);
    CHECK(output.Counter(NST_STATISTICS_CONNECTIONS_ESTABLISHED) == 2);
    CHECK(output.Counter(NST_STATISTICS_CONNECTIONS_CLOSED) == 1);
    output.Stop();
    CHECK(output.Counter(NST_STATISTICS_CONNECTIONS_CLOSED) == 2);
#endif
}

TEST_CASE("Gateway QUIC stream bounds queued data and stops with pending sends", "[gateway][integration][quic][stream]")
{
    const auto certificates = GenerateCertificates();
    QuicReceiver receiver(certificates, false, 0, false, {}, true, true);
    StreamOutput output(certificates, receiver.Port());
    output.WaitFor(" is ready with stream mode");
    const auto packet = OpaqueContainer(60000);
    size_t accepted = 0;
    constexpr size_t MAXIMUM_ATTEMPTS = 256;
    while(accepted < MAXIMUM_ATTEMPTS && output.Send(packet))
        ++accepted;
    REQUIRE(accepted > 0);
    REQUIRE(accepted < MAXIMUM_ATTEMPTS);
    // At most the initial receive window can be acknowledged while reads
    // are disabled, in addition to the four MiB retained send queue.
    CHECK(accepted * packet.size() <= 5U * 1024U * 1024U);
    output.WaitFor("QUIC send queue reached 4 MiB");
#ifdef NST_ENABLE_STATISTICS
    CHECK(output.Counter(NST_STATISTICS_PACKETS_SENT) == accepted);
    CHECK(output.Counter(NST_STATISTICS_BYTES_SENT) == accepted * packet.size());
    CHECK(output.Counter(NST_STATISTICS_SEND_FAILURES) == 1);
#endif

    SECTION("draining the queue preserves the stream and accepts later data")
    {
        receiver.ResumeStreamReads();
        const auto packets = receiver.WaitForPackets(accepted, 5s);
        REQUIRE(packets.size() == accepted);
        for(const auto &received : packets)
            REQUIRE(received == packet);
        const auto later = OpaqueContainer(1, 0x66);
        REQUIRE(output.Send(later));
        const auto complete = receiver.WaitForPackets(accepted + 1, 5s);
        REQUIRE(complete.size() == accepted + 1);
        CHECK(complete.back() == later);
        CHECK(receiver.StreamCount() == 1);
    }

    SECTION("shutdown cancels pending sends without waiting for the peer")
    {
        const auto started = std::chrono::steady_clock::now();
        output.Stop();
        CHECK(std::chrono::steady_clock::now() - started < 5s);
#ifdef NST_ENABLE_STATISTICS
        CHECK(output.Counter(NST_STATISTICS_ASYNC_SEND_FAILURES) > 0);
        CHECK(output.Counter(NST_STATISTICS_PACKETS_SENT) == accepted);
        CHECK(output.Counter(NST_STATISTICS_CONNECTIONS_CLOSED) == 1);
#endif
    }
}

TEST_CASE("Gateway QUIC stream sends the payloads of a batch together or not at all", "[gateway][integration][quic][stream]")
{
    const auto certificates = GenerateCertificates();
    QuicReceiver receiver(certificates, false, 0, false, {}, true, true);
    StreamOutput output(certificates, receiver.Port());
    output.WaitFor(" is ready with stream mode");

    // One container with three payloads that differ in size and content
    const auto first = OpaqueContainer(30000, 0xa1);
    const auto second = OpaqueContainer(1, 0xb2);
    const auto third = OpaqueContainer(29000, 0xc3);
    auto batch = first;
    batch.insert(batch.end(), second.begin() + sizeof(nst::ContainerHeader), second.end());
    batch.insert(batch.end(), third.begin() + sizeof(nst::ContainerHeader), third.end());

    // The receiver does not read, so the send queue fills until it refuses a batch
    size_t accepted = 0;
    size_t sent = 3;
    constexpr size_t MAXIMUM_ATTEMPTS = 256;
    while(accepted < MAXIMUM_ATTEMPTS && (sent = output.SendBatch(batch)) == 3)
        ++accepted;
    REQUIRE(accepted > 0);
    REQUIRE(accepted < MAXIMUM_ATTEMPTS);
    // The refused batch is dropped whole: none of its payloads is reported as sent, each is reported as dropped
    CHECK(sent == 0);
    output.WaitFor("QUIC send queue reached 4 MiB");
    output.WaitFor("because the QUIC send failed", 3);
#ifdef NST_ENABLE_STATISTICS
    // Every payload counts as the container it is when it is sent by itself
    CHECK(output.Counter(NST_STATISTICS_PACKETS_SENT) == 3 * accepted);
    CHECK(output.Counter(NST_STATISTICS_BYTES_SENT) == accepted * (first.size() + second.size() + third.size()));
    CHECK(output.Counter(NST_STATISTICS_SEND_FAILURES) == 3);
#endif

    // The accepted batches arrive complete and in order, and nothing of the refused one among them
    receiver.ResumeStreamReads();
    auto packets = receiver.WaitForPackets(3 * accepted, 5s);
    REQUIRE(packets.size() == 3 * accepted);
    for(size_t index = 0; index < packets.size(); ++index)
    {
        CAPTURE(index);
        REQUIRE(packets[index] == (index % 3 == 0 ? first : index % 3 == 1 ? second : third));
    }
    const auto later = OpaqueContainer(5, 0xd4);
    REQUIRE(output.Send(later));
    packets = receiver.WaitForPackets(3 * accepted + 1, 5s);
    REQUIRE(packets.size() == 3 * accepted + 1);
    CHECK(packets.back() == later);
    CHECK(receiver.StreamCount() == 1);
#ifdef NST_ENABLE_STATISTICS
    CHECK(output.Counter(NST_STATISTICS_PACKETS_SENT) == 3 * accepted + 1);
    CHECK(output.Counter(NST_STATISTICS_SEND_FAILURES) == 3);
#endif
}

TEST_CASE("Gateway QUIC stream handles unavailable peers and missing stream support", "[gateway][integration][quic][stream]")
{
    const auto certificates = GenerateCertificates();
    SECTION("peer becomes available after startup")
    {
        auto reservation = BindLoopback();
        const uint16_t port = reservation.port;
        StreamOutput output(certificates, port);
        const auto packet = OpaqueContainer(20);
        CHECK_FALSE(output.Send(packet));
        output.WaitFor("because QUIC output is unavailable");
        reservation.descriptor.Close();
        QuicReceiver receiver(certificates, false, port, false, {}, true);
        output.WaitFor(" is ready with stream mode");
        REQUIRE(output.Send(packet));
        const auto packets = receiver.WaitForPackets(1, 5s);
        REQUIRE(packets.size() == 1);
        CHECK(packets.front() == packet);
    }
    SECTION("DATAGRAM support does not substitute for stream support")
    {
        QuicReceiver receiver(certificates, false);
        StreamOutput output(certificates, receiver.Port());
        output.WaitFor("QUIC stream start failed");
        CHECK_FALSE(output.Send(OpaqueContainer(20)));
        CHECK(receiver.WaitForPackets(1, 100ms).empty());
    }
}

TEST_CASE("Gateway library dispatches its cached manifest over QUIC", "[gateway][integration][quic][manifest]")
{
    const bool stream_mode = GENERATE(false, true);
    const CertificateFiles certificates = GenerateCertificates();
    QuicReceiver output(certificates, false, 0, !stream_mode, {}, stream_mode);
    BoundSocket input = BindLoopback();
    const uint16_t input_port = input.port;
    input.descriptor.Close();

    nst_gateway_t *raw = nullptr;
    REQUIRE(nst_gateway_create(&raw) == NST_GATEWAY_STATUS_OK);
    std::unique_ptr<nst_gateway_t, decltype(&nst_gateway_destroy)> gateway(raw, &nst_gateway_destroy);
    const std::string uri = "quic://localhost:" + std::to_string(output.Port());
    REQUIRE(nst_gateway_set_output_uri(gateway.get(), uri.c_str()) == NST_GATEWAY_STATUS_OK);
    REQUIRE(nst_gateway_set_quic_mode(gateway.get(), stream_mode ? NST_GATEWAY_QUIC_MODE_STREAM : NST_GATEWAY_QUIC_MODE_DATAGRAM) == NST_GATEWAY_STATUS_OK);
    REQUIRE(nst_gateway_set_quic_tls(gateway.get(), certificates.ca_certificate.c_str(), nullptr, nullptr, "localhost") == NST_GATEWAY_STATUS_OK);
    REQUIRE(nst_gateway_add_input(gateway.get(), "127.0.0.1", input_port) == NST_GATEWAY_STATUS_OK);
    QuicReadySignal ready;
    REQUIRE(nst_gateway_set_log_callback(gateway.get(), &CaptureQuicReady, &ready) == NST_GATEWAY_STATUS_OK);
    REQUIRE(nst_gateway_start(gateway.get()) == NST_GATEWAY_STATUS_OK);
    {
        std::unique_lock lock(ready.mutex);
        REQUIRE(ready.condition.wait_for(lock, 5s, [&ready] { return ready.ready; }));
    }

    const int32_t input_count = stream_mode ? 2 : 1;
    const int32_t sensors_per_input = stream_mode ? 1000 : 1;
    for(int32_t index = 0; index < input_count; ++index)
    {
        const auto upstream = BuildManifestDatagram(POWER_SENSOR_ID + index * sensors_per_input, sensors_per_input);
        SendUdpPacket(input_port, upstream);
        const auto forwarded = output.WaitForPackets(static_cast<size_t>(index + 1), 5s);
        REQUIRE(forwarded.size() >= static_cast<size_t>(index + 1));
        CHECK(forwarded[index] == upstream);
    }

    REQUIRE(nst_gateway_dispatch_cached_manifest(gateway.get()) == NST_GATEWAY_STATUS_OK);
    std::set<int32_t> sensor_ids;
    const auto expected_sensors = static_cast<size_t>(input_count * sensors_per_input);
    size_t received_count = static_cast<size_t>(input_count);
    size_t manifest_bytes = 0;
    while(sensor_ids.size() < expected_sensors)
    {
        const auto dispatched = output.WaitForPackets(++received_count, 5s);
        REQUIRE(dispatched.size() >= received_count);
        const auto &packet = dispatched[received_count - 1];
        REQUIRE(packet.size() >= sizeof(nst::ContainerHeader) + sizeof(nst::PayloadHeader));
        nst::PayloadHeader header{};
        std::memcpy(&header, packet.data() + sizeof(nst::ContainerHeader), sizeof(header));
        CHECK(header.payload_type_id == nst::PAYLOAD_TYPE_SENSOR_MANIFEST_V1);
        CHECK(packet.size() == sizeof(nst::ContainerHeader) + sizeof(header) + header.payload_size);
        std::vector<uint8_t> aligned;
        const auto *manifest = VerifyPayload<protocol::SensorManifest>(packet.data() + sizeof(nst::ContainerHeader) + sizeof(header), header.payload_size, aligned);
        REQUIRE(manifest != nullptr);
        REQUIRE(manifest->sensors() != nullptr);
        for(const auto *sensor : *manifest->sensors())
        {
            REQUIRE(sensor_ids.insert(sensor->sensor_id()).second);
            CHECK(sensor->device_uuidv8()->device_id() == FIRST_SENDER_DEVICE_ID);
        }
        manifest_bytes += packet.size();
    }
#ifdef NST_ENABLE_STATISTICS
    uint64_t value = 0;
    REQUIRE(nst_gateway_get_statistics_counter(gateway.get(), NST_STATISTICS_PACKETS_FORWARDED, &value) == NST_GATEWAY_STATUS_OK);
    CHECK(value == static_cast<uint64_t>(input_count));
    REQUIRE(nst_gateway_get_statistics_counter(gateway.get(), NST_STATISTICS_PACKETS_SENT, &value) == NST_GATEWAY_STATUS_OK);
    CHECK(value == received_count);
    REQUIRE(nst_gateway_get_statistics_counter(gateway.get(), NST_STATISTICS_CONNECTIONS_ESTABLISHED, &value) == NST_GATEWAY_STATUS_OK);
    CHECK(value == 1);
#endif
    CHECK(sensor_ids.size() == expected_sensors);
    CHECK(*sensor_ids.begin() == POWER_SENSOR_ID);
    CHECK(*sensor_ids.rbegin() == POWER_SENSOR_ID + static_cast<int32_t>(expected_sensors) - 1);
    if(stream_mode)
    {
        CHECK(manifest_bytes > 65536);
        CHECK(received_count > static_cast<size_t>(input_count + 1));
        CHECK(output.StreamCount() == 1);
    }

    CHECK(nst_gateway_stop(gateway.get()) == NST_GATEWAY_STATUS_OK);
    CHECK(nst_gateway_wait(gateway.get()) == NST_GATEWAY_STATUS_OK);
}

TEST_CASE("Gateway sends its cached manifest each time the QUIC connection becomes ready", "[gateway][integration][quic][manifest]")
{
    const bool stream_mode = GENERATE(false, true);
    const CertificateFiles certificates = GenerateCertificates();
    // The collector's port is held by a plain UDP socket, so the gateway cannot connect yet.
    auto reservation = BindLoopback();
    const uint16_t collector_port = reservation.port;
    BoundSocket input = BindLoopback();
    const uint16_t input_port = input.port;
    input.descriptor.Close();

    GatewayLog log; // before the gateway: its destructor joins the threads that log into it
    nst_gateway_t *raw = nullptr;
    REQUIRE(nst_gateway_create(&raw) == NST_GATEWAY_STATUS_OK);
    std::unique_ptr<nst_gateway_t, decltype(&nst_gateway_destroy)> gateway(raw, &nst_gateway_destroy);
    const std::string uri = "quic://localhost:" + std::to_string(collector_port);
    REQUIRE(nst_gateway_set_output_uri(gateway.get(), uri.c_str()) == NST_GATEWAY_STATUS_OK);
    REQUIRE(nst_gateway_set_quic_mode(gateway.get(), stream_mode ? NST_GATEWAY_QUIC_MODE_STREAM : NST_GATEWAY_QUIC_MODE_DATAGRAM) == NST_GATEWAY_STATUS_OK);
    REQUIRE(nst_gateway_set_quic_tls(gateway.get(), certificates.ca_certificate.c_str(), nullptr, nullptr, "localhost") == NST_GATEWAY_STATUS_OK);
    REQUIRE(nst_gateway_add_input(gateway.get(), "127.0.0.1", input_port) == NST_GATEWAY_STATUS_OK);
    REQUIRE(nst_gateway_set_log_callback(gateway.get(), &CaptureGatewayLog, &log) == NST_GATEWAY_STATUS_OK);
    REQUIRE(nst_gateway_start(gateway.get()) == NST_GATEWAY_STATUS_OK);

    // The producers' manifest arrives while no collector is connected: forwarding drops it, the cache keeps it.
    SendUdpPacket(input_port, BuildManifestDatagram(POWER_SENSOR_ID, 3));
    REQUIRE(log.WaitFor("because QUIC output is unavailable", 1, 5s));
    const std::set<int32_t> expected{ POWER_SENSOR_ID, POWER_SENSOR_ID + 1, POWER_SENSOR_ID + 2 };
    reservation.descriptor.Close();

    QuicReceiver collector(certificates, false, collector_port, !stream_mode, {}, stream_mode);
    auto packets = collector.WaitForPackets(1, 10s);
    REQUIRE(packets.size() >= 1);
    CHECK(ManifestSensorIds(packets.front()) == expected);

    if(stream_mode)
    {
        // The collector drops the stream: the reconnect gets the cache again, with nothing new from the producers.
        collector.CancelNextStreamReceive();
        SendUdp(input_port, 100, 0x44);
        REQUIRE(log.WaitFor(" is ready with stream mode", 2, 10s));
        packets = collector.WaitForPackets(2, 10s);
        REQUIRE(packets.size() >= 2);
        CHECK(ManifestSensorIds(packets[1]) == expected);

        // Telemetry resumes after the replay.
        SendUdpPacket(input_port, BuildTimeseriesDatagram());
        packets = collector.WaitForPackets(3, 10s);
        REQUIRE(packets.size() >= 3);
        CHECK(PayloadTypeId(packets[2]) == nst::PAYLOAD_TYPE_TIMESERIES_V1);
    }

    CHECK(nst_gateway_stop(gateway.get()) == NST_GATEWAY_STATUS_OK);
    CHECK(nst_gateway_wait(gateway.get()) == NST_GATEWAY_STATUS_OK);
}

TEST_CASE("Gateway replays the newest cached manifest after a reconnect", "[gateway][integration][quic][manifest]")
{
    const CertificateFiles certificates = GenerateCertificates();
    auto reservation = BindLoopback();
    const uint16_t collector_port = reservation.port;
    BoundSocket input = BindLoopback();
    const uint16_t input_port = input.port;
    input.descriptor.Close();

    GatewayLog log;
    nst_gateway_t *raw = nullptr;
    REQUIRE(nst_gateway_create(&raw) == NST_GATEWAY_STATUS_OK);
    std::unique_ptr<nst_gateway_t, decltype(&nst_gateway_destroy)> gateway(raw, &nst_gateway_destroy);
    const std::string uri = "quic://localhost:" + std::to_string(collector_port);
    REQUIRE(nst_gateway_set_output_uri(gateway.get(), uri.c_str()) == NST_GATEWAY_STATUS_OK);
    REQUIRE(nst_gateway_set_quic_mode(gateway.get(), NST_GATEWAY_QUIC_MODE_STREAM) == NST_GATEWAY_STATUS_OK);
    REQUIRE(nst_gateway_set_quic_tls(gateway.get(), certificates.ca_certificate.c_str(), nullptr, nullptr, "localhost") == NST_GATEWAY_STATUS_OK);
    REQUIRE(nst_gateway_add_input(gateway.get(), "127.0.0.1", input_port) == NST_GATEWAY_STATUS_OK);
    REQUIRE(nst_gateway_set_log_callback(gateway.get(), &CaptureGatewayLog, &log) == NST_GATEWAY_STATUS_OK);
    REQUIRE(nst_gateway_start(gateway.get()) == NST_GATEWAY_STATUS_OK);

    // Manifest A: three sensors in watts, cached while no collector is connected.
    constexpr std::string_view UNAVAILABLE = "because QUIC output is unavailable";
    const std::set<int32_t> first_ids{ POWER_SENSOR_ID, POWER_SENSOR_ID + 1, POWER_SENSOR_ID + 2 };
    SendUdpPacket(input_port, BuildManifestDatagram(POWER_SENSOR_ID, 3, protocol::PLDMSensorUnits_Watts));
    REQUIRE(log.WaitFor(UNAVAILABLE, 1, 5s));
    reservation.descriptor.Close();

    {
        QuicReceiver collector(certificates, false, collector_port, false, {}, true);
        const auto packets = collector.WaitForPackets(1, 10s);
        REQUIRE(packets.size() >= 1);
        CHECK(ManifestSensorIds(packets.front()) == first_ids);
        CHECK(ManifestUnits(packets.front()) == std::set{ protocol::PLDMSensorUnits_Watts });
        collector.Disconnect();
        REQUIRE(log.WaitFor("QUIC peer requested shutdown", 1, 10s));
    }

    // Manifest B while disconnected: the same device describes the three sensors again in amps and adds two more.
    // The gateway can reject a send on the closing connection before clearing the output peer. Retry until it reports the peer absent.
    const std::set<int32_t> second_ids{ POWER_SENSOR_ID, POWER_SENSOR_ID + 1, POWER_SENSOR_ID + 2, POWER_SENSOR_ID + 3, POWER_SENSOR_ID + 4 };
    const auto manifest_b = BuildManifestDatagram(POWER_SENSOR_ID, 5, protocol::PLDMSensorUnits_Amps);
    const auto deadline = std::chrono::steady_clock::now() + 5s;
    for(size_t drop_count = 2; log.Count(UNAVAILABLE) < 2; ++drop_count)
    {
        const auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - std::chrono::steady_clock::now());
        REQUIRE(remaining > 0ms);
        SendUdpPacket(input_port, manifest_b);
        REQUIRE(log.WaitFor("-byte payload from input", drop_count, remaining));
    }

    // The first payload to the restarted collector contains the updated cache.
    QuicReceiver collector(certificates, false, collector_port, false, {}, true);
    REQUIRE(log.WaitFor(" is ready with stream mode", 2, 10s));
    auto packets = collector.WaitForPackets(1, 10s);
    REQUIRE(packets.size() >= 1);
    CHECK(PayloadTypeId(packets.front()) == nst::PAYLOAD_TYPE_SENSOR_MANIFEST_V1);
    CHECK(ManifestSensorIds(packets.front()) == second_ids);
    CHECK(ManifestUnits(packets.front()) == std::set{ protocol::PLDMSensorUnits_Amps });

    SendUdpPacket(input_port, BuildTimeseriesDatagram());
    packets = collector.WaitForPackets(2, 10s);
    REQUIRE(packets.size() >= 2);
    CHECK(PayloadTypeId(packets[1]) == nst::PAYLOAD_TYPE_TIMESERIES_V1);
    for(size_t index = 1; index < packets.size(); ++index)
        CHECK(PayloadTypeId(packets[index]) != nst::PAYLOAD_TYPE_SENSOR_MANIFEST_V1);

    CHECK(nst_gateway_stop(gateway.get()) == NST_GATEWAY_STATUS_OK);
    CHECK(nst_gateway_wait(gateway.get()) == NST_GATEWAY_STATUS_OK);
}

TEST_CASE("Gateway sends no manifest on connect while its cache is empty", "[gateway][integration][quic][manifest]")
{
    const bool stream_mode = GENERATE(false, true);
    const CertificateFiles certificates = GenerateCertificates();
    QuicReceiver collector(certificates, false, 0, !stream_mode, {}, stream_mode);
    BoundSocket input = BindLoopback();
    const uint16_t input_port = input.port;
    input.descriptor.Close();

    GatewayLog log;
    nst_gateway_t *raw = nullptr;
    REQUIRE(nst_gateway_create(&raw) == NST_GATEWAY_STATUS_OK);
    std::unique_ptr<nst_gateway_t, decltype(&nst_gateway_destroy)> gateway(raw, &nst_gateway_destroy);
    const std::string uri = "quic://localhost:" + std::to_string(collector.Port());
    REQUIRE(nst_gateway_set_output_uri(gateway.get(), uri.c_str()) == NST_GATEWAY_STATUS_OK);
    REQUIRE(nst_gateway_set_quic_mode(gateway.get(), stream_mode ? NST_GATEWAY_QUIC_MODE_STREAM : NST_GATEWAY_QUIC_MODE_DATAGRAM) == NST_GATEWAY_STATUS_OK);
    REQUIRE(nst_gateway_set_quic_tls(gateway.get(), certificates.ca_certificate.c_str(), nullptr, nullptr, "localhost") == NST_GATEWAY_STATUS_OK);
    REQUIRE(nst_gateway_add_input(gateway.get(), "127.0.0.1", input_port) == NST_GATEWAY_STATUS_OK);
    REQUIRE(nst_gateway_set_log_callback(gateway.get(), &CaptureGatewayLog, &log) == NST_GATEWAY_STATUS_OK);
    REQUIRE(nst_gateway_start(gateway.get()) == NST_GATEWAY_STATUS_OK);

    // The collector is connected before any producer has sent a manifest: nothing to replay, nothing to log.
    REQUIRE(log.WaitFor(" is ready with ", 1, 10s));
    CHECK(log.Count("cached manifest not sent on connect") == 0);

    // Telemetry is forwarded live and is the first payload the collector sees.
    SendUdpPacket(input_port, BuildTimeseriesDatagram());
    auto packets = collector.WaitForPackets(1, 10s);
    REQUIRE(packets.size() >= 1);
    CHECK(PayloadTypeId(packets.front()) == nst::PAYLOAD_TYPE_TIMESERIES_V1);
    for(const std::vector<uint8_t> &packet : packets)
        CHECK(PayloadTypeId(packet) != nst::PAYLOAD_TYPE_SENSOR_MANIFEST_V1);

    // The producers' first manifest is forwarded live, and telemetry carries on after it.
    const std::set<int32_t> expected{ POWER_SENSOR_ID, POWER_SENSOR_ID + 1, POWER_SENSOR_ID + 2 };
    SendUdpPacket(input_port, BuildManifestDatagram(POWER_SENSOR_ID, 3));
    packets = collector.WaitForPackets(2, 10s);
    REQUIRE(packets.size() >= 2);
    CHECK(ManifestSensorIds(packets[1]) == expected);
    SendUdpPacket(input_port, BuildTimeseriesDatagram());
    packets = collector.WaitForPackets(3, 10s);
    REQUIRE(packets.size() >= 3);
    CHECK(PayloadTypeId(packets[2]) == nst::PAYLOAD_TYPE_TIMESERIES_V1);

    CHECK(log.Count("cached manifest not sent on connect") == 0);
    CHECK(log.Count("-byte payload from input") == 0); // nothing was dropped on the way

    CHECK(nst_gateway_stop(gateway.get()) == NST_GATEWAY_STATUS_OK);
    CHECK(nst_gateway_wait(gateway.get()) == NST_GATEWAY_STATUS_OK);
}

TEST_CASE("Gateway never sends an older cached manifest after a newer live one", "[gateway][integration][quic][manifest]")
{
    // The replay runs on the transport's ready callback, right after the " is ready" log line, and a 3000-sensor
    // cache keeps it busy for tens of milliseconds (three stream batches). A producer manifest fed on that log line
    // therefore lands while the replay is in flight. Both orders the dispatch lock allows are correct: either the
    // replay sends the old cache and the live manifest follows, or the live manifest is cached and sent first and
    // the replay then carries it too. A replay of the older snapshot after the live update would put stale units
    // last for the updated sensor and omit the new sensors from the last manifest.
    const CertificateFiles certificates = GenerateCertificates();
    auto reservation = BindLoopback();
    const uint16_t collector_port = reservation.port;
    BoundSocket input = BindLoopback();
    const uint16_t input_port = input.port;
    input.descriptor.Close();

    GatewayLog log;
    nst_gateway_t *raw = nullptr;
    REQUIRE(nst_gateway_create(&raw) == NST_GATEWAY_STATUS_OK);
    std::unique_ptr<nst_gateway_t, decltype(&nst_gateway_destroy)> gateway(raw, &nst_gateway_destroy);
    const std::string uri = "quic://localhost:" + std::to_string(collector_port);
    REQUIRE(nst_gateway_set_output_uri(gateway.get(), uri.c_str()) == NST_GATEWAY_STATUS_OK);
    REQUIRE(nst_gateway_set_quic_mode(gateway.get(), NST_GATEWAY_QUIC_MODE_STREAM) == NST_GATEWAY_STATUS_OK);
    REQUIRE(nst_gateway_set_quic_tls(gateway.get(), certificates.ca_certificate.c_str(), nullptr, nullptr, "localhost") == NST_GATEWAY_STATUS_OK);
    REQUIRE(nst_gateway_add_input(gateway.get(), "127.0.0.1", input_port) == NST_GATEWAY_STATUS_OK);
    REQUIRE(nst_gateway_set_log_callback(gateway.get(), &CaptureGatewayLog, &log) == NST_GATEWAY_STATUS_OK);
    REQUIRE(nst_gateway_start(gateway.get()) == NST_GATEWAY_STATUS_OK);

    // 3000 cached sensors, six manifests of 500, all dropped by the forwarding path while the collector is away.
    constexpr int32_t CACHED_SENSOR_COUNT = 3000;
    constexpr int32_t SENSORS_PER_MANIFEST = 500;
    std::set<int32_t> cached_ids;
    for(int32_t first = POWER_SENSOR_ID; first < POWER_SENSOR_ID + CACHED_SENSOR_COUNT; first += SENSORS_PER_MANIFEST)
    {
        SendUdpPacket(input_port, BuildManifestDatagram(first, SENSORS_PER_MANIFEST, protocol::PLDMSensorUnits_Watts));
        for(int32_t id = first; id < first + SENSORS_PER_MANIFEST; ++id)
            cached_ids.insert(id);
    }
    REQUIRE(log.WaitFor("because QUIC output is unavailable", CACHED_SENSOR_COUNT / SENSORS_PER_MANIFEST, 5s));
    reservation.descriptor.Close();

    // Update the last cached sensor from the same device and add two new sensors.
    const int32_t updated_id = POWER_SENSOR_ID + CACHED_SENSOR_COUNT - 1;
    const std::set<int32_t> new_ids{ updated_id + 1, updated_id + 2 };
    QuicReceiver collector(certificates, false, collector_port, false, {}, true);
    REQUIRE(log.WaitFor(" is ready with stream mode", 1, 10s));
    SendUdpPacket(input_port, BuildManifestDatagram(updated_id, 3, protocol::PLDMSensorUnits_Amps));

    std::set<int32_t> all_ids = cached_ids;
    all_ids.insert(new_ids.begin(), new_ids.end());
    auto packets = ReceiveManifestsNaming(collector, all_ids, 15s);
    size_t manifest_count = 0;
    std::set<int32_t> last_manifest_ids;
    std::set<protocol::PLDMSensorUnits> updated_sensor_units;
    for(const std::vector<uint8_t> &packet : packets)
    {
        if(PayloadTypeId(packet) != nst::PAYLOAD_TYPE_SENSOR_MANIFEST_V1)
            continue;
        ++manifest_count;
        last_manifest_ids = ManifestSensorIds(packet);
        if(last_manifest_ids.count(updated_id) != 0)
            updated_sensor_units = ManifestUnits(packet, updated_id);
    }
    CAPTURE(manifest_count); // the replay batches plus the live manifest, in either order
    REQUIRE(manifest_count >= 2);
    CHECK(std::includes(last_manifest_ids.begin(), last_manifest_ids.end(), new_ids.begin(), new_ids.end()));
    CHECK(updated_sensor_units == std::set{ protocol::PLDMSensorUnits_Amps });
    CHECK(log.Count("cached manifest not sent on connect") == 0);

    // Telemetry flows once the replay is over.
    SendUdpPacket(input_port, BuildTimeseriesDatagram());
    const size_t received = packets.size();
    packets = collector.WaitForPackets(received + 1, 10s);
    REQUIRE(packets.size() >= received + 1);
    CHECK(PayloadTypeId(packets.back()) == nst::PAYLOAD_TYPE_TIMESERIES_V1);

    CHECK(nst_gateway_stop(gateway.get()) == NST_GATEWAY_STATUS_OK);
    CHECK(nst_gateway_wait(gateway.get()) == NST_GATEWAY_STATUS_OK);
}

TEST_CASE("Gateway custom QUIC CA excludes system trust roots", "[gateway][integration][quic]")
{
    const CertificateFiles configured_ca = GenerateCertificates();
    const CertificateFiles system_ca = GenerateCertificates();
    QuicReceiver output(system_ca, false);
    BoundSocket input = BindLoopback();
    const uint16_t input_port = input.port;

    Pipe gateway_log = CreatePipe();
    ChildProcess gateway = Spawn(ENV_EXECUTABLE_PATH,
        {
            "SSL_CERT_FILE=" + system_ca.ca_certificate.string(),
            GATEWAY_EXECUTABLE_PATH,
            "--debug",
            "--output",
            "quic://localhost:" + std::to_string(output.Port()),
            "--quic-mode",
            "datagram",
            "--quic-ca",
            configured_ca.ca_certificate.string(),
            "--quic-server-name",
            "localhost",
            "--input",
            Endpoint(input_port),
        },
        gateway_log.write.Get());
    gateway_log.write.Close();
    std::string diagnostics;
    ReleaseInputReservations(gateway_log.read.Get(), diagnostics, { &input });
    diagnostics += WaitForGatewayInputs(gateway_log.read.Get(), 1);

    for(size_t attempt = 0; attempt < 40; ++attempt)
    {
        SendUdp(input_port, 32);
        std::this_thread::sleep_for(25ms);
    }
    const std::vector<std::vector<uint8_t>> datagrams = output.WaitForPackets(1, 250ms);
    INFO(diagnostics);
    CHECK(datagrams.empty());

    REQUIRE(kill(gateway.Pid(), SIGINT) == 0);
    RequireSuccessfulExit(gateway.WaitFor(5s));
}

#ifdef NST_ENABLE_STATISTICS
TEST_CASE("Statistics - QUIC failed handshakes count attempts without connects or closes", "[statistics][gateway][integration][quic]")
{
    const auto certificates = GenerateCertificates();
    QuicReceiver receiver(certificates, false, 0, false, {}, true);
    const auto untrusted = GenerateCertificates();
    StreamOutput output(untrusted, receiver.Port());
    output.WaitFor("QUIC transport shutdown", 2);
    CHECK_FALSE(output.Send(OpaqueContainer(20)));
    output.Stop();
    CHECK(output.Counter(NST_STATISTICS_CONNECTION_ATTEMPTS) >= 2);
    CHECK(output.Counter(NST_STATISTICS_CONNECTION_FAILURES) >= 1);
    CHECK(output.Counter(NST_STATISTICS_CONNECTIONS_ESTABLISHED) == 0);
    CHECK(output.Counter(NST_STATISTICS_CONNECTIONS_CLOSED) == 0);
    CHECK(output.Counter(NST_STATISTICS_SEND_FAILURES) == 1);
}
#endif


static std::vector<uint8_t> ActuationAnnouncementBody(const nst::actuation::v1::UUID &device_urn)
{
    namespace wire = nst::actuation::v1;
    flatbuffers::FlatBufferBuilder builder;
    const wire::DeviceLocator cpu(device_urn, wire::UUID(0xC0C0C0C0C0C0C0C0ULL, 0xC0C0C0C0C0C0C0C0ULL), 0);
    const wire::DeviceLocator gpu(device_urn, wire::UUID(0xA0A0A0A0A0A0A0A0ULL, 0xA0A0A0A0A0A0A0A0ULL), 3);
    const std::vector<flatbuffers::Offset<wire::KnobDescriptor>> knobs{ wire::CreateKnobDescriptor(builder, wire::KnobType_CPUPower, &cpu),
        wire::CreateKnobDescriptor(builder, wire::KnobType_GPUBasePower, &gpu) };
    builder.Finish(wire::CreateActuationAnnouncementDirect(builder, &knobs));
    return std::vector<uint8_t>(builder.GetBufferPointer(), builder.GetBufferPointer() + builder.GetSize());
}


static std::vector<uint8_t> ActuationRequestBody(uint64_t request_id, nst::actuation::v1::KnobType type, const nst::actuation::v1::DeviceLocator &device)
{
    namespace wire = nst::actuation::v1;
    flatbuffers::FlatBufferBuilder builder;
    const auto table = type == wire::KnobType_CPUPower ? wire::CreateCPUPowerKnob(builder, &device, 100.0F).Union() : wire::CreateGPUBasePowerWatts(builder, &device, 100.0F).Union();
    const std::vector<flatbuffers::Offset<wire::Knob>> knobs{ wire::CreateKnob(builder, static_cast<wire::UKnob>(type), table) };
    builder.Finish(wire::CreateActuationRequestDirect(builder, request_id, &knobs));
    return std::vector<uint8_t>(builder.GetBufferPointer(), builder.GetBufferPointer() + builder.GetSize());
}


// The locator of the single knob in a request a host received
static nst::actuation::v1::DeviceLocator RequestedDevice(const std::vector<uint8_t> &body)
{
    namespace wire = nst::actuation::v1;
    flatbuffers::Verifier verifier(body.data(), body.size());
    REQUIRE(verifier.VerifyBuffer<wire::ActuationRequest>(nullptr));
    const wire::Knob *knob = flatbuffers::GetRoot<wire::ActuationRequest>(body.data())->knobs()->Get(0);
    const wire::DeviceLocator *device = knob->knob_type() == wire::UKnob_CPUPowerKnob ? knob->knob_as_CPUPowerKnob()->device() : knob->knob_as_GPUBasePowerWatts()->device();
    REQUIRE(device);
    return *device;
}


static uint32_t PayloadType(const std::vector<uint8_t> &container)
{
    nst::PayloadHeader header{};
    std::memcpy(&header, container.data() + sizeof(nst::ContainerHeader), sizeof(header));
    return header.payload_type_id;
}


TEST_CASE("Gateway forwards QUIC actuation requests to TCP hosts and completes their locators", "[gateway][integration][quic][stream][actuation]")
{
    namespace wire = nst::actuation::v1;
    const auto certificates = GenerateCertificates();
    QuicReceiver receiver(certificates, false, 0, false, {}, true);
    const auto tcp_port = nst::test::ReserveLoopbackPort();
    Pipe gateway_log = CreatePipe();
    ChildProcess gateway = Spawn(GATEWAY_EXECUTABLE_PATH,
        {
            "--debug",
            "--output",
            "quic://127.0.0.1:" + std::to_string(receiver.Port()),
            "--quic-ca",
            certificates.ca_certificate.string(),
            "--quic-server-name",
            "localhost",
            "--tcp-input",
            "tcp://127.0.0.1:" + std::to_string(tcp_port.port) + "?listen",
        },
        gateway_log.write.Get());
    gateway_log.write.Close();
    std::string diagnostics = WaitForGatewayInputs(gateway_log.read.Get(), 1);
    WaitForMessage(gateway_log.read.Get(), diagnostics, " is ready with stream mode");

    // A libnst actuation host, reduced to its wire protocol
    nst::test::TcpPeer host_peer;
    nst::NetworkTransportTCP host(
        nst::TcpEndpoint{
            nst::network::Role::CONNECT, nst::network::Endpoint{ "127.0.0.1", tcp_port.port },
             nst::TcpOptions()
    },
        host_peer.Handlers());
    host.SetPacketSize(sizeof(nst::ContainerHeader) + sizeof(nst::PayloadHeader) + UINT16_MAX);
    host.Start();
    REQUIRE(host_peer.WaitConnected(1));
    const wire::UUID device_urn(0x0000000100007ed9ULL, 1);
    const std::vector<uint8_t> announcement = ActuationAnnouncementBody(device_urn);
    const auto host_send = [&host](uint32_t payload_type_id, const std::vector<uint8_t> &body)
    {
        REQUIRE(host.AddPayload(nst::IANA_NVIDIA_ID, payload_type_id, body.data(), static_cast<uint16_t>(body.size())));
        REQUIRE(host.DispatchPayloads());
    };
    host_send(nst::PAYLOAD_TYPE_ACTUATION_ANNOUNCEMENT_V1, announcement);
    auto packets = receiver.WaitForPackets(1, 5s);
    REQUIRE(packets.size() == 1);
    CHECK(PayloadType(packets[0]) == nst::PAYLOAD_TYPE_ACTUATION_ANNOUNCEMENT_V1);

    // Index only: the gateway fills in the uuid
    receiver.SendOnStream(nst::IANA_NVIDIA_ID, nst::PAYLOAD_TYPE_ACTUATION_REQUEST_V1, ActuationRequestBody(7, wire::KnobType_CPUPower, wire::DeviceLocator(device_urn, wire::UUID(), 0)));
    auto request = host_peer.WaitPayload(0);
    REQUIRE(request);
    CHECK(request->payload_type_id == nst::PAYLOAD_TYPE_ACTUATION_REQUEST_V1);
    CHECK(RequestedDevice(request->data).uuid().high() == 0xC0C0C0C0C0C0C0C0ULL);
    flatbuffers::FlatBufferBuilder builder;
    const std::vector<uint8_t> statuses{ wire::StatusCode_Ok };
    builder.Finish(wire::CreateActuationResponseDirect(builder, 7, wire::StatusCode_Ok, &statuses));
    host_send(nst::PAYLOAD_TYPE_ACTUATION_RESPONSE_V1, std::vector<uint8_t>(builder.GetBufferPointer(), builder.GetBufferPointer() + builder.GetSize()));
    packets = receiver.WaitForPackets(2, 5s);
    REQUIRE(packets.size() == 2);
    CHECK(PayloadType(packets[1]) == nst::PAYLOAD_TYPE_ACTUATION_RESPONSE_V1);

    // After a reconnect the gateway replays the announcement and accepts requests on the new stream
    receiver.CancelNextStreamReceive();
    host_send(nst::PAYLOAD_TYPE_ACTUATION_ANNOUNCEMENT_V1, announcement);
    WaitForMessage(gateway_log.read.Get(), diagnostics, " is ready with stream mode", 2);
    packets = receiver.WaitForPackets(3, 5s);
    REQUIRE(packets.size() == 3);
    CHECK(PayloadType(packets[2]) == nst::PAYLOAD_TYPE_ACTUATION_ANNOUNCEMENT_V1);
    CHECK(receiver.StreamCount() == 2);

    // Uuid only, index not set: the gateway fills in the index
    receiver.SendOnStream(nst::IANA_NVIDIA_ID, nst::PAYLOAD_TYPE_ACTUATION_REQUEST_V1,
        ActuationRequestBody(8, wire::KnobType_GPUBasePower, wire::DeviceLocator(device_urn, wire::UUID(0xA0A0A0A0A0A0A0A0ULL, 0xA0A0A0A0A0A0A0A0ULL), std::numeric_limits<uint32_t>::max())));
    request = host_peer.WaitPayload(1);
    REQUIRE(request);
    CHECK(RequestedDevice(request->data).index() == 3);

    // An unknown device is answered by the gateway
    receiver.SendOnStream(nst::IANA_NVIDIA_ID, nst::PAYLOAD_TYPE_ACTUATION_REQUEST_V1, ActuationRequestBody(9, wire::KnobType_CPUPower, wire::DeviceLocator(wire::UUID(1, 2), wire::UUID(), 0)));
    packets = receiver.WaitForPackets(4, 5s);
    REQUIRE(packets.size() == 4);
    CHECK(PayloadType(packets[3]) == nst::PAYLOAD_TYPE_ACTUATION_RESPONSE_V1);

    REQUIRE(kill(gateway.Pid(), SIGINT) == 0);
    RequireSuccessfulExit(gateway.WaitFor(5s));
}


TEST_CASE("QUIC stream transport skips repeated headers and rejects a FIN inside a record", "[gateway][integration][quic][stream]")
{
    const auto certificates = GenerateCertificates();
    std::mutex mutex;
    std::condition_variable condition;
    std::vector<uint32_t> types;
    std::string log;
    nst::NetworkHandlers handlers;
    handlers.receive = [&](const nst::NetworkPeer &, uint32_t, uint32_t payload_type_id, const uint8_t *, uint16_t)
    {
        std::scoped_lock lock(mutex);
        types.push_back(payload_type_id);
        condition.notify_all();
    };
    handlers.log = [&](const std::string &message)
    {
        std::scoped_lock lock(mutex);
        log += message + '\n';
        condition.notify_all();
    };
    nst::NetworkTransportQUIC listener(
        nst::QuicEndpoint{
            nst::network::Role::LISTEN, nst::network::Endpoint{ "127.0.0.1", 0 },
             nst::QuicTlsConfig{ {}, certificates.server_certificate.string(), certificates.server_key.string(), {} },
             true
    },
        handlers);
    listener.Start();
    const uint16_t port = listener.Bound().front().endpoint.port;

    // A FIN between records ends the peer's direction cleanly
    const auto first = OpaqueContainer(5, 0x11);
    auto repeated = OpaqueContainer(6, 0x22);
    repeated.insert(repeated.begin(), first.begin(), first.end());
    RawQuicStream(certificates, port).SendAndClose(repeated);
    {
        std::unique_lock lock(mutex);
        REQUIRE(condition.wait_for(lock, 5s, [&] { return types.size() == 2; }));
    }

    // A FIN inside a record breaks the stream
    auto partial = OpaqueContainer(10, 0x33);
    partial.pop_back();
    RawQuicStream(certificates, port).SendAndClose(partial);
    std::unique_lock lock(mutex);
    CHECK(condition.wait_for(lock, 5s, [&] { return log.find("QUIC peer closed with an incomplete payload") != std::string::npos; }));
    CHECK(types.size() == 2);
    CHECK(log.find("QUIC peer closed with an incomplete payload") == log.rfind("QUIC peer closed"));
}


TEST_CASE("Gateway QUIC stream output exchanges payloads with a stream-mode transport listener", "[gateway][integration][quic][actuation]")
{
    const auto certificates = GenerateCertificates();
    std::mutex mutex;
    std::condition_variable condition;
    std::vector<uint64_t> senders;
    size_t first_requests = 0;
    size_t second_requests = 0;
    nst::NetworkHandlers handlers;
    handlers.receive = [&](const nst::NetworkPeer &peer, uint32_t, uint32_t, const uint8_t *, uint16_t)
    {
        std::scoped_lock lock(mutex);
        senders.push_back(peer.connection);
        condition.notify_all();
    };
    // As actuate listens for gateways
    nst::NetworkTransportQUIC listener(
        nst::QuicEndpoint{
            nst::network::Role::LISTEN, nst::network::Endpoint{ "127.0.0.1", 0 },
             nst::QuicTlsConfig{ {}, certificates.server_certificate.string(), certificates.server_key.string(), {} },
             true
    },
        handlers);
    listener.Start();
    const uint16_t port = listener.Bound().front().endpoint.port;
    const auto count = [&](size_t &requests)
    {
        return [&](uint32_t, uint8_t *, uint16_t)
        {
            std::scoped_lock lock(mutex);
            ++requests;
            condition.notify_all();
        };
    };
    StreamOutput first(certificates, port, count(first_requests));
    StreamOutput second(certificates, port, count(second_requests));
    first.WaitFor(" is ready with stream mode");
    second.WaitFor(" is ready with stream mode");

    REQUIRE(first.Send(OpaqueContainer(20)));
    REQUIRE(second.Send(OpaqueContainer(20)));
    std::vector<uint64_t> received;
    {
        std::unique_lock lock(mutex);
        REQUIRE(condition.wait_for(lock, 5s, [&] { return senders.size() == 2; }));
        received = senders;
    }
    CHECK(received[0] != received[1]);

    // A reply reaches only the gateway whose stream carried the payload
    const uint8_t body = 1;
    for(const uint64_t connection : received)
    {
        nst::NetworkPeer peer;
        peer.connection = connection;
        REQUIRE(listener.AddPayload(nst::IANA_NVIDIA_ID, nst::PAYLOAD_TYPE_ACTUATION_REQUEST_V1, &body, 1));
        CHECK(listener.DispatchPayloads(&peer));
    }
    {
        std::unique_lock lock(mutex);
        REQUIRE(condition.wait_for(lock, 5s, [&] { return first_requests == 1 && second_requests == 1; }));
    }
    nst::NetworkPeer unknown;
    unknown.connection = received[0] + received[1];
    REQUIRE(listener.AddPayload(nst::IANA_NVIDIA_ID, nst::PAYLOAD_TYPE_ACTUATION_REQUEST_V1, &body, 1));
    CHECK_FALSE(listener.DispatchPayloads(&unknown));

    first.Stop();
    second.Stop();
    listener.Stop();
    listener.Join();
}


TEST_CASE("QUIC test receiver sends each stream header only once across concurrent clients", "[gateway][integration][quic][actuation]")
{
    const auto certificates = GenerateCertificates();
    QuicReceiver receiver(certificates, false, 0, false, {}, true);
    std::mutex mutex;
    std::condition_variable condition;
    size_t received = 0;
    const auto on_request = [&](uint32_t, uint8_t *, uint16_t)
    {
        std::scoped_lock lock(mutex);
        ++received;
        condition.notify_all();
    };
    StreamOutput first(certificates, receiver.Port(), on_request);
    first.WaitFor(" is ready with stream mode");
    REQUIRE(first.Send(OpaqueContainer(20)));
    REQUIRE(receiver.WaitForPackets(1, 5s).size() == 1);
    receiver.SendOnStream(nst::IANA_NVIDIA_ID, nst::PAYLOAD_TYPE_ACTUATION_REQUEST_V1, { 1 });
    {
        std::unique_lock lock(mutex);
        REQUIRE(condition.wait_for(lock, 5s, [&] { return received == 1; }));
    }
    StreamOutput second(certificates, receiver.Port(), on_request);
    second.WaitFor(" is ready with stream mode");
    REQUIRE(second.Send(OpaqueContainer(20)));
    REQUIRE(receiver.WaitForPackets(2, 5s).size() == 2);
    receiver.SendOnStream(nst::IANA_NVIDIA_ID, nst::PAYLOAD_TYPE_ACTUATION_REQUEST_V1, { 2 });
    {
        std::unique_lock lock(mutex);
        REQUIRE(condition.wait_for(lock, 5s, [&] { return received == 2; }));
    }
    receiver.CloseLatestConnection();
    second.Stop();
    REQUIRE(receiver.WaitForOpenStreams(1));
    receiver.SendOnStream(nst::IANA_NVIDIA_ID, nst::PAYLOAD_TYPE_ACTUATION_REQUEST_V1, { 3 });
    {
        std::unique_lock lock(mutex);
        REQUIRE(condition.wait_for(lock, 5s, [&] { return received == 3; }));
    }
    receiver.CheckFailure();
}
#endif
