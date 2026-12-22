// SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include <algorithm>
#include <arpa/inet.h>
#include <array>
#include <atomic>
#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <csignal>
#include <cstdint>
#include <cstring>
#include <exception>
#include <flatbuffers/flatbuffers.h>
#include <functional>
#include <future>
#include <iostream>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <poll.h>
#include <set>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>
#include <utility>
#include <vector>
#include "aggregation.h"
#include "cli.h"
#include "manifest_cache.h"
#include "network_transport.h"
#include "nst_api.h"
#include "nst_defs.h"
#include "nst_gateway.h"
#include "output.h"
#include "runtime.h"
#include "uri.h"
#include "v1/nst_generated.h"

extern "C" uint64_t nst_gateway_test_active_api_calls(nst_gateway_t const *gateway);
void nst_gateway_test_set_api_entry_hook(std::function<void()> hook);
extern "C" ssize_t __real_sendto(int socket_fd, const void *message, size_t length, int flags, const sockaddr *address, socklen_t address_length);

namespace
{

enum class SendBehavior
{
    PASS,
    FAIL_EIO,
    FAIL_EINTR,
    FAIL_EMSGSIZE_ABOVE_LIMIT,
    INCOMPLETE,
};

std::atomic<SendBehavior> send_behavior{ SendBehavior::PASS };
std::atomic<size_t> gateway_send_calls{ 0 };
std::atomic<size_t> gateway_send_size_limit{ 0 };
std::atomic<int> receive_interrupts{ 0 };
std::atomic<int> receive_failure{ 0 };
std::atomic<int> accept_failure{ 0 };
std::atomic<size_t> gateway_receive_calls{ 0 };

// While a test records them, the datagrams the gateway sends are kept here in place of the socket,
// where a reader that falls behind would lose them
std::atomic<bool> record_sends{ false };
std::mutex recorded_sends_mutex;
std::vector<std::vector<uint8_t>> recorded_sends;

struct ReceiveBufferBehavior
{
    bool active = false;
    int set_error = 0;
    int get_error = 0;
    size_t failure_call = 1;
    std::optional<int> reported_size;
    std::vector<std::pair<int, int>> set_calls;
    std::vector<int> get_calls;
};

// Buffer configuration runs on the startup thread, before input workers start.
thread_local ReceiveBufferBehavior receive_buffer_behavior;

class ReceiveBufferGuard
{
public:
    ReceiveBufferGuard()
    {
        receive_buffer_behavior = {};
        receive_buffer_behavior.active = true;
    }

    ~ReceiveBufferGuard()
    {
        receive_buffer_behavior = {};
    }
};

class Socket
{
public:
    explicit Socket(int descriptor = -1)
        : _descriptor(descriptor)
    {
    }

    ~Socket()
    {
        if(_descriptor >= 0)
            close(_descriptor);
    }

    Socket(const Socket &) = delete;
    Socket &operator=(const Socket &) = delete;

    Socket(Socket &&other) noexcept
        : _descriptor(std::exchange(other._descriptor, -1))
    {
    }

    Socket &operator=(Socket &&other) noexcept
    {
        if(this != &other)
        {
            if(_descriptor >= 0)
                close(_descriptor);
            _descriptor = std::exchange(other._descriptor, -1);
        }
        return *this;
    }

    int Get() const
    {
        return _descriptor;
    }

private:
    int _descriptor;
};

class CapturedStandardError
{
public:
    CapturedStandardError()
        : _original(std::cerr.rdbuf(_captured.rdbuf()))
    {
    }

    ~CapturedStandardError()
    {
        std::cerr.rdbuf(_original);
    }

    std::string Str() const
    {
        return _captured.str();
    }

private:
    std::ostringstream _captured;
    std::streambuf *_original;
};

class RecordedSends
{
public:
    RecordedSends()
    {
        const std::scoped_lock lock(recorded_sends_mutex);
        recorded_sends.clear();
        record_sends = true;
    }

    ~RecordedSends()
    {
        record_sends = false;
        const std::scoped_lock lock(recorded_sends_mutex);
        recorded_sends.clear();
    }

    RecordedSends(const RecordedSends &) = delete;
    RecordedSends &operator=(const RecordedSends &) = delete;

    // Every datagram sent since the last call, in the order of the sends
    std::vector<std::vector<uint8_t>> Take() const
    {
        const std::scoped_lock lock(recorded_sends_mutex);
        return std::exchange(recorded_sends, {});
    }
};

class SocketBehaviorGuard
{
public:
    SocketBehaviorGuard()
    {
        send_behavior = SendBehavior::PASS;
        gateway_send_calls = 0;
        gateway_send_size_limit = 0;
        receive_interrupts = 0;
        receive_failure = 0;
        accept_failure = 0;
        gateway_receive_calls = 0;
    }

    ~SocketBehaviorGuard()
    {
        send_behavior = SendBehavior::PASS;
        gateway_send_size_limit = 0;
        receive_interrupts = 0;
        receive_failure = 0;
        accept_failure = 0;
    }
};

class ChildProcess
{
public:
    explicit ChildProcess(pid_t process)
        : _process(process)
    {
    }

    ~ChildProcess()
    {
        if(_process > 0)
        {
            static_cast<void>(kill(_process, SIGKILL));
            while(waitpid(_process, nullptr, 0) < 0 && errno == EINTR)
            {
            }
        }
    }

    ChildProcess(const ChildProcess &) = delete;
    ChildProcess &operator=(const ChildProcess &) = delete;

    int Wait()
    {
        int status = 0;
        if(waitpid(_process, &status, 0) < 0)
            throw std::runtime_error("waitpid failed: " + std::string(strerror(errno)));
        _process = -1;
        return status;
    }

private:
    pid_t _process;
};

struct CliRunResult
{
    int status = 0;
    std::string standard_error;
};

CliRunResult RunGatewayForError(const std::vector<std::string> &arguments)
{
    int descriptors[2]{};
    if(pipe(descriptors) < 0)
        throw std::runtime_error("pipe failed: " + std::string(strerror(errno)));

    std::vector<char *> child_arguments;
    child_arguments.reserve(arguments.size() + 2);
    child_arguments.push_back(const_cast<char *>("gateway"));
    for(const std::string &argument : arguments)
        child_arguments.push_back(const_cast<char *>(argument.c_str()));
    child_arguments.push_back(nullptr);

    const pid_t process = fork();
    if(process < 0)
        throw std::runtime_error("fork failed: " + std::string(strerror(errno)));
    if(process == 0)
    {
        close(descriptors[0]);
        if(dup2(descriptors[1], STDERR_FILENO) < 0)
            _exit(126);
        close(descriptors[1]);
        execv(GATEWAY_EXECUTABLE_PATH, child_arguments.data());
        _exit(127);
    }

    close(descriptors[1]);
    Socket error_reader(descriptors[0]);
    std::string standard_error;
    std::array<char, 512> buffer{};
    for(;;)
    {
        const ssize_t size = read(error_reader.Get(), buffer.data(), buffer.size());
        if(size > 0)
        {
            standard_error.append(buffer.data(), static_cast<size_t>(size));
            continue;
        }
        if(size < 0 && errno == EINTR)
            continue;
        break;
    }

    ChildProcess child(process);
    return { child.Wait(), std::move(standard_error) };
}

struct BoundSocket
{
    Socket socket;
    nst::gateway::Endpoint endpoint;
};

struct ReceivedDatagram
{
    std::vector<uint8_t> data;
    uint16_t peer_port = 0;
};

BoundSocket BindLoopback(int family, int socket_type = SOCK_DGRAM)
{
    Socket socket_fd(socket(family, socket_type, 0));
    if(socket_fd.Get() < 0)
        throw std::runtime_error("socket failed: " + std::string(strerror(errno)));

    timeval timeout{};
    timeout.tv_sec = 2;
    if(setsockopt(socket_fd.Get(), SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout)) < 0)
        throw std::runtime_error("setsockopt failed: " + std::string(strerror(errno)));

    if(family == AF_INET)
    {
        sockaddr_in address{};
        address.sin_family = AF_INET;
        address.sin_port = 0;
        address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        if(bind(socket_fd.Get(), reinterpret_cast<const sockaddr *>(&address), sizeof(address)) < 0)
            throw std::runtime_error("IPv4 bind failed: " + std::string(strerror(errno)));

        socklen_t length = sizeof(address);
        if(getsockname(socket_fd.Get(), reinterpret_cast<sockaddr *>(&address), &length) < 0)
            throw std::runtime_error("IPv4 getsockname failed: " + std::string(strerror(errno)));
        return BoundSocket{
            std::move(socket_fd), { "127.0.0.1", ntohs(address.sin_port) }
        };
    }

    sockaddr_in6 address{};
    address.sin6_family = AF_INET6;
    address.sin6_port = 0;
    address.sin6_addr = in6addr_loopback;
    if(bind(socket_fd.Get(), reinterpret_cast<const sockaddr *>(&address), sizeof(address)) < 0)
        throw std::runtime_error("IPv6 bind failed: " + std::string(strerror(errno)));

    socklen_t length = sizeof(address);
    if(getsockname(socket_fd.Get(), reinterpret_cast<sockaddr *>(&address), &length) < 0)
        throw std::runtime_error("IPv6 getsockname failed: " + std::string(strerror(errno)));
    return BoundSocket{
        std::move(socket_fd), { "::1", ntohs(address.sin6_port) }
    };
}

void SendTo(const nst::gateway::Endpoint &endpoint, const std::vector<uint8_t> &data)
{
    const int family = endpoint.host.find(':') == std::string::npos ? AF_INET : AF_INET6;
    Socket socket_fd(socket(family, SOCK_DGRAM, 0));
    if(socket_fd.Get() < 0)
        throw std::runtime_error("sender socket failed: " + std::string(strerror(errno)));

    const uint8_t empty_datagram_placeholder = 0;
    const void *payload = data.empty() ? static_cast<const void *>(&empty_datagram_placeholder) : data.data();
    ssize_t sent = -1;

    if(family == AF_INET)
    {
        sockaddr_in address{};
        address.sin_family = AF_INET;
        address.sin_port = htons(endpoint.port);
        if(inet_pton(AF_INET, endpoint.host.c_str(), &address.sin_addr) != 1)
            throw std::runtime_error("invalid IPv4 test endpoint");
        sent = __real_sendto(socket_fd.Get(), payload, data.size(), 0, reinterpret_cast<const sockaddr *>(&address), sizeof(address));
    }
    else
    {
        sockaddr_in6 address{};
        address.sin6_family = AF_INET6;
        address.sin6_port = htons(endpoint.port);
        if(inet_pton(AF_INET6, endpoint.host.c_str(), &address.sin6_addr) != 1)
            throw std::runtime_error("invalid IPv6 test endpoint");
        sent = __real_sendto(socket_fd.Get(), payload, data.size(), 0, reinterpret_cast<const sockaddr *>(&address), sizeof(address));
    }

    if(sent != static_cast<ssize_t>(data.size()))
        throw std::runtime_error("test sendto failed: " + std::string(strerror(errno)));
}

Socket ConnectTcp(const nst::gateway::Endpoint &endpoint)
{
    Socket socket_fd(socket(AF_INET, SOCK_STREAM, 0));
    if(socket_fd.Get() < 0)
        throw std::runtime_error("TCP socket failed");
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_port = htons(endpoint.port);
    if(inet_pton(AF_INET, endpoint.host.c_str(), &address.sin_addr) != 1 || connect(socket_fd.Get(), reinterpret_cast<const sockaddr *>(&address), sizeof(address)) < 0)
        throw std::runtime_error("TCP connect failed: " + std::string(strerror(errno)));
    // Every TCP stream starts with a container header; payload records follow.
    const std::array<uint8_t, 4> header{ 'T', 'E', 'L', nst::CONTAINER_VERSION };
    if(send(socket_fd.Get(), header.data(), header.size(), MSG_NOSIGNAL) != static_cast<ssize_t>(header.size()))
        throw std::runtime_error("TCP header send failed: " + std::string(strerror(errno)));
    return socket_fd;
}

void SendBytes(int socket_fd, const std::vector<uint8_t> &bytes)
{
    size_t written = 0;
    while(written < bytes.size())
    {
        const ssize_t count = send(socket_fd, bytes.data() + written, bytes.size() - written, MSG_NOSIGNAL);
        if(count < 0 && errno == EINTR)
            continue;
        if(count <= 0)
            throw std::runtime_error("TCP send failed: " + std::string(strerror(errno)));
        written += static_cast<size_t>(count);
    }
}

// The payload records of a container, as they follow the container header on a TCP stream.
std::vector<uint8_t> TcpRecords(const std::vector<uint8_t> &container)
{
    REQUIRE(container.size() >= sizeof(nst::ContainerHeader));
    return { container.begin() + sizeof(nst::ContainerHeader), container.end() };
}

// True when the gateway closes the connection after sending at most its container header. Closing a
// socket that holds our unread header resets it instead.
bool ClosedByGateway(int socket_fd)
{
    timeval timeout{ 2, 0 };
    REQUIRE(setsockopt(socket_fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout)) == 0);
    std::array<uint8_t, sizeof(nst::ContainerHeader) + 1> received{};
    size_t total = 0;
    for(;;)
    {
        const ssize_t count = recv(socket_fd, received.data() + total, received.size() - total, 0);
        if(count <= 0)
            return count == 0 || errno == ECONNRESET;
        total += static_cast<size_t>(count);
        if(total > sizeof(nst::ContainerHeader))
            return false;
    }
}

ReceivedDatagram ReceiveFrom(int socket_fd)
{
    std::vector<uint8_t> buffer(65535);
    sockaddr_storage peer{};
    socklen_t peer_length = sizeof(peer);
    const ssize_t received = recvfrom(socket_fd, buffer.data(), buffer.size(), 0, reinterpret_cast<sockaddr *>(&peer), &peer_length);
    if(received < 0)
        throw std::runtime_error("test recvfrom failed: " + std::string(strerror(errno)));
    buffer.resize(static_cast<size_t>(received));

    uint16_t peer_port = 0;
    if(peer.ss_family == AF_INET)
        peer_port = ntohs(reinterpret_cast<const sockaddr_in *>(&peer)->sin_port);
    else if(peer.ss_family == AF_INET6)
        peer_port = ntohs(reinterpret_cast<const sockaddr_in6 *>(&peer)->sin6_port);

    return ReceivedDatagram{ std::move(buffer), peer_port };
}

nst::gateway_cli::ParseResult Parse(std::initializer_list<std::string_view> arguments)
{
    return nst::gateway_cli::parse_arguments(std::vector<std::string_view>(arguments));
}

nst::gateway::Config RuntimeConfig(const nst::gateway::Endpoint &output, std::vector<nst::gateway::Endpoint> inputs, bool debug = false)
{
    nst::gateway::Config config;
    config.output.endpoint = output;
    for(auto &input : inputs)
        config.inputs.push_back(nst::gateway::InputConfig{ std::move(input), nst::gateway::InputTransport::UDP, nst::TcpOptions{}, nst::network::Role::LISTEN, nst::UdpOptions{} });
    if(debug)
        config.log = [](const std::string &message) { std::cerr << "gateway debug: " << message << '\n'; };
    return config;
}

using CGatewayPtr = std::unique_ptr<nst_gateway_t, decltype(&nst_gateway_destroy)>;

CGatewayPtr CreateCGateway()
{
    nst_gateway_t *gateway = nullptr;
    REQUIRE(nst_gateway_create(&gateway) == NST_GATEWAY_STATUS_OK);
    REQUIRE(gateway != nullptr);
    return CGatewayPtr(gateway, &nst_gateway_destroy);
}

nst::gateway::Endpoint AvailableLoopbackEndpoint(int socket_type = SOCK_DGRAM)
{
    return BindLoopback(AF_INET, socket_type).endpoint;
}

std::string CGatewayLastError(nst_gateway_t *gateway)
{
    size_t required_size = 0;
    REQUIRE(nst_gateway_get_last_error(gateway, nullptr, 0, &required_size) == NST_GATEWAY_STATUS_BUFFER_TOO_SMALL);
    std::string error(required_size, '\0');
    REQUIRE(nst_gateway_get_last_error(gateway, error.data(), error.size(), &required_size) == NST_GATEWAY_STATUS_OK);
    error.pop_back();
    return error;
}

void CaptureCGatewayLog(void *user_data, char const *message)
{
    static_cast<std::vector<std::string> *>(user_data)->emplace_back(message);
}

struct ApiEntryPause
{
    std::promise<void> entered;
    std::shared_future<void> release;
};


static void pause_api_entry(void *data)
{
    auto &pause = *static_cast<ApiEntryPause *>(data);
    pause.entered.set_value();
    pause.release.wait();
}


struct BindRetryLog
{
    std::mutex mutex;
    std::condition_variable condition;
    bool observed = false;
};

void CaptureBindRetry(void *user_data, char const *message)
{
    auto &log = *static_cast<BindRetryLog *>(user_data);
    if(std::string_view(message).find(" bind is busy; retrying") == std::string_view::npos)
        return;

    {
        std::scoped_lock lock(log.mutex);
        log.observed = true;
    }
    log.condition.notify_one();
}

std::string CliEndpoint(const nst::gateway::Endpoint &endpoint)
{
    return (endpoint.host.find(':') == std::string::npos ? endpoint.host : '[' + endpoint.host + ']') + ':' + std::to_string(endpoint.port);
}

std::string UdpUri(const nst::gateway::Endpoint &endpoint)
{
    return "udp://" + CliEndpoint(endpoint);
}


std::string TcpInputUri(const nst::gateway::Endpoint &endpoint, std::string_view options = "")
{
    return "tcp://" + CliEndpoint(endpoint) + "?listen" + std::string(options);
}


nst_gateway_status_t SetUdpOutput(nst_gateway_t *gateway, const nst::gateway::Endpoint &endpoint)
{
    const std::string uri = UdpUri(endpoint);
    return nst_gateway_set_output_uri(gateway, uri.c_str());
}

namespace protocol = nst::schema::v1;

struct WirePayload
{
    uint32_t iana_id;
    uint32_t type_id;
    std::vector<uint8_t> data;
};

struct ForwardResult
{
    std::vector<uint8_t> data; ///< the first forwarded datagram
    std::vector<std::vector<uint8_t>> datagrams;
    std::string diagnostics;
    size_t send_calls = 0;
#ifdef NST_ENABLE_STATISTICS
    std::array<uint64_t, NST_STATISTICS_COUNT> counters{};
#endif
};

void AppendBytes(std::vector<uint8_t> &destination, const void *data, size_t size)
{
    if(size == 0)
        return;
    const auto *bytes = static_cast<const uint8_t *>(data);
    destination.insert(destination.end(), bytes, bytes + size);
}

std::vector<uint8_t> MakeContainer(const std::vector<WirePayload> &payloads, uint8_t version = nst::CONTAINER_VERSION)
{
    std::vector<uint8_t> packet;
    const nst::ContainerHeader container{
        { static_cast<uint8_t>('T'), static_cast<uint8_t>('E'), static_cast<uint8_t>('L') },
        version,
    };
    AppendBytes(packet, &container, sizeof(container));

    for(const WirePayload &payload : payloads)
    {
        REQUIRE(payload.data.size() <= std::numeric_limits<uint16_t>::max());
        const nst::PayloadHeader header{
            payload.iana_id,
            payload.type_id,
            static_cast<uint16_t>(payload.data.size()),
        };
        AppendBytes(packet, &header, sizeof(header));
        AppendBytes(packet, payload.data.data(), payload.data.size());
    }
    return packet;
}

// A container with one opaque payload, which the gateway forwards unchanged.
std::vector<uint8_t> OpaqueContainer(const std::vector<uint8_t> &data, uint32_t payload_type_id = 1)
{
    return MakeContainer({
        { 1234, payload_type_id, data }
    });
}

std::vector<uint8_t> BuildTimeseries(const std::vector<int32_t> &reading_ids, const std::vector<int32_t> &snapshot_ids)
{
    flatbuffers::FlatBufferBuilder builder;

    std::vector<flatbuffers::Offset<protocol::Reading>> readings;
    readings.reserve(reading_ids.size());
    for(int32_t id : reading_ids)
        readings.push_back(protocol::CreateReading(builder, id));

    std::vector<flatbuffers::Offset<protocol::SnapshotReading>> snapshot_readings;
    snapshot_readings.reserve(snapshot_ids.size());
    for(int32_t id : snapshot_ids)
        snapshot_readings.push_back(protocol::CreateSnapshotReading(builder, id));

    std::vector<flatbuffers::Offset<protocol::Snapshot>> snapshots;
    if(!snapshot_readings.empty())
    {
        const auto snapshot = protocol::CreateSnapshot(builder, 123456789, builder.CreateVector(snapshot_readings));
        snapshots.push_back(snapshot);
    }

    const protocol::Namespace device_namespace{ nst::IANA_NVIDIA_ID, 1 };
    const protocol::DeviceURN device_urn{ device_namespace, 1 };
    builder.Finish(protocol::CreateTimeseries(builder, &device_urn, builder.CreateVector(readings), builder.CreateVector(snapshots)));
    return { builder.GetBufferPointer(), builder.GetBufferPointer() + builder.GetSize() };
}

std::vector<uint8_t> BuildManifest(const std::vector<int32_t> &sensor_ids)
{
    flatbuffers::FlatBufferBuilder builder;
    std::vector<flatbuffers::Offset<protocol::Sensor>> sensors;
    sensors.reserve(sensor_ids.size());
    for(int32_t id : sensor_ids)
        sensors.push_back(protocol::CreateSensor(builder, id));

    const auto root = protocol::CreateSensorManifest(builder, builder.CreateVector(sensors));
    builder.Finish(root);
    return { builder.GetBufferPointer(), builder.GetBufferPointer() + builder.GetSize() };
}

std::vector<uint8_t> BuildDetailedManifest(const std::vector<int32_t> &sensor_ids, uint64_t device_id, const std::string &model_name,
    protocol::PLDMSensorUnits unit_value = protocol::PLDMSensorUnits_DegreesC, const std::string &path = "/redfish/v1/Sensors/shared")
{
    flatbuffers::FlatBufferBuilder builder;
    std::vector<flatbuffers::Offset<protocol::Sensor>> sensors;
    const protocol::Namespace device_namespace{ nst::IANA_NVIDIA_ID, 42 };
    const protocol::DeviceURN urn{ device_namespace, device_id };
    for(int32_t id : sensor_ids)
    {
        const auto model = builder.CreateString(model_name);
        const auto detail = protocol::CreateDeviceDetail(builder, 0, 0, 0, model);
        const auto path_offset = builder.CreateString(path);
        const auto redfish = protocol::CreateRedfishSensorMetadata(builder, path_offset);
        const auto unit = protocol::CreatePLDMUnit(builder, unit_value);
        sensors.push_back(protocol::CreateSensor(builder, id, &urn, 0, protocol::Unit_PLDMUnit, unit.Union(), detail, redfish));
    }
    builder.Finish(protocol::CreateSensorManifest(builder, builder.CreateVector(sensors)));
    return { builder.GetBufferPointer(), builder.GetBufferPointer() + builder.GetSize() };
}

const protocol::SensorManifest *VerifiedManifestPayload(const uint8_t *data, size_t size)
{
    flatbuffers::Verifier verifier(data, size);
    REQUIRE(verifier.VerifyBuffer<protocol::SensorManifest>(nullptr));
    return flatbuffers::GetRoot<protocol::SensorManifest>(data);
}

const protocol::SensorManifest *VerifiedManifest(const std::vector<uint8_t> &packet)
{
    REQUIRE(packet.size() >= sizeof(nst::ContainerHeader) + sizeof(nst::PayloadHeader));
    const nst::ContainerHeader container{
        { 'T', 'E', 'L' },
        nst::CONTAINER_VERSION
    };
    CHECK(std::memcmp(packet.data(), &container, sizeof(container)) == 0);
    nst::PayloadHeader header{};
    std::memcpy(&header, packet.data() + sizeof(container), sizeof(header));
    REQUIRE(header.iana_id == nst::IANA_OCP_ID);
    REQUIRE(header.payload_type_id == nst::PAYLOAD_TYPE_SENSOR_MANIFEST_V1);
    REQUIRE(header.payload_size == packet.size() - sizeof(container) - sizeof(header));
    // The caller must keep packet alive; verify the original payload in place.
    const size_t offset = sizeof(nst::ContainerHeader) + sizeof(nst::PayloadHeader);
    return VerifiedManifestPayload(packet.data() + offset, packet.size() - offset);
}

std::vector<WirePayload> ReadPayloads(const std::vector<uint8_t> &packet)
{
    std::vector<WirePayload> payloads;
    size_t cursor = sizeof(nst::ContainerHeader);
    while(cursor < packet.size())
    {
        REQUIRE(packet.size() - cursor >= sizeof(nst::PayloadHeader));
        nst::PayloadHeader header{};
        std::memcpy(&header, packet.data() + cursor, sizeof(header));
        cursor += sizeof(header);
        REQUIRE(header.payload_size <= packet.size() - cursor);
        payloads.push_back({
            header.iana_id, header.payload_type_id, { packet.data() + cursor, packet.data() + cursor + header.payload_size }
        });
        cursor += header.payload_size;
    }
    return payloads;
}

// Observes a known-good container without Catch assertions, so a worker thread can call it.
void ObserveContainer(nst::gateway::ManifestCache &cache, const std::vector<uint8_t> &packet)
{
    size_t cursor = sizeof(nst::ContainerHeader);
    while(cursor < packet.size())
    {
        if(packet.size() - cursor < sizeof(nst::PayloadHeader))
            throw std::runtime_error("truncated payload header");
        nst::PayloadHeader header{};
        std::memcpy(&header, packet.data() + cursor, sizeof(header));
        cursor += sizeof(header);
        if(header.payload_size > packet.size() - cursor)
            throw std::runtime_error("truncated payload");
        cache.Observe(header.iana_id, header.payload_type_id, packet.data() + cursor, header.payload_size);
        cursor += header.payload_size;
    }
}

// Observes every payload of a container the way the gateway runtime does; returns the last diagnostic
const char *ObservePayloads(nst::gateway::ManifestCache &cache, const std::vector<uint8_t> &packet)
{
    const char *reason = nullptr;
    for(const WirePayload &payload : ReadPayloads(packet))
    {
        if(const char *found = cache.Observe(payload.iana_id, payload.type_id, payload.data.data(), static_cast<uint16_t>(payload.data.size())); found != nullptr)
            reason = found;
    }
    return reason;
}

const protocol::AggregateSystemReadings *ReadAggregate(const std::vector<uint8_t> &payload)
{
    flatbuffers::Verifier verifier(payload.data(), payload.size());
    REQUIRE(verifier.VerifyBuffer<protocol::AggregateSystemReadings>(nullptr));
    return flatbuffers::GetRoot<protocol::AggregateSystemReadings>(payload.data());
}

void CheckImportedBytes(const protocol::AggregateReading &reading, const std::vector<uint8_t> &original)
{
    const auto *root = static_cast<const uint8_t *>(reading.value());
    REQUIRE(root != nullptr);
    const auto root_offset = flatbuffers::ReadScalar<flatbuffers::uoffset_t>(original.data());
    CHECK(std::memcmp(root - root_offset, original.data(), original.size()) == 0);
}

WirePayload AggregatePayload(const WirePayload &payload, const std::array<uint8_t, 16> &uuid = {})
{
    nst::gateway::Aggregator aggregator(uuid);
    const auto result = aggregator.Aggregate(payload.iana_id, payload.type_id, payload.data.data(), static_cast<uint16_t>(payload.data.size()));
    REQUIRE(result.data != nullptr);
    REQUIRE(result.reason == nullptr);
    return {
        result.iana_id, result.payload_type_id, { result.data, result.data + result.size }
    };
}

// The datagram the gateway forwards for a received single-payload container
std::vector<uint8_t> AggregatePacket(const std::vector<uint8_t> &packet, const std::array<uint8_t, 16> &uuid = {})
{
    const auto payloads = ReadPayloads(packet);
    REQUIRE(payloads.size() == 1);
    return MakeContainer({ AggregatePayload(payloads.front(), uuid) });
}

void CheckUnchanged(nst::gateway::Aggregator &aggregator, const WirePayload &payload, bool reason)
{
    const auto result = aggregator.Aggregate(payload.iana_id, payload.type_id, payload.data.data(), static_cast<uint16_t>(payload.data.size()));
    CHECK(result.iana_id == payload.iana_id);
    CHECK(result.payload_type_id == payload.type_id);
    CHECK(result.data == payload.data.data());
    CHECK(result.size == payload.data.size());
    CHECK((result.reason != nullptr) == reason);
}

class CountingAllocator : public flatbuffers::Allocator
{
public:
    uint8_t *allocate(size_t size) override
    {
        ++allocations;
        return _allocator.allocate(size);
    }

    void deallocate(uint8_t *data, size_t size) override
    {
        _allocator.deallocate(data, size);
    }

    size_t allocations = 0;

private:
    std::allocator<uint8_t> _allocator;
};

ForwardResult ForwardThroughGateway(const std::vector<uint8_t> &packet, bool debug = false, SendBehavior behavior = SendBehavior::PASS, std::optional<std::array<uint8_t, 16>> uuid = std::nullopt)
{
    SocketBehaviorGuard socket_behavior;
    BoundSocket output = BindLoopback(AF_INET);
    CapturedStandardError captured_error;
    auto config = RuntimeConfig(output.endpoint,
        {
            { "127.0.0.1", 0 }
    },
        debug);
    config.system_uuid = uuid;
#ifdef NST_ENABLE_STATISTICS
    nst::Statistics statistics;
#endif
    nst::gateway::Runtime runtime(std::move(config));
#ifdef NST_ENABLE_STATISTICS
    runtime.SetStatistics(statistics);
#endif

    SendTo(runtime.BoundInput(0).endpoint, packet);
    send_behavior = behavior;
    runtime.ForwardOne(0);

    ForwardResult result;
    for(size_t index = 0; behavior == SendBehavior::PASS && index < gateway_send_calls; ++index)
        result.datagrams.push_back(ReceiveFrom(output.socket.Get()).data);
    if(!result.datagrams.empty())
        result.data = result.datagrams.front();
    result.diagnostics = captured_error.Str();
    result.send_calls = gateway_send_calls;
#ifdef NST_ENABLE_STATISTICS
    for(int key = 0; key < NST_STATISTICS_COUNT; ++key)
        result.counters[key] = statistics.Get(static_cast<StatisticsCounter>(key));
#endif
    return result;
}

}

TEST_CASE("Gateway - parses system UUID bytes and rejects malformed UUID options", "[gateway][config][aggregate]")
{
    const auto parsed = Parse({ "--output", "udp://127.0.0.1:9091", "--input", ":9092", "--system-uuid", "00112233-4455-6677-8899-aAbBcCdDeEfF" });
    REQUIRE(parsed.action == nst::gateway_cli::ParseAction::RUN);
    REQUIRE(parsed.config.system_uuid);
    CHECK(*parsed.config.system_uuid == std::array<uint8_t, 16>{ 0x00, 0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77, 0x88, 0x99, 0xaa, 0xbb, 0xcc, 0xdd, 0xee, 0xff });
#ifndef NST_DISABLE_QUIC
    CHECK(parsed.config.quic_tls_overrides.empty());
#endif
    CHECK(Parse({ "-o", "udp://127.0.0.1:1", "-i", ":2", "--system-uuid", "00000000-0000-0000-0000-000000000000" }).action == nst::gateway_cli::ParseAction::RUN);
    CHECK_THAT(nst::gateway_cli::usage("gateway"), Catch::Matchers::ContainsSubstring("--system-uuid UUID"));

    for(const std::string_view invalid : { "", "00112233445566778899aabbccddeeff", "00112233_4455-6677-8899-aabbccddeeff", "00112233-4455-6677-8899-aabbccddeefg",
            "00112233-4455-6677-8899-aabbccddeeffx", "00112233-4455-6677-8899-+abbccddeeff" })
    {
        CAPTURE(invalid);
        CHECK(Parse({ "-o", "udp://127.0.0.1:1", "-i", ":2", "--system-uuid", invalid }).action == nst::gateway_cli::ParseAction::ERROR);
    }
    CHECK(Parse({ "-o", "udp://127.0.0.1:1", "-i", ":2", "--system-uuid" }).action == nst::gateway_cli::ParseAction::ERROR);
    CHECK(Parse({ "-o", "udp://127.0.0.1:1", "-i", ":2", "--system-uuid", "00000000-0000-0000-0000-000000000000", "--system-uuid", "00000000-0000-0000-0000-000000000000" }).action
          == nst::gateway_cli::ParseAction::ERROR);
}

TEST_CASE("Gateway - aggregates a telemetry payload and preserves other payloads", "[gateway][aggregate]")
{
    const std::array<uint8_t, 16> uuid{ 0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15 };
    const auto timeseries = BuildTimeseries({ 0, -10, std::numeric_limits<int32_t>::min(), std::numeric_limits<int32_t>::max() }, { 0, -20, 70000 });
    nst::gateway::Aggregator aggregator(uuid);
    for(const WirePayload &opaque : std::vector<WirePayload>{
            { 1234,                1,                                    { 0xaa }                         },
            { nst::IANA_NVIDIA_ID, 99,                                   { 0x10, 0x20, 0x30 }             },
            { nst::IANA_OCP_ID,    nst::PAYLOAD_TYPE_SENSOR_MANIFEST_V1, BuildManifest({ 0, -30, 90000 }) },
    })
        CheckUnchanged(aggregator, opaque, false);

    const auto aggregated = AggregatePayload({ nst::IANA_OCP_ID, nst::PAYLOAD_TYPE_TIMESERIES_V1, timeseries }, uuid);
    CHECK(aggregated.iana_id == nst::IANA_NVIDIA_ID);
    CHECK(aggregated.type_id == nst::PAYLOAD_TYPE_AGGREGATE_TIMESERIES_V1);
    const auto *aggregate = ReadAggregate(aggregated.data);
    REQUIRE(aggregate->system_id()->size() == uuid.size());
    CHECK(std::memcmp(aggregate->system_id()->data(), uuid.data(), uuid.size()) == 0);
    REQUIRE(aggregate->aggregate_readings()->size() == 1);
    const auto *reading = aggregate->aggregate_readings()->Get(0);
    CHECK(reading->value_type() == protocol::AggregateReadingValue_Timeseries);
    CheckImportedBytes(*reading, timeseries);
}

TEST_CASE("Gateway - adds a system identity around existing aggregate hierarchies", "[gateway][aggregate]")
{
    const auto leaf = BuildTimeseries({ 0, -42 }, { 77 });
    const auto inner = AggregatePayload({ nst::IANA_OCP_ID, nst::PAYLOAD_TYPE_TIMESERIES_V1, leaf }, { 1, 2, 3 });
    const auto middle = AggregatePayload(inner, { 4, 5, 6 });
    const auto outer_payload = AggregatePayload(middle);
    const auto *outer = ReadAggregate(outer_payload.data);
    CHECK(outer->system_id()->Get(0) == 0);
    REQUIRE(outer->aggregate_readings()->size() == 1);
    const auto *wrapped = outer->aggregate_readings()->Get(0);
    CHECK(wrapped->value_type() == protocol::AggregateReadingValue_AggregateSystemReadings);
    CheckImportedBytes(*wrapped, middle.data);
    const auto *middle_aggregate = wrapped->value_as_AggregateSystemReadings();
    CHECK(middle_aggregate->system_id()->Get(0) == 4);
    const auto *inner_reading = middle_aggregate->aggregate_readings()->Get(0);
    CheckImportedBytes(*inner_reading, inner.data);
    const auto *inner_aggregate = inner_reading->value_as_AggregateSystemReadings();
    CHECK(inner_aggregate->system_id()->Get(0) == 1);
    CheckImportedBytes(*inner_aggregate->aggregate_readings()->Get(0), leaf);
}

TEST_CASE("Gateway - aggregation preserves other namespace pairs", "[gateway][aggregate][namespace]")
{
    const auto leaf = BuildTimeseries({ 1 }, {});
    nst::gateway::Aggregator aggregator({});
    for(const WirePayload &opaque : std::vector<WirePayload>{
            { nst::IANA_NVIDIA_ID, nst::PAYLOAD_TYPE_TIMESERIES_V1,           leaf                 },
            { nst::IANA_NVIDIA_ID, nst::PAYLOAD_TYPE_SENSOR_MANIFEST_V1,      BuildManifest({ 1 }) },
            { nst::IANA_OCP_ID,    nst::PAYLOAD_TYPE_AGGREGATE_TIMESERIES_V1, { 1, 2, 3 }          },
    })
        CheckUnchanged(aggregator, opaque, false);

    const auto aggregated = AggregatePayload({ nst::IANA_OCP_ID, nst::PAYLOAD_TYPE_TIMESERIES_V1, leaf });
    CHECK(aggregated.iana_id == nst::IANA_NVIDIA_ID);
    CHECK(aggregated.type_id == nst::PAYLOAD_TYPE_AGGREGATE_TIMESERIES_V1);
    const auto *aggregate = ReadAggregate(aggregated.data);
    REQUIRE(aggregate->aggregate_readings()->size() == 1);
    CheckImportedBytes(*aggregate->aggregate_readings()->Get(0), leaf);
}

TEST_CASE("Gateway - aggregation preserves float64 values and acquisition timestamps", "[gateway][aggregate]")
{
    flatbuffers::FlatBufferBuilder builder;
    const auto samples = builder.CreateVector(std::vector<double>{ 1.25, -2.5, 123456.125 });
    const auto offsets = builder.CreateVector(std::vector<uint16_t>{ 0, 5, 10 });
    const auto instance = protocol::CreateInstanceReadingsFloat64(builder, 1234567890123, 0, offsets, samples);
    const auto instances = protocol::CreateInstanceReadingsArrayFloat64(builder, builder.CreateVector(&instance, 1));
    const auto reading = protocol::CreateReading(builder, -42, protocol::WindowReadings_NONE, 0, protocol::InstanceReadings_InstanceReadingsArrayFloat64, instances.Union());
    const auto snapshot_value = protocol::CreateSnapshotValueFloat64(builder, -0.125);
    const auto snapshot_reading = protocol::CreateSnapshotReading(builder, 0, protocol::SnapshotValue_SnapshotValueFloat64, snapshot_value.Union());
    const auto snapshot = protocol::CreateSnapshot(builder, 9876543210123, builder.CreateVector(&snapshot_reading, 1));
    const auto readings = builder.CreateVector(&reading, 1);
    const auto snapshots = builder.CreateVector(&snapshot, 1);
    const protocol::Namespace device_namespace{ nst::IANA_NVIDIA_ID, 123 };
    const protocol::DeviceURN urn{ device_namespace, 456 };
    builder.Finish(protocol::CreateTimeseries(builder, &urn, readings, snapshots));
    const std::vector<uint8_t> leaf(builder.GetBufferPointer(), builder.GetBufferPointer() + builder.GetSize());
    // Received payloads may start unaligned.
    std::vector<uint8_t> unaligned(leaf.size() + 1);
    std::memcpy(unaligned.data() + 1, leaf.data(), leaf.size());
    nst::gateway::Aggregator aggregator({});
    const auto result = aggregator.Aggregate(nst::IANA_OCP_ID, nst::PAYLOAD_TYPE_TIMESERIES_V1, unaligned.data() + 1, static_cast<uint16_t>(leaf.size()));
    REQUIRE(result.data != nullptr);
    REQUIRE(result.reason == nullptr);
    const std::vector<uint8_t> aggregated(result.data, result.data + result.size);
    const auto *aggregate = ReadAggregate(aggregated);
    const auto *wrapped = aggregate->aggregate_readings()->Get(0);
    CheckImportedBytes(*wrapped, leaf);
    const auto *decoded = wrapped->value_as_Timeseries();
    REQUIRE(decoded != nullptr);
    CHECK(std::memcmp(decoded->device_uuidv8(), &urn, sizeof(urn)) == 0);
    const auto *decoded_reading = decoded->readings()->Get(0);
    CHECK(decoded_reading->sensor_id() == -42);
    const auto *values = decoded_reading->instances_as_InstanceReadingsArrayFloat64()->items()->Get(0);
    CHECK(values->start_ms() == 1234567890123);
    CHECK(values->time_offsets()->Get(2) == 10);
    CHECK(values->values()->Get(0) == 1.25);
    CHECK(values->values()->Get(1) == -2.5);
    CHECK(values->values()->Get(2) == 123456.125);
    const auto *decoded_snapshot = decoded->snapshots()->Get(0);
    CHECK(decoded_snapshot->timestamp_ms() == 9876543210123);
    CHECK(decoded_snapshot->readings()->Get(0)->sensor_id() == 0);
    CHECK(decoded_snapshot->readings()->Get(0)->value_as_SnapshotValueFloat64()->value() == -0.125);
}

TEST_CASE("Gateway - aggregation forwards malformed telemetry unchanged", "[gateway][aggregate]")
{
    const auto valid = BuildTimeseries({ 1 }, {});
    auto bad_root = valid;
    bad_root[0] = 0xff;
    bad_root[1] = 0xff;
    nst::gateway::Aggregator aggregator({});
    for(const WirePayload &malformed : std::vector<WirePayload>{
            { nst::IANA_OCP_ID,    nst::PAYLOAD_TYPE_TIMESERIES_V1,           { 1, 2, 3 } },
            { nst::IANA_OCP_ID,    nst::PAYLOAD_TYPE_TIMESERIES_V1,           bad_root    },
            { nst::IANA_NVIDIA_ID, nst::PAYLOAD_TYPE_AGGREGATE_TIMESERIES_V1, { 1, 2, 3 } },
    })
        CheckUnchanged(aggregator, malformed, true);
    // A failed candidate does not poison the builder for the next payload.
    const auto result = aggregator.Aggregate(nst::IANA_OCP_ID, nst::PAYLOAD_TYPE_TIMESERIES_V1, valid.data(), static_cast<uint16_t>(valid.size()));
    REQUIRE(result.data != nullptr);
    CHECK(result.data != valid.data());
    CHECK(result.reason == nullptr);
}

TEST_CASE("Gateway - aggregation drops size overflow and reuses preallocated builder storage", "[gateway][aggregate]")
{
    CountingAllocator allocator;
    nst::gateway::Aggregator aggregator({}, &allocator);
    REQUIRE(allocator.allocations == 1);
    auto large = BuildTimeseries({ 1 }, {});
    large.resize(65488); // Valid FlatBuffers may include unused trailing bytes.
    const auto oversized = aggregator.Aggregate(nst::IANA_OCP_ID, nst::PAYLOAD_TYPE_TIMESERIES_V1, large.data(), static_cast<uint16_t>(large.size()));
    CHECK(oversized.data == nullptr);
    REQUIRE(oversized.reason != nullptr);
    CHECK_THAT(oversized.reason, Catch::Matchers::ContainsSubstring("65535"));

    const auto leaf = BuildTimeseries({ 0, -1, 12345 }, { 10 });
    for(size_t iteration = 0; iteration < 100; ++iteration)
    {
        const auto result = aggregator.Aggregate(nst::IANA_OCP_ID, nst::PAYLOAD_TYPE_TIMESERIES_V1, leaf.data(), static_cast<uint16_t>(leaf.size()));
        REQUIRE(result.data != nullptr);
        REQUIRE(result.reason == nullptr);
        const std::vector<uint8_t> aggregated(result.data, result.data + result.size);
        const auto *aggregate = ReadAggregate(aggregated);
        CHECK(aggregate->aggregate_readings()->size() == 1);
    }
    CHECK(allocator.allocations == 1);
}

TEST_CASE("Gateway C API - copies UUID bytes and supports disabling and re-enabling aggregation", "[gateway][c-api][network][aggregate]")
{
    CHECK(nst_gateway_set_system_uuid(nullptr, nullptr) == NST_GATEWAY_STATUS_INVALID_ARGUMENT);
    const auto packet = MakeContainer({
        { nst::IANA_OCP_ID, nst::PAYLOAD_TYPE_TIMESERIES_V1, BuildTimeseries({ 0, -10, 70000 }, { -20 }) }
    });
    for(const bool enabled : { false, true })
    {
        CGatewayPtr gateway = CreateCGateway();
        BoundSocket output = BindLoopback(AF_INET);
        const auto input = AvailableLoopbackEndpoint();
        REQUIRE(SetUdpOutput(gateway.get(), output.endpoint) == NST_GATEWAY_STATUS_OK);
        REQUIRE(nst_gateway_add_input(gateway.get(), input.host.c_str(), input.port) == NST_GATEWAY_STATUS_OK);
        std::array<uint8_t, 16> uuid{};
        REQUIRE(nst_gateway_set_system_uuid(gateway.get(), uuid.data()) == NST_GATEWAY_STATUS_OK);
        REQUIRE(nst_gateway_set_system_uuid(gateway.get(), nullptr) == NST_GATEWAY_STATUS_OK);
        if(enabled)
            REQUIRE(nst_gateway_set_system_uuid(gateway.get(), uuid.data()) == NST_GATEWAY_STATUS_OK);
        uuid.fill(0xff);
        REQUIRE(nst_gateway_start(gateway.get()) == NST_GATEWAY_STATUS_OK);
        CHECK(nst_gateway_set_system_uuid(gateway.get(), uuid.data()) == NST_GATEWAY_STATUS_INVALID_STATE);
        CHECK(nst_gateway_set_system_uuid(gateway.get(), nullptr) == NST_GATEWAY_STATUS_INVALID_STATE);
        SendTo(input, packet);
        const auto received = ReceiveFrom(output.socket.Get()).data;
        if(enabled)
            CHECK(received == AggregatePacket(packet));
        else
            CHECK(received == packet);
        REQUIRE(nst_gateway_stop(gateway.get()) == NST_GATEWAY_STATUS_OK);
        REQUIRE(nst_gateway_wait(gateway.get()) == NST_GATEWAY_STATUS_OK);
        CHECK(nst_gateway_set_system_uuid(gateway.get(), nullptr) == NST_GATEWAY_STATUS_INVALID_STATE);
    }
}

TEST_CASE("Gateway - aggregation reserves verifier depth for its new wrapper", "[gateway][aggregate]")
{
    flatbuffers::FlatBufferBuilder builder;
    auto value = protocol::CreateTimeseries(builder).Union();
    auto type = protocol::AggregateReadingValue_Timeseries;
    flatbuffers::Offset<protocol::AggregateSystemReadings> aggregate;
    for(size_t depth = 0; depth < 31; ++depth)
    {
        const auto reading = protocol::CreateAggregateReading(builder, type, value);
        const auto readings = builder.CreateVector(&reading, 1);
        aggregate = protocol::CreateAggregateSystemReadings(builder, 0, readings);
        value = aggregate.Union();
        type = protocol::AggregateReadingValue_AggregateSystemReadings;
    }
    builder.Finish(aggregate);
    std::vector<uint8_t> payload(builder.GetBufferPointer(), builder.GetBufferPointer() + builder.GetSize());
    REQUIRE(ReadAggregate(payload) != nullptr);
    nst::gateway::Aggregator aggregator({});
    const auto result = aggregator.Aggregate(nst::IANA_NVIDIA_ID, nst::PAYLOAD_TYPE_AGGREGATE_TIMESERIES_V1, payload.data(), static_cast<uint16_t>(payload.size()));
    CHECK(result.data == payload.data());
    CHECK(result.size == payload.size());
    REQUIRE(result.reason != nullptr);
    CHECK_THAT(result.reason, Catch::Matchers::ContainsSubstring("nesting"));
}

TEST_CASE("Gateway - aggregation reports invalid traffic and attempts transport sends once", "[gateway][aggregate][network][debug]")
{
    const std::array<uint8_t, 16> uuid{};
    const auto malformed = MakeContainer({
        { nst::IANA_OCP_ID, nst::PAYLOAD_TYPE_TIMESERIES_V1, { 1, 2, 3 } }
    });
    const auto quiet = ForwardThroughGateway(malformed, false, SendBehavior::PASS, uuid);
    CHECK(quiet.data == malformed);
    CHECK(quiet.diagnostics.empty());
    const auto debug = ForwardThroughGateway(malformed, true, SendBehavior::PASS, uuid);
    CHECK(debug.data == malformed);
    CHECK_THAT(debug.diagnostics, Catch::Matchers::ContainsSubstring("forwarded payload unchanged: invalid telemetry"));

    const auto packet = MakeContainer({
        { nst::IANA_OCP_ID, nst::PAYLOAD_TYPE_TIMESERIES_V1, BuildTimeseries({ 1 }, {}) }
    });
    CHECK(ForwardThroughGateway(packet, false, SendBehavior::PASS, uuid).data == AggregatePacket(packet));
    for(const auto behavior : { SendBehavior::FAIL_EIO, SendBehavior::FAIL_EINTR, SendBehavior::INCOMPLETE })
    {
        const auto result = ForwardThroughGateway(packet, true, behavior, uuid);
        CHECK(result.send_calls == 1);
        CHECK_THAT(result.diagnostics, Catch::Matchers::ContainsSubstring("dropped"));
    }
    auto large = BuildTimeseries({ 1 }, {});
    large.resize(65488);
    const auto oversized = ForwardThroughGateway(MakeContainer({
                                                     { nst::IANA_OCP_ID, nst::PAYLOAD_TYPE_TIMESERIES_V1, large }
    }),
        true, SendBehavior::PASS, uuid);
    CHECK(oversized.send_calls == 0);
    CHECK_THAT(oversized.diagnostics, Catch::Matchers::ContainsSubstring("type 3 payload exceeds 65535"));
}

TEST_CASE("Gateway C API - aggregates concurrent inputs and continues after oversize drops", "[gateway][c-api][network][aggregate]")
{
    CGatewayPtr gateway = CreateCGateway();
    BoundSocket output = BindLoopback(AF_INET);
    BoundSocket first_input = BindLoopback(AF_INET);
    BoundSocket second_input = BindLoopback(AF_INET);
    REQUIRE(SetUdpOutput(gateway.get(), output.endpoint) == NST_GATEWAY_STATUS_OK);
    REQUIRE(nst_gateway_add_input(gateway.get(), first_input.endpoint.host.c_str(), first_input.endpoint.port) == NST_GATEWAY_STATUS_OK);
    REQUIRE(nst_gateway_add_input(gateway.get(), second_input.endpoint.host.c_str(), second_input.endpoint.port) == NST_GATEWAY_STATUS_OK);
    const std::array<uint8_t, 16> uuid{ 0x11, 0x22, 0xff, 0x80, 0x42 };
    REQUIRE(nst_gateway_set_system_uuid(gateway.get(), uuid.data()) == NST_GATEWAY_STATUS_OK);
    first_input.socket = Socket{};
    second_input.socket = Socket{};
    REQUIRE(nst_gateway_start(gateway.get()) == NST_GATEWAY_STATUS_OK);

    auto large = BuildTimeseries({ 1 }, {});
    large.resize(65488);
    SendTo(first_input.endpoint, MakeContainer({
                                     { nst::IANA_OCP_ID, nst::PAYLOAD_TYPE_TIMESERIES_V1, large }
    }));
    const auto first = MakeContainer({
        { nst::IANA_OCP_ID, nst::PAYLOAD_TYPE_TIMESERIES_V1, BuildTimeseries({ 1 }, {}) }
    });
    const auto second = MakeContainer({
        { nst::IANA_OCP_ID, nst::PAYLOAD_TYPE_TIMESERIES_V1, BuildTimeseries({ 2 }, {}) }
    });
    SendTo(first_input.endpoint, first);
    SendTo(second_input.endpoint, second);
    const auto first_received = ReceiveFrom(output.socket.Get()).data;
    const auto second_received = ReceiveFrom(output.socket.Get()).data;
    CHECK(std::set<std::vector<uint8_t>>{ first_received, second_received } == std::set<std::vector<uint8_t>>{ AggregatePacket(first, uuid), AggregatePacket(second, uuid) });
    REQUIRE(nst_gateway_stop(gateway.get()) == NST_GATEWAY_STATUS_OK);
    REQUIRE(nst_gateway_wait(gateway.get()) == NST_GATEWAY_STATUS_OK);
}

extern "C" ssize_t __real_send(int socket_fd, const void *message, size_t length, int flags);
extern "C" ssize_t __real_recv(int socket_fd, void *buffer, size_t length, int flags);
extern "C" ssize_t __real_recvfrom(int socket_fd, void *buffer, size_t length, int flags, sockaddr *address, socklen_t *address_length);
extern "C" int __real_accept4(int socket_fd, sockaddr *address, socklen_t *length, int flags);
extern "C" int __real_setsockopt(int socket_fd, int level, int option, const void *value, socklen_t length);
extern "C" int __real_getsockopt(int socket_fd, int level, int option, void *value, socklen_t *length);

extern "C" int __wrap_setsockopt(int socket_fd, int level, int option, const void *value, socklen_t length)
{
    auto &behavior = receive_buffer_behavior;
    if(behavior.active && level == SOL_SOCKET && option == SO_RCVBUF)
    {
        int requested_size = 0;
        std::memcpy(&requested_size, value, sizeof(requested_size));
        behavior.set_calls.emplace_back(socket_fd, requested_size);
        if(behavior.set_error != 0 && behavior.set_calls.size() == behavior.failure_call)
        {
            errno = behavior.set_error;
            return -1;
        }
        if(behavior.reported_size)
            return 0;
    }
    return __real_setsockopt(socket_fd, level, option, value, length);
}

extern "C" int __wrap_getsockopt(int socket_fd, int level, int option, void *value, socklen_t *length)
{
    auto &behavior = receive_buffer_behavior;
    if(behavior.active && level == SOL_SOCKET && option == SO_RCVBUF)
    {
        behavior.get_calls.push_back(socket_fd);
        if(behavior.get_error != 0 && behavior.get_calls.size() == behavior.failure_call)
        {
            errno = behavior.get_error;
            return -1;
        }
        if(behavior.reported_size)
        {
            std::memcpy(value, &*behavior.reported_size, sizeof(int));
            *length = sizeof(int);
            return 0;
        }
    }
    return __real_getsockopt(socket_fd, level, option, value, length);
}

extern "C" int __wrap_accept4(int socket_fd, sockaddr *address, socklen_t *length, int flags)
{
    if(const int failure = accept_failure.exchange(0); failure != 0)
    {
        errno = failure;
        return -1;
    }
    return __real_accept4(socket_fd, address, length, flags);
}

// Injected send behaviour shared by send and sendto; real sends the message.
template<typename RealSend>
static ssize_t injected_send(size_t length, RealSend real)
{
    ++gateway_send_calls;
    switch(send_behavior.load())
    {
    case SendBehavior::FAIL_EIO:
        errno = EIO;
        return -1;
    case SendBehavior::FAIL_EINTR:
        errno = EINTR;
        return -1;
    case SendBehavior::FAIL_EMSGSIZE_ABOVE_LIMIT:
        if(length > gateway_send_size_limit.load())
        {
            errno = EMSGSIZE;
            return -1;
        }
        return real();
    case SendBehavior::INCOMPLETE:
        return length == 0 ? 0 : static_cast<ssize_t>(length - 1);
    case SendBehavior::PASS:
        return real();
    }

    errno = EIO;
    return -1;
}


extern "C" ssize_t __wrap_send(int socket_fd, const void *message, size_t length, int flags)
{
    return injected_send(length, [&] { return __real_send(socket_fd, message, length, flags); });
}


extern "C" ssize_t __wrap_sendto(int socket_fd, const void *message, size_t length, int flags, const sockaddr *address, socklen_t address_length)
{
    return injected_send(length,
        [&]
        {
            if(!record_sends.load())
                return __real_sendto(socket_fd, message, length, flags, address, address_length);
            const auto *bytes = static_cast<const uint8_t *>(message);
            const std::scoped_lock lock(recorded_sends_mutex);
            recorded_sends.emplace_back(bytes, bytes + length);
            return static_cast<ssize_t>(length);
        });
}


// Injected receive behaviour shared by recv and recvfrom; returns the errno to fail with, or 0.
static int injected_receive_error()
{
    ++gateway_receive_calls;

    int remaining = receive_interrupts.load();
    while(remaining > 0)
    {
        if(receive_interrupts.compare_exchange_weak(remaining, remaining - 1))
            return EINTR;
    }
    return receive_failure.load();
}


extern "C" ssize_t __wrap_recv(int socket_fd, void *buffer, size_t length, int flags)
{
    if(const int error_number = injected_receive_error(); error_number != 0)
    {
        errno = error_number;
        return -1;
    }
    return __real_recv(socket_fd, buffer, length, flags);
}


extern "C" ssize_t __wrap_recvfrom(int socket_fd, void *buffer, size_t length, int flags, sockaddr *address, socklen_t *address_length)
{
    if(const int error_number = injected_receive_error(); error_number != 0)
    {
        errno = error_number;
        return -1;
    }
    return __real_recvfrom(socket_fd, buffer, length, flags, address, address_length);
}


TEST_CASE("Gateway - parses output, inputs, and debug", "[gateway][config]")
{
#ifndef NST_DISABLE_QUIC
    const auto result = Parse({ "--debug", "-o", "quic://collector.example.com:9091", "--quic-ca", "/ca.pem", "--quic-server-name", "collector.example.com", "--input", ":10001", "-i",
        "127.0.0.1:10002", "--input", "[2001:db8::1]:10003" });
#else
    const auto result = Parse({ "--debug", "-o", "udp://collector.example.com:9091", "--input", ":10001", "-i", "127.0.0.1:10002", "--input", "[2001:db8::1]:10003" });
#endif

    REQUIRE(result.action == nst::gateway_cli::ParseAction::RUN);
    CHECK(result.config.debug);
#ifndef NST_DISABLE_QUIC
    CHECK(result.config.output_uri == "quic://collector.example.com:9091");
    REQUIRE(result.config.quic_tls_overrides.size() == 2);
    CHECK(result.config.quic_tls_overrides.at("ca") == "/ca.pem");
    CHECK(result.config.quic_tls_overrides.at("server_name") == "collector.example.com");
    CHECK_FALSE(result.config.quic_mode);
    CHECK(nst::gateway::OutputConfig{}.quic_mode == nst::gateway::QuicMode::STREAM);
#else
    CHECK(result.config.output_uri == "udp://collector.example.com:9091");
#endif
    REQUIRE(result.config.inputs.size() == 3);
    CHECK((result.config.inputs[0] == nst::gateway_cli::Endpoint{ "", 10001, false, "" }));
    CHECK((result.config.inputs[1] == nst::gateway_cli::Endpoint{ "127.0.0.1", 10002, false, "" }));
    CHECK((result.config.inputs[2] == nst::gateway_cli::Endpoint{ "2001:db8::1", 10003, false, "" }));
}

TEST_CASE("Gateway - parses TCP inputs independently of UDP", "[gateway][config]")
{
    const auto parsed = Parse({ "--output", "udp://127.0.0.1:9091", "--input", "127.0.0.1:9092", "--tcp-input", "tcp://:9092?listen&max_clients=4", "-i", ":9093" });
    REQUIRE(parsed.action == nst::gateway_cli::ParseAction::RUN);
    REQUIRE(parsed.config.inputs.size() == 3);
    CHECK_FALSE(parsed.config.inputs[0].tcp);
    CHECK(parsed.config.inputs[1].tcp);
    CHECK(parsed.config.inputs[1].uri == "tcp://:9092?listen&max_clients=4");
    CHECK_FALSE(parsed.config.inputs[2].tcp);
    // TCP URIs are validated by the C API, so the CLI passes even invalid ones through unchanged.
    const auto raw = Parse({ "--output", "udp://127.0.0.1:9091", "--tcp-input", "127.0.0.1:9092" });
    REQUIRE(raw.action == nst::gateway_cli::ParseAction::RUN);
    CHECK(raw.config.inputs[0].uri == "127.0.0.1:9092");
    CHECK(Parse({ "--output", "udp://127.0.0.1:9091", "--tcp-input" }).action == nst::gateway_cli::ParseAction::ERROR);
    // --input passes any URI through for nst_gateway_add_input_uri
    const auto uri_inputs = Parse({ "--output", "udp://127.0.0.1:9091", "--input", "tcp://127.0.0.1:9092", "-i", "udp://:9093?listen" });
    REQUIRE(uri_inputs.action == nst::gateway_cli::ParseAction::RUN);
    CHECK((uri_inputs.config.inputs[0] == nst::gateway_cli::Endpoint{ "", 0, false, "tcp://127.0.0.1:9092" }));
    CHECK((uri_inputs.config.inputs[1] == nst::gateway_cli::Endpoint{ "", 0, false, "udp://:9093?listen" }));
    CHECK_THAT(nst::gateway_cli::usage("gateway"), Catch::Matchers::ContainsSubstring("--tcp-input URI"));
}

TEST_CASE("Gateway - validates UDP receive buffer options", "[gateway][config][receive-buffer]")
{
    CHECK(Parse({ "-o", "udp://127.0.0.1:1", "-i", ":2" }).config.udp_receive_buffer_size == 0);
    for(const auto value : { "1", "4194304", "1073741823" })
    {
        const auto parsed = Parse({ "-o", "udp://127.0.0.1:1", "-i", ":2", "--udp-receive-buffer-size", value });
        REQUIRE(parsed.action == nst::gateway_cli::ParseAction::RUN);
        CHECK(parsed.config.udp_receive_buffer_size == std::stoul(value));
    }
    for(const auto value : { "", "0", "-1", "+1", "1.5", "4MiB", "0x400000", " 123", "123 ", "1073741824", "4294967296", "99999999999999999999" })
        CHECK(Parse({ "-o", "udp://127.0.0.1:1", "-i", ":2", "--udp-receive-buffer-size", value }).action == nst::gateway_cli::ParseAction::ERROR);
    CHECK(Parse({ "-o", "udp://127.0.0.1:1", "-i", ":2", "--udp-receive-buffer-size" }).action == nst::gateway_cli::ParseAction::ERROR);
    CHECK(Parse({ "-o", "udp://127.0.0.1:1", "-i", ":2", "--udp-receive-buffer-size", "1", "--udp-receive-buffer-size", "2" }).action == nst::gateway_cli::ParseAction::ERROR);
    CHECK_THAT(nst::gateway_cli::usage("gateway"), Catch::Matchers::ContainsSubstring("--udp-receive-buffer-size BYTES"));
    CHECK_THAT(nst::gateway_cli::usage("gateway"), Catch::Matchers::ContainsSubstring("startup fails if unmet"));
}

TEST_CASE("Gateway - applies the receive buffer to every UDP input socket only", "[gateway][network][receive-buffer]")
{
    ReceiveBufferGuard guard;
    const uint32_t request = GENERATE(4194304u, static_cast<uint32_t>(std::numeric_limits<int>::max() / 2));
    receive_buffer_behavior.reported_size = GENERATE(false, true) ? std::numeric_limits<int>::max() : static_cast<int>(request * 2);
    BoundSocket output = BindLoopback(AF_INET);
    auto config = RuntimeConfig(output.endpoint, {
                                                     { "",          0 },
                                                     { "127.0.0.1", 0 }
    });
    config.inputs.push_back({
        { "127.0.0.1", 0 },
        nst::gateway::InputTransport::TCP,
        nst::TcpOptions{},
        nst::network::Role::LISTEN,
        nst::UdpOptions{},
    });
    config.udp_receive_buffer_size = request;
    nst::gateway::Runtime runtime(std::move(config));

    REQUIRE(receive_buffer_behavior.set_calls.size() == runtime.BoundInputCount() - 1);
    REQUIRE(receive_buffer_behavior.get_calls.size() == receive_buffer_behavior.set_calls.size());
    size_t udp_index = 0;
    for(size_t index = 0; index < runtime.BoundInputCount(); ++index)
    {
        const auto &input = runtime.BoundInput(index);
        if(input.transport == nst::gateway::InputTransport::TCP)
            continue;
        const auto [descriptor, requested_size] = receive_buffer_behavior.set_calls[udp_index];
        CHECK(requested_size == static_cast<int>(request));
        CHECK(receive_buffer_behavior.get_calls[udp_index] == descriptor);
        sockaddr_storage address{};
        socklen_t length = sizeof(address);
        REQUIRE(getsockname(descriptor, reinterpret_cast<sockaddr *>(&address), &length) == 0);
        CHECK(address.ss_family == input.address_family);
        const auto port = address.ss_family == AF_INET ? ntohs(reinterpret_cast<const sockaddr_in *>(&address)->sin_port) : ntohs(reinterpret_cast<const sockaddr_in6 *>(&address)->sin6_port);
        CHECK(port == input.endpoint.port);
        ++udp_index;
    }
}

TEST_CASE("UDP connect endpoints apply the requested receive buffer", "[network][receive-buffer]")
{
    ReceiveBufferGuard guard;
    receive_buffer_behavior.reported_size = 8388608;
    const auto transport = nst::NetworkTransport::Create("udp://127.0.0.1:9000?receive_buffer_size=4194304");
    REQUIRE(receive_buffer_behavior.set_calls.size() == 1);
    REQUIRE(receive_buffer_behavior.get_calls.size() == 1);
    const auto [descriptor, requested_size] = receive_buffer_behavior.set_calls.front();
    CHECK(requested_size == 4194304);
    CHECK(receive_buffer_behavior.get_calls.front() == descriptor);
}

TEST_CASE("Gateway C API - validates and clears the UDP receive buffer request", "[gateway][c-api][receive-buffer]")
{
    ReceiveBufferGuard guard;
    CHECK(nst_gateway_set_udp_receive_buffer_size(nullptr, 1) == NST_GATEWAY_STATUS_INVALID_ARGUMENT);
    CGatewayPtr gateway = CreateCGateway();
    CHECK(nst_gateway_set_udp_receive_buffer_size(gateway.get(), std::numeric_limits<int>::max() / 2) == NST_GATEWAY_STATUS_OK);
    CHECK(nst_gateway_set_udp_receive_buffer_size(gateway.get(), std::numeric_limits<int>::max() / 2 + 1u) == NST_GATEWAY_STATUS_INVALID_ARGUMENT);
    CHECK(nst_gateway_set_udp_receive_buffer_size(gateway.get(), std::numeric_limits<uint32_t>::max()) == NST_GATEWAY_STATUS_INVALID_ARGUMENT);
    REQUIRE(nst_gateway_set_udp_receive_buffer_size(gateway.get(), 4194304) == NST_GATEWAY_STATUS_OK);
    REQUIRE(nst_gateway_set_udp_receive_buffer_size(gateway.get(), 0) == NST_GATEWAY_STATUS_OK);
    BoundSocket output = BindLoopback(AF_INET);
    const auto input = AvailableLoopbackEndpoint();
    REQUIRE(SetUdpOutput(gateway.get(), output.endpoint) == NST_GATEWAY_STATUS_OK);
    REQUIRE(nst_gateway_add_input(gateway.get(), input.host.c_str(), input.port) == NST_GATEWAY_STATUS_OK);
    REQUIRE(nst_gateway_start(gateway.get()) == NST_GATEWAY_STATUS_OK);
    CHECK(receive_buffer_behavior.set_calls.empty());
    CHECK(receive_buffer_behavior.get_calls.empty());
    CHECK(nst_gateway_set_udp_receive_buffer_size(gateway.get(), 1) == NST_GATEWAY_STATUS_INVALID_STATE);
    CHECK(nst_gateway_set_udp_receive_buffer_size(gateway.get(), 0) == NST_GATEWAY_STATUS_INVALID_STATE);
    REQUIRE(nst_gateway_stop(gateway.get()) == NST_GATEWAY_STATUS_OK);
    REQUIRE(nst_gateway_wait(gateway.get()) == NST_GATEWAY_STATUS_OK);
    CHECK(nst_gateway_set_udp_receive_buffer_size(gateway.get(), 0) == NST_GATEWAY_STATUS_INVALID_STATE);
}

TEST_CASE("Gateway C API - receive buffer failures abort startup and release inputs", "[gateway][c-api][network][receive-buffer]")
{
    SocketBehaviorGuard socket_guard;
    ReceiveBufferGuard buffer_guard;
    receive_buffer_behavior.reported_size = 8388608;
    receive_buffer_behavior.failure_call = 2;
    std::string expected_error;
    SECTION("set fails after binding the first input")
    {
        receive_buffer_behavior.set_error = EIO;
        expected_error = "failed to set";
    }
    SECTION("query fails after binding the first input")
    {
        receive_buffer_behavior.get_error = EIO;
        expected_error = "failed to query";
    }
    SECTION("Linux clamps the request")
    {
        receive_buffer_behavior.reported_size = 5242880;
        expected_error = "Linux reported 5242880 bytes, expected at least 8388608; check net.core.rmem_max";
    }

    BoundSocket output = BindLoopback(AF_INET);
    const auto first_input = AvailableLoopbackEndpoint();
    const auto second_input = AvailableLoopbackEndpoint();
    CGatewayPtr gateway = CreateCGateway();
    REQUIRE(SetUdpOutput(gateway.get(), output.endpoint) == NST_GATEWAY_STATUS_OK);
    REQUIRE(nst_gateway_add_input(gateway.get(), first_input.host.c_str(), first_input.port) == NST_GATEWAY_STATUS_OK);
    REQUIRE(nst_gateway_add_input(gateway.get(), second_input.host.c_str(), second_input.port) == NST_GATEWAY_STATUS_OK);
    REQUIRE(nst_gateway_set_udp_receive_buffer_size(gateway.get(), 4194304) == NST_GATEWAY_STATUS_OK);
    REQUIRE(nst_gateway_start(gateway.get()) == NST_GATEWAY_STATUS_RUNTIME_ERROR);
    const auto error = CGatewayLastError(gateway.get());
    CHECK_THAT(error, Catch::Matchers::ContainsSubstring(expected_error));
    CHECK_THAT(error, Catch::Matchers::ContainsSubstring("requested 4194304 bytes"));
    CHECK_THAT(error, Catch::Matchers::ContainsSubstring(CliEndpoint(receive_buffer_behavior.set_calls.size() == 1 ? first_input : second_input)));
    CHECK(gateway_receive_calls == 0);
    for(const auto &[descriptor, requested_size] : receive_buffer_behavior.set_calls)
    {
        sockaddr_storage address{};
        socklen_t length = sizeof(address);
        CHECK(getsockname(descriptor, reinterpret_cast<sockaddr *>(&address), &length) == -1);
        CHECK(errno == EBADF);
    }
    CHECK(nst_gateway_set_udp_receive_buffer_size(gateway.get(), 0) == NST_GATEWAY_STATUS_INVALID_STATE);
}

#ifndef NST_DISABLE_QUIC
TEST_CASE("Gateway - selects QUIC mode and rejects malformed mode options", "[gateway][config][quic]")
{
    const auto stream = Parse({ "-o", "quic://localhost:9091", "-i", ":9092", "--quic-mode", "stream" });
    REQUIRE(stream.action == nst::gateway_cli::ParseAction::RUN);
    CHECK(stream.config.quic_mode == NST_GATEWAY_QUIC_MODE_STREAM);
    const auto datagram = Parse({ "--quic-mode", "datagram", "-o", "quic://localhost:9091", "-i", ":9092" });
    REQUIRE(datagram.action == nst::gateway_cli::ParseAction::RUN);
    CHECK(datagram.config.quic_mode == NST_GATEWAY_QUIC_MODE_DATAGRAM);
    for(const auto invalid : { "", "STREAM", "unknown" })
        CHECK(Parse({ "-o", "quic://localhost:9091", "-i", ":9092", "--quic-mode", invalid }).action == nst::gateway_cli::ParseAction::ERROR);
    CHECK(Parse({ "-o", "quic://localhost:9091", "-i", ":9092", "--quic-mode" }).action == nst::gateway_cli::ParseAction::ERROR);
    CHECK(Parse({ "-o", "quic://localhost:9091", "-i", ":9092", "--quic-mode", "stream", "--quic-mode", "datagram" }).action == nst::gateway_cli::ParseAction::ERROR);
    CHECK_THAT(nst::gateway_cli::usage("gateway"), Catch::Matchers::ContainsSubstring("--quic-mode stream|datagram"));
    CHECK_THAT(nst::gateway_cli::usage("gateway"), Catch::Matchers::ContainsSubstring("default: stream"));
}
#endif

TEST_CASE("Gateway - help documents endpoint rules", "[gateway][config]")
{
    CHECK(Parse({ "--help" }).action == nst::gateway_cli::ParseAction::HELP);
    CHECK(Parse({ "-h" }).action == nst::gateway_cli::ParseAction::HELP);

    const std::string usage = nst::gateway_cli::usage("gateway");
    CHECK_THAT(usage, Catch::Matchers::ContainsSubstring("HOST:PORT"));
#ifndef NST_DISABLE_QUIC
    CHECK_THAT(usage, Catch::Matchers::ContainsSubstring("udp:// or quic://"));
    CHECK_THAT(usage, Catch::Matchers::ContainsSubstring("CA bundle replacing system trust"));
    CHECK_THAT(usage, Catch::Matchers::ContainsSubstring("--quic-server-name"));
#else
    CHECK_THAT(usage, Catch::Matchers::ContainsSubstring("udp:// output"));
    CHECK_THAT(usage, !Catch::Matchers::ContainsSubstring("quic", Catch::CaseSensitive::No));
#endif
    CHECK_THAT(usage, Catch::Matchers::ContainsSubstring("empty input host"));
    CHECK_THAT(usage, Catch::Matchers::ContainsSubstring("quoted"));
}

TEST_CASE("Gateway - rejects invalid configurations", "[gateway][config]")
{
    const std::vector<std::vector<std::string_view>> invalid_arguments{
        {},
        { "--output", "udp://127.0.0.1:9091" },
        { "--input", ":10001" },
        { "--output" },
        { "--output", "udp://127.0.0.1:9091", "--input" },
        { "--output", "udp://127.0.0.1:9091", "--input", ":0" },
        { "--output", "udp://127.0.0.1:9091", "--input", ":65536" },
        { "--output", "udp://127.0.0.1:9091", "--input", "::1:10001" },
        { "--output", "udp://127.0.0.1:9091", "--input", ":10001:" },
        { "--output", "udp://127.0.0.1:9091", "--input", ":10001:-1" },
        { "--output", "udp://127.0.0.1:9091", "--input", ":10001:0x" },
        { "--output", "udp://127.0.0.1:9091", "--input", ":10001:65536" },
        { "--output", "udp://127.0.0.1:9091", "--input", ":10001:1:2" },
        { "--output", "udp://127.0.0.1:9091", "--input", ":10001", "--input", ":10001:2" },
        { "--output", "udp://127.0.0.1:9091", "--output", "udp://127.0.0.1:9092", "--input", ":10001" },
        { "--output", "udp://127.0.0.1:9091", "--input", ":10001", "--debug", "--debug" },
        { "--output", "udp://127.0.0.1:9091", "--input", ":10001", "--quic-ca", "a", "--quic-ca", "b" },
        { "--output", "udp://127.0.0.1:9091", "--input", ":10001", "--unknown" },
        { "--output=udp://127.0.0.1:9091", "--input", ":10001" },
    };

    for(const auto &arguments : invalid_arguments)
    {
        INFO("argument count: " << arguments.size());
        const auto result = nst::gateway_cli::parse_arguments(arguments);
        CHECK(result.action == nst::gateway_cli::ParseAction::ERROR);
        CHECK_FALSE(result.error.empty());
    }

    const auto deferred_uri_validation = Parse({ "--output", "not-a-uri", "--input", ":10001" });
    CHECK(deferred_uri_validation.action == nst::gateway_cli::ParseAction::RUN);
}

TEST_CASE("Gateway executable reports output URI and QUIC TLS errors", "[gateway][cli]")
{
    const std::vector<std::pair<std::vector<std::string>, std::string_view>> cases{
        { { "--output", "not-a-uri", "--input", ":10001" },                                                 "scheme://host:port"                         },
#ifndef NST_DISABLE_QUIC
        { { "--output", "udp://127.0.0.1:9091", "--quic-mode", "stream", "--input", ":10001" },             "QUIC mode cannot be used with a UDP output" },
        { { "--output", "udp://127.0.0.1:9091", "--quic-mode", "datagram", "--input", ":10001" },           "QUIC mode cannot be used with a UDP output" },
        { { "--output", "udp://127.0.0.1:9091", "--quic-ca", "ca.pem", "--input", ":10001" },               "cannot be used with a UDP output"           },
        { { "--output", "quic://127.0.0.1:9091", "--quic-client-cert", "client.pem", "--input", ":10001" }, "must be provided together"                  },
        { { "--output", "quic://:9?listen&cert=c&key=k", "--quic-client-cert", "", "--input", ":10001" },   "must be provided together"                  },
#else
        // Without QUIC the scheme and the --quic-* options are unknown, like any other unsupported value.
        { { "--output", "quic://127.0.0.1:9091", "--input", ":10001" }, "output URI scheme must be udp" },
        { { "--output", "udp://127.0.0.1:9091", "--quic-ca", "ca.pem", "--input", ":10001" }, "unknown option '--quic-ca'" },
        { { "--output", "udp://127.0.0.1:9091", "--quic-mode", "stream", "--input", ":10001" }, "unknown option '--quic-mode'" },
#endif
    };

    for(const auto &[arguments, expected_error] : cases)
    {
        const CliRunResult result = RunGatewayForError(arguments);
        INFO(result.standard_error);
        REQUIRE(WIFEXITED(result.status));
        CHECK(WEXITSTATUS(result.status) == 1);
        CHECK_THAT(result.standard_error, Catch::Matchers::ContainsSubstring(std::string(expected_error)));
    }
}

TEST_CASE("Common URI parser validates canonical endpoint URIs", "[gateway][uri]")
{
    const nst::network::UriParseResult udp = nst::network::parse_uri("udp://collector.example.com:1");
    REQUIRE(udp);
    CHECK(udp.uri.scheme == "udp");
    CHECK(udp.uri.host == "collector.example.com");
    CHECK(udp.uri.port == 1);

    const nst::network::UriParseResult ipv6 = nst::network::parse_uri("quic://[2001:db8::1]:65535");
    REQUIRE(ipv6);
    CHECK(ipv6.uri.scheme == "quic");
    CHECK(ipv6.uri.host == "2001:db8::1");
    CHECK(ipv6.uri.port == 65535);

    const nst::network::UriParseResult extended_scheme = nst::network::parse_uri("x1+.-://host:9");
    REQUIRE(extended_scheme);
    CHECK(extended_scheme.uri.scheme == "x1+.-");

    std::string owned_source = "UDP://192.0.2.1:42";
    const nst::network::UriParseResult copied = nst::network::parse_uri(owned_source);
    REQUIRE(copied);
    owned_source.assign(owned_source.size(), 'x');
    CHECK(copied.uri.scheme == "udp");
    CHECK(copied.uri.host == "192.0.2.1");
    CHECK(copied.uri.port == 42);
    CHECK(copied.uri.query.empty());

    const nst::network::UriParseResult wildcard = nst::network::parse_uri("tcp://:9091?listen&max_clients=2");
    REQUIRE(wildcard);
    CHECK(wildcard.uri.host.empty());
    CHECK(wildcard.uri.port == 9091);
    CHECK(wildcard.uri.query == "listen&max_clients=2");

    const nst::network::UriParseResult bracketed_query = nst::network::parse_uri("tcp://[::1]:1?listen");
    REQUIRE(bracketed_query);
    CHECK(bracketed_query.uri.host == "::1");
    CHECK(bracketed_query.uri.query == "listen");

    const std::vector<std::string_view> invalid{
        "",
        "127.0.0.1:9091",
        "://127.0.0.1:9091",
        "1udp://127.0.0.1:9091",
        "ud_p://127.0.0.1:9091",
        "udp://",
        "udp://?query",
        "udp://:",
        "udp://127.0.0.1",
        "udp://host:",
        "udp://bad host:9091",
        "udp://bad\x7fhost:9091",
        "udp://127.0.0.1:0",
        "udp://127.0.0.1:-1",
        "udp://127.0.0.1:65536",
        "udp://127.0.0.1:12x",
        "udp://2001:db8::1:9091",
        "udp://host]:9091",
        "udp://[::1:9091",
        "udp://[[::1]:9091",
        "udp://[::1]]:9091",
        "udp://[]:9091",
        "udp://[:: 1]:9091",
        "udp://[::1]",
        "udp://[::1]9091",
        "udp://[host]:9091",
        "udp://user@host:9091",
        "udp://host:9091/path",
        "udp://host:9091/path?query",
        "udp://host:9091#fragment",
        "udp://host:9091?",
        "udp://host:9091?a b",
        "udp://host:9091?a#b",
        "udp://host:9091?a/b",
        "udp://host:9091?a?b",
        "udp://host:9091?a\x7f",
    };
    for(const std::string_view uri : invalid)
    {
        INFO(uri);
        const nst::network::UriParseResult result = nst::network::parse_uri(uri);
        CHECK_FALSE(result);
        CHECK(result.error != nst::network::UriParseError::NONE);
        CHECK_FALSE(result.message.empty());
    }
}

TEST_CASE("Common endpoint formatter handles host address forms", "[gateway][uri]")
{
    CHECK(nst::network::format_endpoint("collector.example.com", 9091) == "collector.example.com:9091");
    CHECK(nst::network::format_endpoint("192.0.2.1", 1) == "192.0.2.1:1");
    CHECK(nst::network::format_endpoint("2001:db8::1", 65535) == "[2001:db8::1]:65535");
    CHECK(nst::network::format_endpoint("", 10001) == ":10001");
}

#ifndef NST_DISABLE_QUIC
TEST_CASE("Gateway C API - QUIC startup does not wait for its peer", "[gateway][c-api][network][quic]")
{
    const nst::gateway::Endpoint output = AvailableLoopbackEndpoint();
    const nst::gateway::Endpoint input = AvailableLoopbackEndpoint();
    CGatewayPtr gateway = CreateCGateway();
    const std::string uri = "quic://" + CliEndpoint(output);
    REQUIRE(nst_gateway_set_output_uri(gateway.get(), uri.c_str()) == NST_GATEWAY_STATUS_OK);
    REQUIRE(nst_gateway_set_quic_tls(gateway.get(), nullptr, nullptr, nullptr, "localhost") == NST_GATEWAY_STATUS_OK);
    REQUIRE(nst_gateway_add_input(gateway.get(), input.host.c_str(), input.port) == NST_GATEWAY_STATUS_OK);

    CHECK(nst_gateway_start(gateway.get()) == NST_GATEWAY_STATUS_OK);
    CHECK(nst_gateway_stop(gateway.get()) == NST_GATEWAY_STATUS_OK);
    CHECK(nst_gateway_wait(gateway.get()) == NST_GATEWAY_STATUS_OK);
}
#endif

TEST_CASE("Gateway output factory rejects unknown transports", "[gateway][network]")
{
    nst::gateway::OutputConfig config;
    config.transport = static_cast<nst::gateway::OutputTransport>(100);
    REQUIRE_THROWS_WITH(nst::gateway::create_output(config, {}, {}), Catch::Matchers::ContainsSubstring("unsupported gateway output transport"));
    config.transport = nst::gateway::OutputTransport::QUIC;
    config.quic_mode = static_cast<nst::gateway::QuicMode>(100);
    REQUIRE_THROWS_AS(nst::gateway::create_output(config, {}, {}), std::invalid_argument);
}

#ifndef NST_DISABLE_QUIC
TEST_CASE("Gateway QUIC output URI sets the role and keeps the settings it omits", "[gateway][config][quic]")
{
    nst::gateway::OutputConfig config;
    config.quic_tls.ca_path = "kept.pem";
    nst::gateway::apply_quic_output_uri(config, nst::network::parse_uri("quic://:9091?listen&mode=datagram").uri);
    CHECK(config.transport == nst::gateway::OutputTransport::QUIC);
    CHECK(config.role == nst::network::Role::LISTEN);
    CHECK((config.endpoint == nst::gateway::Endpoint{ "", 9091 }));
    CHECK(config.quic_mode == nst::gateway::QuicMode::DATAGRAM);
    CHECK(config.quic_tls.ca_path == "kept.pem");

    nst::gateway::apply_quic_output_uri(config, nst::network::parse_uri("quic://collector:9092?cert=c%20d.pem&key=k.pem").uri);
    CHECK(config.role == nst::network::Role::CONNECT);
    CHECK((config.endpoint == nst::gateway::Endpoint{ "collector", 9092 }));
    CHECK(config.quic_mode == nst::gateway::QuicMode::DATAGRAM);
    CHECK(config.quic_tls.ca_path == "kept.pem");
    CHECK(config.quic_tls.client_certificate_path == "c d.pem");
    CHECK(config.quic_tls.client_key_path == "k.pem");

    nst::gateway::apply_quic_output_uri(config, nst::network::parse_uri("quic://:9091?listen&cert=replacement.pem&server_name=localhost").uri);
    CHECK(config.quic_tls.ca_path == "kept.pem");
    CHECK(config.quic_tls.client_certificate_path == "replacement.pem");
    CHECK(config.quic_tls.client_key_path == "k.pem");
    CHECK(config.quic_tls.server_name == "localhost");
    CHECK_THROWS_AS(nst::gateway::apply_quic_output_uri(config, nst::network::parse_uri("quic://collector:9092?ca=&cert=").uri), std::invalid_argument);
    CHECK(config.role == nst::network::Role::LISTEN);
    CHECK(config.quic_tls.ca_path == "kept.pem");
    CHECK(config.quic_tls.client_certificate_path == "replacement.pem");
    nst::gateway::apply_quic_output_uri(config, nst::network::parse_uri("quic://:9091?listen&ca=&server_name=").uri);
    CHECK(config.quic_tls.ca_path.empty());
    CHECK(config.quic_tls.server_name.empty());
    CHECK(config.quic_tls.client_certificate_path == "replacement.pem");
    CHECK(config.quic_tls.client_key_path == "k.pem");

    // A setter called after the URI overrides it
    CGatewayPtr gateway = CreateCGateway();
    REQUIRE(nst_gateway_set_output_uri(gateway.get(), "quic://collector:9092?mode=datagram") == NST_GATEWAY_STATUS_OK);
    CHECK(nst_gateway_set_quic_mode(gateway.get(), NST_GATEWAY_QUIC_MODE_STREAM) == NST_GATEWAY_STATUS_OK);
}

TEST_CASE("Gateway C API - validates QUIC mode configuration", "[gateway][c-api][quic]")
{
    CHECK(nst_gateway_set_quic_mode(nullptr, NST_GATEWAY_QUIC_MODE_STREAM) == NST_GATEWAY_STATUS_INVALID_ARGUMENT);
    CGatewayPtr gateway = CreateCGateway();
    CHECK(nst_gateway_set_quic_mode(gateway.get(), NST_GATEWAY_QUIC_MODE_STREAM) == NST_GATEWAY_STATUS_INVALID_STATE);
    REQUIRE(nst_gateway_set_output_uri(gateway.get(), "udp://127.0.0.1:9091") == NST_GATEWAY_STATUS_OK);
    CHECK(nst_gateway_set_quic_mode(gateway.get(), NST_GATEWAY_QUIC_MODE_DATAGRAM) == NST_GATEWAY_STATUS_INVALID_ARGUMENT);
    REQUIRE(nst_gateway_set_output_uri(gateway.get(), "quic://127.0.0.1:9091") == NST_GATEWAY_STATUS_OK);
    REQUIRE(nst_gateway_set_quic_mode(gateway.get(), NST_GATEWAY_QUIC_MODE_DATAGRAM) == NST_GATEWAY_STATUS_OK);
    CHECK(nst_gateway_set_quic_mode(gateway.get(), static_cast<nst_gateway_quic_mode_t>(100)) == NST_GATEWAY_STATUS_INVALID_ARGUMENT);
    REQUIRE(nst_gateway_set_quic_mode(gateway.get(), NST_GATEWAY_QUIC_MODE_STREAM) == NST_GATEWAY_STATUS_OK);
    CHECK(nst_gateway_set_output_uri(gateway.get(), "quic://localhost:9092") == NST_GATEWAY_STATUS_OK);
    CHECK(nst_gateway_set_output_uri(gateway.get(), "udp://127.0.0.1:9091") == NST_GATEWAY_STATUS_OK);
}
#endif

#ifndef NST_DISABLE_QUIC
TEST_CASE("Gateway C API - cleared QUIC TLS allows switching to UDP", "[gateway][c-api]")
{
    CGatewayPtr gateway = CreateCGateway();
    REQUIRE(nst_gateway_set_output_uri(gateway.get(), "quic://127.0.0.1:9091") == NST_GATEWAY_STATUS_OK);
    REQUIRE(nst_gateway_set_quic_tls(gateway.get(), "ca.pem", nullptr, nullptr, "localhost") == NST_GATEWAY_STATUS_OK);
    CHECK(nst_gateway_set_output_uri(gateway.get(), "udp://127.0.0.1:9091") == NST_GATEWAY_STATUS_INVALID_ARGUMENT);

    REQUIRE(nst_gateway_set_quic_tls(gateway.get(), "", "", "", "") == NST_GATEWAY_STATUS_OK);
    CHECK(nst_gateway_set_output_uri(gateway.get(), "udp://127.0.0.1:9091") == NST_GATEWAY_STATUS_OK);

    REQUIRE(nst_gateway_set_output_uri(gateway.get(), "quic://127.0.0.1:9091") == NST_GATEWAY_STATUS_OK);
    REQUIRE(nst_gateway_set_quic_tls(gateway.get(), nullptr, nullptr, nullptr, "localhost") == NST_GATEWAY_STATUS_OK);
    REQUIRE(nst_gateway_set_quic_tls(gateway.get(), nullptr, nullptr, nullptr, nullptr) == NST_GATEWAY_STATUS_OK);
    CHECK(nst_gateway_set_output_uri(gateway.get(), "udp://127.0.0.1:9091") == NST_GATEWAY_STATUS_OK);
}
#endif

#ifndef NST_DISABLE_QUIC
TEST_CASE("Gateway C API - copies QUIC TLS configuration and reports initialization failures", "[gateway][c-api][network][quic]")
{
    const nst::gateway::Endpoint output = AvailableLoopbackEndpoint();
    const nst::gateway::Endpoint input = AvailableLoopbackEndpoint();
    CGatewayPtr gateway = CreateCGateway();
    const std::string uri = "quic://" + CliEndpoint(output);
    std::string ca_path = "/definitely/missing/nst-gateway-ca.pem";

    REQUIRE(nst_gateway_set_output_uri(gateway.get(), uri.c_str()) == NST_GATEWAY_STATUS_OK);
    REQUIRE(nst_gateway_set_quic_tls(gateway.get(), ca_path.c_str(), nullptr, nullptr, "localhost") == NST_GATEWAY_STATUS_OK);
    REQUIRE(nst_gateway_add_input(gateway.get(), input.host.c_str(), input.port) == NST_GATEWAY_STATUS_OK);
    ca_path.front() = '\0';

    CHECK(nst_gateway_start(gateway.get()) == NST_GATEWAY_STATUS_RUNTIME_ERROR);
    CHECK_THAT(CGatewayLastError(gateway.get()), Catch::Matchers::ContainsSubstring("ConfigurationLoadCredential"));
    CHECK(nst_gateway_wait(gateway.get()) == NST_GATEWAY_STATUS_RUNTIME_ERROR);
}
#endif

TEST_CASE("Gateway C API - validates configuration and lifecycle", "[gateway][c-api]")
{
    CHECK(nst_gateway_create(nullptr) == NST_GATEWAY_STATUS_INVALID_ARGUMENT);
    CHECK(std::string(nst_gateway_status_string(NST_GATEWAY_STATUS_OK)) == "success");
    CHECK(std::string(nst_gateway_status_string(static_cast<nst_gateway_status_t>(100))) == "invalid status");
    CHECK(nst_gateway_stop(nullptr) == NST_GATEWAY_STATUS_INVALID_ARGUMENT);
    CHECK(nst_gateway_wait(nullptr) == NST_GATEWAY_STATUS_INVALID_ARGUMENT);

    CGatewayPtr gateway = CreateCGateway();
    CHECK(nst_gateway_stop(gateway.get()) == NST_GATEWAY_STATUS_INVALID_STATE);
    CHECK(nst_gateway_wait(gateway.get()) == NST_GATEWAY_STATUS_INVALID_STATE);
    CHECK(nst_gateway_set_output_uri(gateway.get(), nullptr) == NST_GATEWAY_STATUS_INVALID_ARGUMENT);
    CHECK(nst_gateway_set_output_uri(gateway.get(), "") == NST_GATEWAY_STATUS_INVALID_ARGUMENT);
    CHECK(nst_gateway_set_output_uri(gateway.get(), "udp://127.0.0.1:0") == NST_GATEWAY_STATUS_INVALID_ARGUMENT);
    {
        CGatewayPtr uppercase_scheme = CreateCGateway();
        CHECK(nst_gateway_set_output_uri(uppercase_scheme.get(), "UDP://127.0.0.1:9091") == NST_GATEWAY_STATUS_OK);
    }
#ifndef NST_DISABLE_QUIC
    CHECK(nst_gateway_set_quic_tls(gateway.get(), nullptr, nullptr, nullptr, nullptr) == NST_GATEWAY_STATUS_INVALID_STATE);
    CHECK(nst_gateway_set_quic_tls(gateway.get(), nullptr, "client.pem", nullptr, nullptr) == NST_GATEWAY_STATUS_INVALID_ARGUMENT);
#endif
    CHECK(nst_gateway_add_input(gateway.get(), nullptr, 1) == NST_GATEWAY_STATUS_INVALID_ARGUMENT);
    CHECK(nst_gateway_add_input(gateway.get(), "", 0) == NST_GATEWAY_STATUS_INVALID_ARGUMENT);
    CHECK(nst_gateway_set_output_uri(gateway.get(), "udp://:9091") == NST_GATEWAY_STATUS_INVALID_ARGUMENT);
    CHECK(nst_gateway_set_output_uri(gateway.get(), "quic://:9091") == NST_GATEWAY_STATUS_INVALID_ARGUMENT);
    CHECK(nst_gateway_set_output_uri(gateway.get(), "udp://127.0.0.1:9091?x=1") == NST_GATEWAY_STATUS_INVALID_ARGUMENT);
    CHECK_THAT(CGatewayLastError(gateway.get()), Catch::Matchers::ContainsSubstring("query"));
    CHECK(nst_gateway_add_tcp_input(gateway.get(), nullptr) == NST_GATEWAY_STATUS_INVALID_ARGUMENT);
    for(const char *uri : { "", "127.0.0.1:1", "udp://:1?listen", "tcp://:0?listen", "tcp://:1", "tcp://:1?listen&connect_timeout_ms=5", "tcp://:1?listen&max_frame_size=65536",
            "tcp://:1?listen&bogus=1", "tcp://:1?listen&max_clients=0", "tcp://:1?listen&listen", "tcp://127.0.0.1:1?max_clients=2" })
    {
        INFO(uri);
        CHECK(nst_gateway_add_tcp_input(gateway.get(), uri) == NST_GATEWAY_STATUS_INVALID_ARGUMENT);
        CHECK_FALSE(CGatewayLastError(gateway.get()).empty());
    }
    CHECK(nst_gateway_add_input_uri(gateway.get(), nullptr) == NST_GATEWAY_STATUS_INVALID_ARGUMENT);
    for(const char *uri : { "", "127.0.0.1:1", "quic://:1?listen", "udp://127.0.0.1:1", "udp://:1?listen&bogus=1", "udp://:1?listen&receive_buffer_size=0", "tcp://:1", "tcp://:1?listen&bogus=1" })
    {
        INFO(uri);
        CHECK(nst_gateway_add_input_uri(gateway.get(), uri) == NST_GATEWAY_STATUS_INVALID_ARGUMENT);
        CHECK_FALSE(CGatewayLastError(gateway.get()).empty());
    }
    CHECK(nst_gateway_add_input_uri(gateway.get(), "udp://127.0.0.1:1") == NST_GATEWAY_STATUS_INVALID_ARGUMENT);
    CHECK_THAT(CGatewayLastError(gateway.get()), Catch::Matchers::ContainsSubstring("listen role"));
    // Either TCP role is an input; a connecting input and a listening one on the same endpoint differ
    {
        CGatewayPtr roles = CreateCGateway();
        CHECK(nst_gateway_add_tcp_input(roles.get(), "tcp://127.0.0.1:1?connect_timeout_ms=5") == NST_GATEWAY_STATUS_OK);
        CHECK(nst_gateway_add_input_uri(roles.get(), "tcp://127.0.0.1:1?listen") == NST_GATEWAY_STATUS_OK);
        CHECK(nst_gateway_add_input_uri(roles.get(), "tcp://127.0.0.1:1") == NST_GATEWAY_STATUS_INVALID_ARGUMENT);
        CHECK_THAT(CGatewayLastError(roles.get()), Catch::Matchers::ContainsSubstring("duplicate"));
        CHECK(nst_gateway_add_input_uri(roles.get(), "udp://127.0.0.1:1?listen&receive_buffer_size=4096") == NST_GATEWAY_STATUS_OK);
        CHECK(nst_gateway_add_input(roles.get(), "127.0.0.1", 1) == NST_GATEWAY_STATUS_INVALID_ARGUMENT);
    }
    CHECK(nst_gateway_start(gateway.get()) == NST_GATEWAY_STATUS_INVALID_STATE);
    CHECK_THAT(CGatewayLastError(gateway.get()), Catch::Matchers::ContainsSubstring("output"));

    BoundSocket output = BindLoopback(AF_INET);
    const nst::gateway::Endpoint input = AvailableLoopbackEndpoint();
    std::string output_uri = UdpUri(output.endpoint);
    std::string input_host = input.host;
    CHECK(nst_gateway_set_output_uri(gateway.get(), output_uri.c_str()) == NST_GATEWAY_STATUS_OK);
#ifndef NST_DISABLE_QUIC
    CHECK(nst_gateway_set_quic_tls(gateway.get(), nullptr, nullptr, nullptr, nullptr) == NST_GATEWAY_STATUS_INVALID_ARGUMENT);
#endif
    CHECK(nst_gateway_add_input(gateway.get(), input_host.c_str(), input.port) == NST_GATEWAY_STATUS_OK);
    CHECK(nst_gateway_add_input(gateway.get(), input_host.c_str(), input.port) == NST_GATEWAY_STATUS_INVALID_ARGUMENT);
    output_uri = "udp://changed-after-set:1";
    input_host = "changed-after-set";

    std::vector<std::string> diagnostics;
    CHECK(nst_gateway_set_log_callback(gateway.get(), &CaptureCGatewayLog, &diagnostics) == NST_GATEWAY_STATUS_OK);
    REQUIRE(nst_gateway_start(gateway.get()) == NST_GATEWAY_STATUS_OK);
    CHECK_FALSE(diagnostics.empty());
    CHECK(nst_gateway_set_output_uri(gateway.get(), "udp://127.0.0.1:1") == NST_GATEWAY_STATUS_INVALID_STATE);
#ifndef NST_DISABLE_QUIC
    CHECK(nst_gateway_set_quic_tls(gateway.get(), nullptr, nullptr, nullptr, nullptr) == NST_GATEWAY_STATUS_INVALID_STATE);
#endif
    CHECK(nst_gateway_add_input(gateway.get(), "127.0.0.1", 1) == NST_GATEWAY_STATUS_INVALID_STATE);
    CHECK(nst_gateway_add_tcp_input(gateway.get(), "tcp://127.0.0.1:1?listen") == NST_GATEWAY_STATUS_INVALID_STATE);
#ifndef NST_DISABLE_QUIC
    CHECK(nst_gateway_set_quic_mode(gateway.get(), NST_GATEWAY_QUIC_MODE_STREAM) == NST_GATEWAY_STATUS_INVALID_STATE);
#endif
    CHECK(nst_gateway_set_log_callback(gateway.get(), nullptr, nullptr) == NST_GATEWAY_STATUS_INVALID_STATE);
    CHECK(nst_gateway_start(gateway.get()) == NST_GATEWAY_STATUS_INVALID_STATE);

    CHECK(nst_gateway_stop(gateway.get()) == NST_GATEWAY_STATUS_OK);
    CHECK(nst_gateway_stop(gateway.get()) == NST_GATEWAY_STATUS_OK);
    CHECK(nst_gateway_wait(gateway.get()) == NST_GATEWAY_STATUS_OK);
    CHECK(nst_gateway_wait(gateway.get()) == NST_GATEWAY_STATUS_OK);
}

TEST_CASE("Gateway C API - forwards and stops cleanly", "[gateway][c-api][network]")
{
    SocketBehaviorGuard behavior;
    ReceiveBufferGuard buffer_guard;
    const uint32_t receive_buffer_size = GENERATE(0u, 16384u);
    BoundSocket output = BindLoopback(AF_INET);
    const nst::gateway::Endpoint input = AvailableLoopbackEndpoint();
    CGatewayPtr gateway = CreateCGateway();
    REQUIRE(SetUdpOutput(gateway.get(), output.endpoint) == NST_GATEWAY_STATUS_OK);
    REQUIRE(nst_gateway_add_input(gateway.get(), input.host.c_str(), input.port) == NST_GATEWAY_STATUS_OK);
    REQUIRE(nst_gateway_set_udp_receive_buffer_size(gateway.get(), receive_buffer_size) == NST_GATEWAY_STATUS_OK);
    REQUIRE(nst_gateway_start(gateway.get()) == NST_GATEWAY_STATUS_OK);
    CHECK(receive_buffer_behavior.set_calls.size() == (receive_buffer_size == 0 ? 0 : 1));
    CHECK(receive_buffer_behavior.get_calls.size() == receive_buffer_behavior.set_calls.size());

    const std::vector<uint8_t> packet = OpaqueContainer({ 0x01, 0x02, 0x03 });
    SendTo(input, packet);
    CHECK(ReceiveFrom(output.socket.Get()).data == packet);
    CHECK(nst_gateway_stop(gateway.get()) == NST_GATEWAY_STATUS_OK);
    CHECK(nst_gateway_wait(gateway.get()) == NST_GATEWAY_STATUS_OK);
}

TEST_CASE("Gateway C API - TCP payloads survive split reads and multiple clients", "[gateway][c-api][network][tcp]")
{
    BoundSocket output = BindLoopback(AF_INET);
    const auto input = AvailableLoopbackEndpoint(SOCK_STREAM);
    CGatewayPtr gateway = CreateCGateway();
    std::vector<std::string> log;
    REQUIRE(nst_gateway_set_log_callback(gateway.get(), CaptureCGatewayLog, &log) == NST_GATEWAY_STATUS_OK);
    REQUIRE(SetUdpOutput(gateway.get(), output.endpoint) == NST_GATEWAY_STATUS_OK);
    const std::string uri = "tcp://:" + std::to_string(input.port) + "?listen";
    REQUIRE(nst_gateway_add_tcp_input(gateway.get(), uri.c_str()) == NST_GATEWAY_STATUS_OK);
    // Options are not part of input identity.
    REQUIRE(nst_gateway_add_tcp_input(gateway.get(), (uri + "&nodelay=0").c_str()) == NST_GATEWAY_STATUS_INVALID_ARGUMENT);
    REQUIRE(nst_gateway_start(gateway.get()) == NST_GATEWAY_STATUS_OK);

    Socket first = ConnectTcp(input);
    Socket second = ConnectTcp(input);
    const auto first_packet = OpaqueContainer({ 0x10, 0x20 }, 1);
    const auto second_packet = OpaqueContainer({ 0x30 }, 2);
    const auto first_record = TcpRecords(first_packet);
    SendBytes(first.Get(), { first_record.begin(), first_record.begin() + 2 });
    pollfd pending{ output.socket.Get(), POLLIN, 0 };
    CHECK(poll(&pending, 1, 50) == 0);
    SendBytes(second.Get(), TcpRecords(second_packet));
    CHECK(ReceiveFrom(output.socket.Get()).data == second_packet);
    SendBytes(first.Get(), { first_record.begin() + 2, first_record.end() });
    CHECK(ReceiveFrom(output.socket.Get()).data == first_packet);

    // Payloads sent together still leave as one container each.
    SendBytes(first.Get(), TcpRecords(MakeContainer({
                               { 1234, 1, { 0x10, 0x20 } },
                               { 1234, 2, { 0x30 }       }
    })));
    CHECK(ReceiveFrom(output.socket.Get()).data == first_packet);
    CHECK(ReceiveFrom(output.socket.Get()).data == second_packet);
    std::vector<uint8_t> burst;
    for(size_t index = 0; index < 20; ++index)
        burst.insert(burst.end(), first_record.begin(), first_record.end());
    SendBytes(first.Get(), burst);
    for(size_t index = 0; index < 20; ++index)
        CHECK(ReceiveFrom(output.socket.Get()).data == first_packet);

    const auto response_packet = MakeContainer({
        { nst::IANA_NVIDIA_ID, nst::PAYLOAD_TYPE_ACTUATION_RESPONSE_V1, { 0x01 } }
    });
    SendBytes(first.Get(), TcpRecords(response_packet));
    CHECK(ReceiveFrom(output.socket.Get()).data == response_packet);

    // The UDP output refuses only what no datagram can carry, and the client keeps going.
    const auto oversized_packet = OpaqueContainer(std::vector<uint8_t>(std::numeric_limits<uint16_t>::max(), 0xcd));
    SendBytes(first.Get(), TcpRecords(oversized_packet));
    const auto largest_packet = OpaqueContainer(std::vector<uint8_t>(65487 - sizeof(nst::ContainerHeader) - sizeof(nst::PayloadHeader), 0xab));
    SendBytes(first.Get(), TcpRecords(largest_packet));
    CHECK(ReceiveFrom(output.socket.Get()).data == largest_packet);

    REQUIRE(nst_gateway_stop(gateway.get()) == NST_GATEWAY_STATUS_OK);
    REQUIRE(nst_gateway_wait(gateway.get()) == NST_GATEWAY_STATUS_OK);
    CHECK(std::any_of(log.begin(), log.end(), [](const std::string &line) { return line.find("because it exceeds a UDP datagram") != std::string::npos; }));
#ifdef NST_ENABLE_STATISTICS
    uint64_t value = 0;
    REQUIRE(nst_gateway_get_statistics_counter(gateway.get(), NST_STATISTICS_PACKETS_RECEIVED, &value) == NST_GATEWAY_STATUS_OK);
    CHECK(value == 27);
    for(const auto key : { NST_STATISTICS_PACKETS_FORWARDED, NST_STATISTICS_PACKETS_SENT })
    {
        REQUIRE(nst_gateway_get_statistics_counter(gateway.get(), key, &value) == NST_GATEWAY_STATUS_OK);
        CHECK(value == 26);
    }
    const uint64_t sent_bytes = 22 * first_packet.size() + 2 * second_packet.size() + largest_packet.size() + response_packet.size();
    REQUIRE(nst_gateway_get_statistics_counter(gateway.get(), NST_STATISTICS_BYTES_RECEIVED, &value) == NST_GATEWAY_STATUS_OK);
    CHECK(value == sent_bytes + oversized_packet.size());
    REQUIRE(nst_gateway_get_statistics_counter(gateway.get(), NST_STATISTICS_BYTES_SENT, &value) == NST_GATEWAY_STATUS_OK);
    CHECK(value == sent_bytes);
#endif
}

TEST_CASE("Gateway C API - TCP client errors do not stop other inputs", "[gateway][c-api][network][tcp]")
{
    BoundSocket output = BindLoopback(AF_INET);
    const auto input = AvailableLoopbackEndpoint(SOCK_STREAM);
    CGatewayPtr gateway = CreateCGateway();
    REQUIRE(SetUdpOutput(gateway.get(), output.endpoint) == NST_GATEWAY_STATUS_OK);
    REQUIRE(nst_gateway_add_input(gateway.get(), input.host.c_str(), input.port) == NST_GATEWAY_STATUS_OK);
    REQUIRE(nst_gateway_add_tcp_input(gateway.get(), TcpInputUri(input).c_str()) == NST_GATEWAY_STATUS_OK);
    const std::array<uint8_t, 16> uuid{ 0x11, 0x22, 0x33 };
    REQUIRE(nst_gateway_set_system_uuid(gateway.get(), uuid.data()) == NST_GATEWAY_STATUS_OK);
    REQUIRE(nst_gateway_start(gateway.get()) == NST_GATEWAY_STATUS_OK);

    const auto packet = MakeContainer({
        { nst::IANA_OCP_ID, nst::PAYLOAD_TYPE_TIMESERIES_V1, BuildTimeseries({ 5 }, {}) }
    });
    {
        Socket incomplete = ConnectTcp(input);
        const auto record = TcpRecords(packet);
        SendBytes(incomplete.Get(), { record.begin(), record.begin() + 12 });
    }
    {
        Socket empty = ConnectTcp(input);
        SendBytes(empty.Get(), TcpRecords(OpaqueContainer({})));
        CHECK(ClosedByGateway(empty.Get()));
    }
    Socket healthy = ConnectTcp(input);
    SendBytes(healthy.Get(), TcpRecords(packet));
    SendTo(input, packet);
    CHECK(ReceiveFrom(output.socket.Get()).data == AggregatePacket(packet, uuid));
    CHECK(ReceiveFrom(output.socket.Get()).data == AggregatePacket(packet, uuid));
    REQUIRE(nst_gateway_stop(gateway.get()) == NST_GATEWAY_STATUS_OK);
    REQUIRE(nst_gateway_wait(gateway.get()) == NST_GATEWAY_STATUS_OK);
}

TEST_CASE("Gateway C API - TCP accept errors recover or stop the worker", "[gateway][c-api][network][tcp]")
{
    const int error_number = GENERATE(EINTR, ECONNABORTED, EAGAIN, EMFILE, ENFILE, ENOBUFS, ENOMEM, EIO);
    SocketBehaviorGuard behavior;
    BoundSocket output = BindLoopback(AF_INET);
    const auto input = AvailableLoopbackEndpoint(SOCK_STREAM);
    CGatewayPtr gateway = CreateCGateway();
    REQUIRE(SetUdpOutput(gateway.get(), output.endpoint) == NST_GATEWAY_STATUS_OK);
    REQUIRE(nst_gateway_add_tcp_input(gateway.get(), TcpInputUri(input).c_str()) == NST_GATEWAY_STATUS_OK);
    const auto start_status = nst_gateway_start(gateway.get());
    INFO(CGatewayLastError(gateway.get()));
    REQUIRE(start_status == NST_GATEWAY_STATUS_OK);

    accept_failure = error_number;
    Socket client = ConnectTcp(input);
    if(error_number == EIO)
    {
        CHECK(nst_gateway_wait(gateway.get()) == NST_GATEWAY_STATUS_RUNTIME_ERROR);
        CHECK_THAT(CGatewayLastError(gateway.get()), Catch::Matchers::ContainsSubstring("accept failed on TCP"));
    }
    else
    {
        const std::vector<uint8_t> packet = OpaqueContainer({ 0x10, 0x20 });
        SendBytes(client.Get(), TcpRecords(packet));
        CHECK(ReceiveFrom(output.socket.Get()).data == packet);
        REQUIRE(nst_gateway_stop(gateway.get()) == NST_GATEWAY_STATUS_OK);
        CHECK(nst_gateway_wait(gateway.get()) == NST_GATEWAY_STATUS_OK);
    }
    CHECK(accept_failure == 0);
}

TEST_CASE("Gateway C API - TCP client limit retains service", "[gateway][c-api][network][tcp]")
{
    BoundSocket output = BindLoopback(AF_INET);
    const auto input = AvailableLoopbackEndpoint(SOCK_STREAM);
    CGatewayPtr gateway = CreateCGateway();
    REQUIRE(SetUdpOutput(gateway.get(), output.endpoint) == NST_GATEWAY_STATUS_OK);
    REQUIRE(nst_gateway_add_tcp_input(gateway.get(), TcpInputUri(input).c_str()) == NST_GATEWAY_STATUS_OK);
    REQUIRE(nst_gateway_start(gateway.get()) == NST_GATEWAY_STATUS_OK);

    std::vector<Socket> clients;
    for(size_t index = 0; index < 256; ++index)
        clients.push_back(ConnectTcp(input));
    Socket excess = ConnectTcp(input);
    CHECK(ClosedByGateway(excess.Get()));

    const auto packet = MakeContainer({
        { 1234, 1, { 0x10 } }
    });
    SendBytes(clients.back().Get(), TcpRecords(packet));
    CHECK(ReceiveFrom(output.socket.Get()).data == packet);

    clients.pop_back();
    Socket replacement = ConnectTcp(input);
    SendBytes(replacement.Get(), TcpRecords(packet));
    CHECK(ReceiveFrom(output.socket.Get()).data == packet);
    REQUIRE(nst_gateway_stop(gateway.get()) == NST_GATEWAY_STATUS_OK);
    REQUIRE(nst_gateway_wait(gateway.get()) == NST_GATEWAY_STATUS_OK);
}

TEST_CASE("Gateway C API - destroy releases connected TCP clients", "[gateway][c-api][network][tcp]")
{
    BoundSocket output = BindLoopback(AF_INET);
    const auto input = AvailableLoopbackEndpoint(SOCK_STREAM);
    CGatewayPtr gateway = CreateCGateway();
    REQUIRE(SetUdpOutput(gateway.get(), output.endpoint) == NST_GATEWAY_STATUS_OK);
    REQUIRE(nst_gateway_add_tcp_input(gateway.get(), TcpInputUri(input).c_str()) == NST_GATEWAY_STATUS_OK);
    REQUIRE(nst_gateway_start(gateway.get()) == NST_GATEWAY_STATUS_OK);
    Socket client = ConnectTcp(input);
    SendBytes(client.Get(), { 0, 0 });
    const auto before = std::chrono::steady_clock::now();
    gateway.reset();
    CHECK(std::chrono::steady_clock::now() - before < std::chrono::seconds(2));
}


TEST_CASE("Gateway C API - TCP URI options limit or replace clients", "[gateway][c-api][network][tcp]")
{
    const bool replace = GENERATE(false, true);
    BoundSocket output = BindLoopback(AF_INET);
    const auto input = AvailableLoopbackEndpoint(SOCK_STREAM);
    CGatewayPtr gateway = CreateCGateway();
    REQUIRE(SetUdpOutput(gateway.get(), output.endpoint) == NST_GATEWAY_STATUS_OK);
    const std::string uri = TcpInputUri(input, replace ? "&max_clients=1&when_full=replace_oldest" : "&max_clients=1");
    REQUIRE(nst_gateway_add_tcp_input(gateway.get(), uri.c_str()) == NST_GATEWAY_STATUS_OK);
    REQUIRE(nst_gateway_start(gateway.get()) == NST_GATEWAY_STATUS_OK);

    const auto packet = MakeContainer({
        { 1234, 1, { 0x10 } }
    });
    Socket first = ConnectTcp(input);
    SendBytes(first.Get(), TcpRecords(packet));
    CHECK(ReceiveFrom(output.socket.Get()).data == packet);

    Socket second = ConnectTcp(input);
    const Socket &closed = replace ? first : second;
    const Socket &kept = replace ? second : first;
    CHECK(ClosedByGateway(closed.Get()));
    SendBytes(kept.Get(), TcpRecords(packet));
    CHECK(ReceiveFrom(output.socket.Get()).data == packet);
    REQUIRE(nst_gateway_stop(gateway.get()) == NST_GATEWAY_STATUS_OK);
    REQUIRE(nst_gateway_wait(gateway.get()) == NST_GATEWAY_STATUS_OK);
}


// Dispatches one raw payload until the gateway forwards it, since a TCP peer may still be connecting
static bool ForwardedFrom(nst::Nst &nst, int output_fd, uint32_t payload_type_id)
{
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    const std::vector<uint8_t> expected = OpaqueContainer({ static_cast<uint8_t>(payload_type_id) }, payload_type_id);
    while(std::chrono::steady_clock::now() < deadline)
    {
        const uint8_t data = static_cast<uint8_t>(payload_type_id);
        nst.AddRawPayload(1234, payload_type_id, &data, 1);
        static_cast<void>(nst.Dispatch());
        pollfd ready{ output_fd, POLLIN, 0 };
        while(poll(&ready, 1, 100) == 1)
        {
            if(ReceiveFrom(output_fd).data == expected)
                return true;
        }
    }
    return false;
}


TEST_CASE("Gateway C API - URI inputs swap transports and TCP roles with libnst", "[gateway][c-api][network][tcp]")
{
    BoundSocket output = BindLoopback(AF_INET);
    const auto gateway_connects = AvailableLoopbackEndpoint(SOCK_STREAM);
    const auto gateway_listens = AvailableLoopbackEndpoint(SOCK_STREAM);
    const auto udp = AvailableLoopbackEndpoint(SOCK_DGRAM);
    CGatewayPtr gateway = CreateCGateway();
    REQUIRE(SetUdpOutput(gateway.get(), output.endpoint) == NST_GATEWAY_STATUS_OK);
    const std::string connect_uri = "tcp://" + CliEndpoint(gateway_connects) + "?reconnect_max_ms=200";
    REQUIRE(nst_gateway_add_input_uri(gateway.get(), connect_uri.c_str()) == NST_GATEWAY_STATUS_OK);
    REQUIRE(nst_gateway_add_input_uri(gateway.get(), TcpInputUri(gateway_listens).c_str()) == NST_GATEWAY_STATUS_OK);
    REQUIRE(nst_gateway_add_input_uri(gateway.get(), (UdpUri(udp) + "?listen").c_str()) == NST_GATEWAY_STATUS_OK);
    // The gateway connects before its peer listens: startup order does not matter
    REQUIRE(nst_gateway_start(gateway.get()) == NST_GATEWAY_STATUS_OK);

    // Each libnst instance differs from the others only in its endpoint URI
    const auto sender = [](const std::string &uri)
    {
        auto nst = nst::Nst::Create();
        nst->SetConfig(nst::ConfigKey::ENDPOINT_URL, uri);
        nst->SetConfig(nst::ConfigKey::ACTIVE, true);
        return nst;
    };
    auto listening = sender("tcp://" + CliEndpoint(gateway_connects) + "?listen");
    auto connecting = sender("tcp://" + CliEndpoint(gateway_listens));
    auto datagrams = sender(UdpUri(udp));

    CHECK(ForwardedFrom(*listening, output.socket.Get(), 1));
    CHECK(ForwardedFrom(*connecting, output.socket.Get(), 2));
    CHECK(ForwardedFrom(*datagrams, output.socket.Get(), 3));

    // A connecting input re-establishes its connection when the peer comes back
    listening.reset();
    listening = sender("tcp://" + CliEndpoint(gateway_connects) + "?listen");
    CHECK(ForwardedFrom(*listening, output.socket.Get(), 4));

    REQUIRE(nst_gateway_stop(gateway.get()) == NST_GATEWAY_STATUS_OK);
    REQUIRE(nst_gateway_wait(gateway.get()) == NST_GATEWAY_STATUS_OK);
}


TEST_CASE("Gateway - TCP wildcard input binds every available address family", "[gateway][network][tcp]")
{
    BoundSocket output = BindLoopback(AF_INET);
    auto config = RuntimeConfig(output.endpoint, {
                                                     { "", 0 }
    });
    config.inputs.push_back({
        { "", 0 },
        nst::gateway::InputTransport::TCP,
        nst::TcpOptions{},
        nst::network::Role::LISTEN,
        nst::UdpOptions{},
    });
    nst::gateway::Runtime runtime(std::move(config));

    std::set<int> udp_families;
    std::set<int> tcp_families;
    for(size_t index = 0; index < runtime.BoundInputCount(); ++index)
    {
        const auto &input = runtime.BoundInput(index);
        (input.transport == nst::gateway::InputTransport::TCP ? tcp_families : udp_families).insert(input.address_family);
    }
    CHECK(tcp_families.count(AF_INET) == 1);
    CHECK(tcp_families == udp_families);
}


TEST_CASE("Gateway C API - retries a temporarily busy input bind", "[gateway][c-api][network]")
{
    BoundSocket output = BindLoopback(AF_INET);
    BoundSocket reservation = BindLoopback(AF_INET);
    CGatewayPtr gateway = CreateCGateway();
    REQUIRE(SetUdpOutput(gateway.get(), output.endpoint) == NST_GATEWAY_STATUS_OK);
    REQUIRE(nst_gateway_add_input(gateway.get(), reservation.endpoint.host.c_str(), reservation.endpoint.port) == NST_GATEWAY_STATUS_OK);

    BindRetryLog log;
    REQUIRE(nst_gateway_set_log_callback(gateway.get(), &CaptureBindRetry, &log) == NST_GATEWAY_STATUS_OK);
    nst_gateway_status_t start_status = NST_GATEWAY_STATUS_UNKNOWN_ERROR;
    std::thread starter([&] { start_status = nst_gateway_start(gateway.get()); });

    bool observed = false;
    {
        std::unique_lock lock(log.mutex);
        observed = log.condition.wait_for(lock, std::chrono::seconds(2), [&] { return log.observed; });
    }
    reservation.socket = Socket{};
    starter.join();

    CHECK(observed);
    REQUIRE(start_status == NST_GATEWAY_STATUS_OK);
    CHECK(nst_gateway_stop(gateway.get()) == NST_GATEWAY_STATUS_OK);
    CHECK(nst_gateway_wait(gateway.get()) == NST_GATEWAY_STATUS_OK);
}

TEST_CASE("Gateway C API - destroy stops a running service", "[gateway][c-api][network]")
{
    BoundSocket output = BindLoopback(AF_INET);
    const nst::gateway::Endpoint input = AvailableLoopbackEndpoint();
    CGatewayPtr gateway = CreateCGateway();
    REQUIRE(SetUdpOutput(gateway.get(), output.endpoint) == NST_GATEWAY_STATUS_OK);
    REQUIRE(nst_gateway_add_input(gateway.get(), input.host.c_str(), input.port) == NST_GATEWAY_STATUS_OK);
    REQUIRE(nst_gateway_start(gateway.get()) == NST_GATEWAY_STATUS_OK);

    gateway.reset();
    SUCCEED();
}

TEST_CASE("Gateway C API - destroy waits for an in-flight waiter", "[gateway][c-api][network]")
{
    BoundSocket output = BindLoopback(AF_INET);
    const nst::gateway::Endpoint input = AvailableLoopbackEndpoint();
    CGatewayPtr gateway = CreateCGateway();
    REQUIRE(SetUdpOutput(gateway.get(), output.endpoint) == NST_GATEWAY_STATUS_OK);
    REQUIRE(nst_gateway_add_input(gateway.get(), input.host.c_str(), input.port) == NST_GATEWAY_STATUS_OK);
    REQUIRE(nst_gateway_start(gateway.get()) == NST_GATEWAY_STATUS_OK);

    nst_gateway_t *const handle = gateway.get();
    std::atomic<nst_gateway_status_t> wait_status{ NST_GATEWAY_STATUS_UNKNOWN_ERROR };
    std::thread waiter([&] { wait_status = nst_gateway_wait(handle); });

    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    while(nst_gateway_test_active_api_calls(handle) == 0 && std::chrono::steady_clock::now() < deadline)
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    if(nst_gateway_test_active_api_calls(handle) == 0)
    {
        static_cast<void>(nst_gateway_stop(handle));
        waiter.join();
        FAIL("waiter did not enter the C API before timeout");
    }

    gateway.reset();
    waiter.join();
    CHECK(wait_status == NST_GATEWAY_STATUS_OK);
}

TEST_CASE("Gateway C API - an entering call does not touch a destroyed context", "[gateway][c-api]")
{
    CGatewayPtr gateway = CreateCGateway();
    auto *handle = gateway.get();
    std::promise<void> release;
    ApiEntryPause pause{ {}, release.get_future().share() };
    auto entered = pause.entered.get_future();
    nst_gateway_status_t status = NST_GATEWAY_STATUS_UNKNOWN_ERROR;
    std::thread caller(
        [&]
        {
            nst_gateway_test_set_api_entry_hook([&pause] { pause_api_entry(&pause); });
            size_t size = 0;
            status = nst_gateway_get_last_error(handle, nullptr, 0, &size);
        });
    const bool paused = entered.wait_for(std::chrono::seconds(2)) == std::future_status::ready;
    if(paused)
        gateway.reset();
    release.set_value();
    caller.join();
    REQUIRE(paused);
    CHECK(status == NST_GATEWAY_STATUS_INVALID_STATE);
}


TEST_CASE("Gateway C API - destruction cancels a late runtime publication", "[gateway][c-api][network]")
{
    BoundSocket output = BindLoopback(AF_INET);
    const auto input = AvailableLoopbackEndpoint();
    CGatewayPtr gateway = CreateCGateway();
    auto *handle = gateway.get();
    REQUIRE(SetUdpOutput(handle, output.endpoint) == NST_GATEWAY_STATUS_OK);
    REQUIRE(nst_gateway_add_input(handle, input.host.c_str(), input.port) == NST_GATEWAY_STATUS_OK);

    std::promise<void> release;
    ApiEntryPause pause{ {}, release.get_future().share() };
    auto entered = pause.entered.get_future();
    REQUIRE(nst_gateway_set_log_callback(
                handle,
                [](void *data, char const *message)
                {
                    if(std::string_view(message).find(" bound to ") != std::string_view::npos)
                        pause_api_entry(data);
                },
                &pause)
            == NST_GATEWAY_STATUS_OK);
    nst_gateway_status_t status = NST_GATEWAY_STATUS_UNKNOWN_ERROR;
    std::thread starter([&] { status = nst_gateway_start(handle); });
    const bool paused = entered.wait_for(std::chrono::seconds(2)) == std::future_status::ready;
    if(!paused)
    {
        release.set_value();
        starter.join();
        FAIL("start did not pause during runtime construction");
    }

    std::thread destroyer([owned = gateway.release()] { nst_gateway_destroy(owned); });
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    bool destroying = false;
    size_t size = 0;
    while(!destroying && std::chrono::steady_clock::now() < deadline)
    {
        destroying = nst_gateway_get_last_error(handle, nullptr, 0, &size) == NST_GATEWAY_STATUS_INVALID_STATE;
        if(!destroying)
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    release.set_value();
    starter.join();
    destroyer.join();
    CHECK(destroying);
    CHECK(status == NST_GATEWAY_STATUS_INVALID_STATE);
}


TEST_CASE("Gateway C API - reports startup and worker failures", "[gateway][c-api][network]")
{
    SECTION("startup failure")
    {
        CGatewayPtr gateway = CreateCGateway();
        const nst::gateway::Endpoint input = AvailableLoopbackEndpoint();
        REQUIRE(nst_gateway_set_output_uri(gateway.get(), "udp://does-not-exist.invalid:9091") == NST_GATEWAY_STATUS_OK);
        REQUIRE(nst_gateway_add_input(gateway.get(), input.host.c_str(), input.port) == NST_GATEWAY_STATUS_OK);
        CHECK(nst_gateway_start(gateway.get()) == NST_GATEWAY_STATUS_RUNTIME_ERROR);
        CHECK_THAT(CGatewayLastError(gateway.get()), Catch::Matchers::ContainsSubstring("failed to resolve"));
        CHECK(nst_gateway_wait(gateway.get()) == NST_GATEWAY_STATUS_RUNTIME_ERROR);
        CHECK(nst_gateway_stop(gateway.get()) == NST_GATEWAY_STATUS_OK);
    }

    SECTION("worker failure")
    {
        SocketBehaviorGuard behavior;
        BoundSocket output = BindLoopback(AF_INET);
        const nst::gateway::Endpoint input = AvailableLoopbackEndpoint();
        CGatewayPtr gateway = CreateCGateway();
        REQUIRE(SetUdpOutput(gateway.get(), output.endpoint) == NST_GATEWAY_STATUS_OK);
        REQUIRE(nst_gateway_add_input(gateway.get(), input.host.c_str(), input.port) == NST_GATEWAY_STATUS_OK);
        REQUIRE(nst_gateway_start(gateway.get()) == NST_GATEWAY_STATUS_OK);

        receive_failure = EIO;
        SendTo(input, { 0x42 });
        CHECK(nst_gateway_wait(gateway.get()) == NST_GATEWAY_STATUS_RUNTIME_ERROR);
        CHECK_THAT(CGatewayLastError(gateway.get()), Catch::Matchers::ContainsSubstring("receive failed"));
        CHECK(nst_gateway_stop(gateway.get()) == NST_GATEWAY_STATUS_OK);
    }
}

TEST_CASE("Gateway executable - UDP and TCP inputs forward and SIGINT stops cleanly", "[gateway][cli][signal][tcp]")
{
    const bool tcp = GENERATE(false, true);
    BoundSocket output = BindLoopback(AF_INET);
    const nst::gateway::Endpoint input = AvailableLoopbackEndpoint(tcp ? SOCK_STREAM : SOCK_DGRAM);
    const std::string output_argument = UdpUri(output.endpoint);
    const std::string input_argument = tcp ? TcpInputUri(input) : CliEndpoint(input);

    int log_pipe[2]{};
    REQUIRE(pipe(log_pipe) == 0);
    const pid_t process = fork();
    REQUIRE(process >= 0);
    if(process == 0)
    {
        close(log_pipe[0]);
        if(dup2(log_pipe[1], STDERR_FILENO) < 0 || dup2(log_pipe[1], STDOUT_FILENO) < 0)
            _exit(126);
        close(log_pipe[1]);
        execl(GATEWAY_EXECUTABLE_PATH, "gateway", "--debug", "--output", output_argument.c_str(), tcp ? "--tcp-input" : "--input", input_argument.c_str(), "--udp-receive-buffer-size", "16384",
            static_cast<char *>(nullptr));
        _exit(127);
    }

    close(log_pipe[1]);
    Socket log_reader(log_pipe[0]);
    ChildProcess child(process);
    std::string diagnostics;
    for(size_t attempt = 0; attempt < 50 && diagnostics.find(" bound to ") == std::string::npos; ++attempt)
    {
        pollfd descriptor{ log_reader.Get(), POLLIN, 0 };
        const int poll_status = poll(&descriptor, 1, 100);
        REQUIRE(poll_status >= 0);
        if(poll_status == 0)
            continue;

        std::array<char, 512> buffer{};
        const ssize_t size = read(log_reader.Get(), buffer.data(), buffer.size());
        if(size > 0)
            diagnostics.append(buffer.data(), static_cast<size_t>(size));
        else
            break;
    }
    REQUIRE_THAT(diagnostics, Catch::Matchers::ContainsSubstring(" bound to "));

    const std::vector<uint8_t> packet = OpaqueContainer({ 0x01, 0x02, 0x03 });
    if(tcp)
    {
        Socket sender = ConnectTcp(input);
        SendBytes(sender.Get(), TcpRecords(packet));
        CHECK(ReceiveFrom(output.socket.Get()).data == packet);
    }
    else
    {
        SendTo(input, packet);
        CHECK(ReceiveFrom(output.socket.Get()).data == packet);
    }

    REQUIRE(kill(process, SIGINT) == 0);
    const int status = child.Wait();
    REQUIRE(WIFEXITED(status));
    CHECK(WEXITSTATUS(status) == 0);

    for(;;)
    {
        std::array<char, 512> buffer{};
        const ssize_t size = read(log_reader.Get(), buffer.data(), buffer.size());
        if(size < 0 && errno == EINTR)
            continue;
        REQUIRE(size >= 0);
        if(size == 0)
            break;
        diagnostics.append(buffer.data(), static_cast<size_t>(size));
    }
#ifdef NST_ENABLE_STATISTICS
    constexpr auto EXPECTED_STATISTICS = R"(gateway statistics:
  packets_sent: 1
  bytes_sent: 17
  send_failures: 0
  packets_received: 1
  bytes_received: 17
  packets_forwarded: 1
  async_send_failures: 0
  connection_attempts: 0
  connections_established: 0
  connection_failures: 0
  connections_closed: 0
)";
    CHECK_THAT(diagnostics, Catch::Matchers::ContainsSubstring(EXPECTED_STATISTICS));
#else
    CHECK_THAT(diagnostics, !Catch::Matchers::ContainsSubstring("gateway statistics:"));
#endif
}

TEST_CASE("Gateway - forwards each telemetry and opaque payload byte for byte in its own container", "[gateway][network]")
{
    const std::vector<WirePayload> payloads{
        { 1234, 1, { 0xAA } },
        { nst::IANA_OCP_ID, nst::PAYLOAD_TYPE_TIMESERIES_V1, BuildTimeseries({ 0, -10, 70000 }, { 0, -20 }) },
        { nst::IANA_NVIDIA_ID, 99, { 0x10, 0x20, 0x30 } },
        { nst::IANA_OCP_ID, nst::PAYLOAD_TYPE_SENSOR_MANIFEST_V1, BuildManifest({ 0, -30, 90000 }) },
    };

    for(const bool debug : { false, true })
    {
        const ForwardResult result = ForwardThroughGateway(MakeContainer(payloads), debug);
        REQUIRE(result.datagrams.size() == payloads.size());
        for(size_t index = 0; index < payloads.size(); ++index)
            CHECK(result.datagrams[index] == MakeContainer({ payloads[index] }));
        CHECK_THAT(result.diagnostics, !Catch::Matchers::ContainsSubstring("sensor ID"));
    }
}

TEST_CASE("Gateway manifest cache shares only device details and preserves every sensor identity", "[gateway][manifest]")
{
    nst::gateway::ManifestCache cache;
    const auto first = MakeContainer({
        { nst::IANA_OCP_ID, nst::PAYLOAD_TYPE_SENSOR_MANIFEST_V1, BuildDetailedManifest({ -10, 20 }, 1, "shared", protocol::PLDMSensorUnits_DegreesC, "shared") }
    });
    ObservePayloads(cache, first);
    ObservePayloads(cache, first);
    auto snapshot = cache.TakeSnapshot();
    REQUIRE(snapshot.sensors.size() == 2);
    CHECK(snapshot.details.size() == 1);
    CHECK(snapshot.sensors[0].detail_index == snapshot.sensors[1].detail_index);

    const auto second = MakeContainer({
        { nst::IANA_OCP_ID, nst::PAYLOAD_TYPE_SENSOR_MANIFEST_V1, BuildDetailedManifest({ 30 }, 2, "shared") }
    });
    ObservePayloads(cache, second);
    snapshot = cache.TakeSnapshot();
    REQUIRE(snapshot.sensors.size() == 3);
    CHECK(snapshot.details.size() == 1);

    auto serialized = nst::gateway::ManifestCache::BuildPayload(snapshot, 0, snapshot.sensors.size(), 1472);
    REQUIRE(serialized);
    const auto *manifest = VerifiedManifestPayload(serialized->data(), serialized->size());
    REQUIRE(manifest->sensors()->size() == 3);
    const auto *a = manifest->sensors()->Get(0);
    const auto *b = manifest->sensors()->Get(1);
    const auto *c = manifest->sensors()->Get(2);
    CHECK(a->sensor_id() == -10);
    CHECK(b->sensor_id() == 20);
    CHECK(c->sensor_id() == 30);
    CHECK(a->device_uuidv8()->device_id() == b->device_uuidv8()->device_id());
    CHECK(a->device_uuidv8()->device_id() != c->device_uuidv8()->device_id());
    CHECK(a->device_detail() == b->device_detail());
    CHECK(b->device_detail() == c->device_detail());
    CHECK(a->redfish_metadata() != b->redfish_metadata());
    CHECK(a->unit() != b->unit());
    CHECK(a->unit_as_PLDMUnit()->unit() == b->unit_as_PLDMUnit()->unit());
    CHECK(a->redfish_metadata()->path() != b->redfish_metadata()->path());
    CHECK(a->redfish_metadata()->path()->str() == b->redfish_metadata()->path()->str());
    CHECK(a->device_detail()->model_name() != a->redfish_metadata()->path());
    CHECK(a->device_detail()->model_name()->str() == "shared");
    CHECK(a->device_detail()->manufacturer() == nullptr);
    CHECK(a->redfish_metadata()->path()->str() == "shared");

    const auto replacement = MakeContainer({
        { nst::IANA_OCP_ID, nst::PAYLOAD_TYPE_SENSOR_MANIFEST_V1, BuildDetailedManifest({ -10 }, 1, "replacement") }
    });
    ObservePayloads(cache, replacement);
    snapshot = cache.TakeSnapshot();
    REQUIRE(snapshot.sensors.size() == 3);
    CHECK(snapshot.details.size() == 2);
    CHECK(snapshot.details[*snapshot.sensors[0].detail_index].fields[3] == "replacement");
    CHECK(snapshot.details[*snapshot.sensors[1].detail_index].fields[3] == "shared");

    const auto other_namespace = MakeContainer({
        { nst::IANA_NVIDIA_ID, nst::PAYLOAD_TYPE_SENSOR_MANIFEST_V1, BuildDetailedManifest({ 90 }, 4, "ignored") }
    });
    ObservePayloads(cache, other_namespace);
    const auto invalid_flatbuffer = MakeContainer({
        { nst::IANA_OCP_ID, nst::PAYLOAD_TYPE_SENSOR_MANIFEST_V1, { 0xff } }
    });
    ObservePayloads(cache, invalid_flatbuffer);
    CHECK(cache.TakeSnapshot().sensors.size() == 3);

    flatbuffers::FlatBufferBuilder builder;
    const protocol::Namespace device_namespace(nst::IANA_NVIDIA_ID, 42);
    const protocol::DeviceURN urn(device_namespace, 9);
    const auto with_urn = protocol::CreateSensor(builder, 91, &urn);
    const auto without_urn = protocol::CreateSensor(builder, 92);
    const std::array mixed_sensors{ with_urn, without_urn };
    builder.Finish(protocol::CreateSensorManifest(builder, builder.CreateVector(mixed_sensors.data(), mixed_sensors.size())));
    const auto missing_urn = MakeContainer({
        { nst::IANA_OCP_ID, nst::PAYLOAD_TYPE_SENSOR_MANIFEST_V1, { builder.GetBufferPointer(), builder.GetBufferPointer() + builder.GetSize() } }
    });
    const char *reason = ObservePayloads(cache, missing_urn);
    REQUIRE(reason != nullptr);
    CHECK_THAT(reason, Catch::Matchers::ContainsSubstring("without device_uuidv8"));
    CHECK(cache.TakeSnapshot().sensors.size() == 3);

    for(const auto &[device_id, sensor_id] : {
            std::pair<uint64_t, int32_t>{ 1, 20 },
             { 2, 30 }
    })
    {
        const auto update = MakeContainer({
            { nst::IANA_OCP_ID, nst::PAYLOAD_TYPE_SENSOR_MANIFEST_V1, BuildDetailedManifest({ sensor_id }, device_id, "replacement") }
        });
        ObservePayloads(cache, update);
    }
    CHECK(cache.TakeSnapshot().details.size() == 1);
}

TEST_CASE("Gateway manifest cache preserves sensor labels and GPU management units", "[gateway][manifest]")
{
    flatbuffers::FlatBufferBuilder builder;
    const protocol::Namespace device_namespace(nst::IANA_NVIDIA_ID, 42);
    const protocol::DeviceURN urn(device_namespace, 1);
    const std::vector<uint8_t> label_bytes{ 'G', 'P', 'U', 0, 0xff };
    const auto label = builder.CreateVector(label_bytes);
    const auto unit = protocol::CreateGPUMgmtUnit(builder, protocol::GPUMgmtUnits_LinearVelocity);
    const std::array sensors{ protocol::CreateSensor(builder, 7, &urn, label, protocol::Unit_GPUMgmtUnit, unit.Union()), protocol::CreateSensor(builder, 8, &urn) };
    builder.Finish(protocol::CreateSensorManifest(builder, builder.CreateVector(sensors.data(), sensors.size())));

    nst::gateway::ManifestCache cache;
    ObservePayloads(cache, MakeContainer({
                               { nst::IANA_OCP_ID, nst::PAYLOAD_TYPE_SENSOR_MANIFEST_V1, { builder.GetBufferPointer(), builder.GetBufferPointer() + builder.GetSize() } }
    }));
    const auto snapshot = cache.TakeSnapshot();
    const auto serialized = nst::gateway::ManifestCache::BuildPayload(snapshot, 0, snapshot.sensors.size(), 1472);
    REQUIRE(serialized);
    const auto *manifest = VerifiedManifestPayload(serialized->data(), serialized->size());
    REQUIRE(manifest->sensors()->size() == 2);
    const auto *labeled = manifest->sensors()->Get(0);
    REQUIRE(labeled->sensor_label() != nullptr);
    CHECK(std::vector<uint8_t>(labeled->sensor_label()->begin(), labeled->sensor_label()->end()) == label_bytes);
    REQUIRE(labeled->unit_as_GPUMgmtUnit() != nullptr);
    CHECK(labeled->unit_as_GPUMgmtUnit()->unit() == protocol::GPUMgmtUnits_LinearVelocity);
    CHECK(manifest->sensors()->Get(1)->sensor_label() == nullptr);
}

TEST_CASE("Gateway manifest cache interns device details across units and Redfish metadata", "[gateway][manifest]")
{
    nst::gateway::ManifestCache cache;
    for(const auto &[sensor_id, unit, path] : {
            std::tuple<int32_t, protocol::PLDMSensorUnits, const char *>{ 1, protocol::PLDMSensorUnits_DegreesC, "/redfish/v1/Sensors/one"   },
            { 2, protocol::PLDMSensorUnits_DegreesF, "/redfish/v1/Sensors/two"   },
                { 3, protocol::PLDMSensorUnits_DegreesC, "/redfish/v1/Sensors/three" }
    })
    {
        const auto packet = MakeContainer({
            { nst::IANA_OCP_ID, nst::PAYLOAD_TYPE_SENSOR_MANIFEST_V1, BuildDetailedManifest({ sensor_id }, 7, "same-device", unit, path) }
        });
        ObservePayloads(cache, packet);
    }

    auto snapshot = cache.TakeSnapshot();
    REQUIRE(snapshot.sensors.size() == 3);
    REQUIRE(snapshot.details.size() == 1);
    for(const auto &sensor : snapshot.sensors)
        CHECK(sensor.detail_index == 0);

    const auto packet = nst::gateway::ManifestCache::BuildPayload(snapshot, 0, 3, 1472);
    REQUIRE(packet);
    const auto *manifest = VerifiedManifestPayload(packet->data(), packet->size());
    REQUIRE(manifest->sensors()->size() == 3);
    const auto *first = manifest->sensors()->Get(0);
    const auto *second = manifest->sensors()->Get(1);
    const auto *third = manifest->sensors()->Get(2);
    CHECK(first->device_detail() == second->device_detail());
    CHECK(second->device_detail() == third->device_detail());
    CHECK(first->device_detail()->model_name()->str() == "same-device");
    CHECK(first->unit_as_PLDMUnit()->unit() == protocol::PLDMSensorUnits_DegreesC);
    CHECK(second->unit_as_PLDMUnit()->unit() == protocol::PLDMSensorUnits_DegreesF);
    CHECK(first->redfish_metadata()->path()->str() == "/redfish/v1/Sensors/one");
    CHECK(second->redfish_metadata()->path()->str() == "/redfish/v1/Sensors/two");
    CHECK(third->redfish_metadata()->path()->str() == "/redfish/v1/Sensors/three");

    for(int32_t sensor_id : { 1, 2, 3 })
    {
        const auto replacement = MakeContainer({
            { nst::IANA_OCP_ID, nst::PAYLOAD_TYPE_SENSOR_MANIFEST_V1, BuildDetailedManifest({ sensor_id }, 7, "replacement") }
        });
        ObservePayloads(cache, replacement);
        snapshot = cache.TakeSnapshot();
        CHECK(snapshot.details.size() == (sensor_id == 3 ? 1 : 2));
    }
    REQUIRE(snapshot.details.size() == 1);
    CHECK(snapshot.details[0].fields[3] == "replacement");
}

TEST_CASE("Gateway manifest snapshots remain valid during concurrent replacements", "[gateway][manifest]")
{
    nst::gateway::ManifestCache cache;
    const auto first = MakeContainer({
        { nst::IANA_OCP_ID, nst::PAYLOAD_TYPE_SENSOR_MANIFEST_V1, BuildDetailedManifest({ 1, 2 }, 1, "first") }
    });
    const auto second = MakeContainer({
        { nst::IANA_OCP_ID, nst::PAYLOAD_TYPE_SENSOR_MANIFEST_V1, BuildDetailedManifest({ 1, 2 }, 1, "second") }
    });
    ObservePayloads(cache, first);
    auto writer = std::async(std::launch::async,
        [&]
        {
            for(size_t iteration = 0; iteration < 200; ++iteration)
            {
                const auto &packet = iteration % 2 == 0 ? second : first;
                ObserveContainer(cache, packet);
            }
        });
    for(size_t iteration = 0; iteration < 200; ++iteration)
    {
        const auto snapshot = cache.TakeSnapshot();
        REQUIRE(snapshot.sensors.size() == 2);
        REQUIRE(snapshot.details.size() <= 2);
        auto packet = nst::gateway::ManifestCache::BuildPayload(snapshot, 0, 2, 1472);
        REQUIRE(packet);
        const auto *manifest = VerifiedManifestPayload(packet->data(), packet->size());
        REQUIRE(manifest->sensors()->size() == 2);
        for(const auto *sensor : *manifest->sensors())
        {
            const auto model = sensor->device_detail()->model_name()->str();
            CHECK((model == "first" || model == "second"));
        }
    }
    writer.get();
}

TEST_CASE("Gateway C API dispatches a cached manifest from multiple inputs", "[gateway][manifest][c-api][network]")
{
    SocketBehaviorGuard behavior;
    BoundSocket output = BindLoopback(AF_INET);
    const auto first_input = AvailableLoopbackEndpoint();
    auto second_input = AvailableLoopbackEndpoint();
    while(second_input == first_input)
        second_input = AvailableLoopbackEndpoint();
    CGatewayPtr gateway = CreateCGateway();
    CHECK(nst_gateway_dispatch_cached_manifest(nullptr) == NST_GATEWAY_STATUS_INVALID_ARGUMENT);
    CHECK(nst_gateway_dispatch_cached_manifest(gateway.get()) == NST_GATEWAY_STATUS_INVALID_STATE);
    REQUIRE(SetUdpOutput(gateway.get(), output.endpoint) == NST_GATEWAY_STATUS_OK);
    REQUIRE(nst_gateway_add_input(gateway.get(), first_input.host.c_str(), first_input.port) == NST_GATEWAY_STATUS_OK);
    REQUIRE(nst_gateway_add_input(gateway.get(), second_input.host.c_str(), second_input.port) == NST_GATEWAY_STATUS_OK);
    REQUIRE(nst_gateway_start(gateway.get()) == NST_GATEWAY_STATUS_OK);
    CHECK(nst_gateway_dispatch_cached_manifest(gateway.get()) == NST_GATEWAY_STATUS_OK);

    const auto first = MakeContainer({
        { nst::IANA_OCP_ID, nst::PAYLOAD_TYPE_SENSOR_MANIFEST_V1, BuildDetailedManifest({ 1, 2 }, 1, "first") }
    });
    const auto second = MakeContainer({
        { nst::IANA_OCP_ID, nst::PAYLOAD_TYPE_SENSOR_MANIFEST_V1, BuildDetailedManifest({ 3 }, 2, "second") }
    });
    SendTo(first_input, first);
    SendTo(second_input, second);
    std::set<std::vector<uint8_t>> forwarded{ ReceiveFrom(output.socket.Get()).data, ReceiveFrom(output.socket.Get()).data };
    const std::set<std::vector<uint8_t>> expected{ first, second };
    CHECK(forwarded == expected);

    REQUIRE(nst_gateway_dispatch_cached_manifest(gateway.get()) == NST_GATEWAY_STATUS_OK);
    const auto packet = ReceiveFrom(output.socket.Get()).data;
    const auto *manifest = VerifiedManifest(packet);
    REQUIRE(manifest->sensors()->size() == 3);
    CHECK(manifest->sensors()->Get(0)->sensor_id() == 1);
    CHECK(manifest->sensors()->Get(1)->sensor_id() == 2);
    CHECK(manifest->sensors()->Get(2)->sensor_id() == 3);

    send_behavior = SendBehavior::FAIL_EIO;
    CHECK(nst_gateway_dispatch_cached_manifest(gateway.get()) == NST_GATEWAY_STATUS_RUNTIME_ERROR);
    CHECK_THAT(CGatewayLastError(gateway.get()), Catch::Matchers::ContainsSubstring("cached manifest batch"));
    send_behavior = SendBehavior::PASS;
    CHECK(nst_gateway_stop(gateway.get()) == NST_GATEWAY_STATUS_OK);
    CHECK(nst_gateway_dispatch_cached_manifest(gateway.get()) == NST_GATEWAY_STATUS_INVALID_STATE);
    CHECK(nst_gateway_wait(gateway.get()) == NST_GATEWAY_STATUS_OK);
}

TEST_CASE("Gateway dispatch splits a cached manifest into transport sized batches", "[gateway][manifest][network]")
{
    SocketBehaviorGuard behavior;
    BoundSocket output = BindLoopback(AF_INET);
#ifdef NST_ENABLE_STATISTICS
    nst::Statistics statistics;
#endif
    nst::gateway::Runtime runtime(RuntimeConfig(output.endpoint, {
                                                                     { "127.0.0.1", 0 }
    }));
#ifdef NST_ENABLE_STATISTICS
    runtime.SetStatistics(statistics);
#endif
    // Three inputs together cache more than one UDP datagram of manifest
    std::vector<int32_t> ids;
    for(uint64_t device = 7; device <= 9; ++device)
    {
        std::vector<int32_t> device_ids;
        for(size_t index = 0; index < 400; ++index)
            device_ids.push_back(static_cast<int32_t>(ids.size() + index));
        ids.insert(ids.end(), device_ids.begin(), device_ids.end());
        const auto input = MakeContainer({
            { nst::IANA_OCP_ID, nst::PAYLOAD_TYPE_SENSOR_MANIFEST_V1, BuildDetailedManifest(device_ids, device, "batch") }
        });
        SendTo(runtime.BoundInput(0).endpoint, input);
        runtime.ForwardOne(0);
        CHECK(ReceiveFrom(output.socket.Get()).data == input);
    }

    runtime.DispatchCachedManifest();
    std::set<int32_t> received_ids;
    size_t batches = 0;
    while(received_ids.size() < ids.size())
    {
        const auto packet = ReceiveFrom(output.socket.Get()).data;
        const auto *manifest = VerifiedManifest(packet);
        for(const auto *sensor : *manifest->sensors())
            CHECK(received_ids.insert(sensor->sensor_id()).second);
        ++batches;
        REQUIRE(batches <= ids.size());
    }
    CHECK(batches > 1);
#ifdef NST_ENABLE_STATISTICS
    CHECK(statistics.Get(NST_STATISTICS_PACKETS_SENT) == batches + 3);
    CHECK(statistics.Get(NST_STATISTICS_SEND_FAILURES) == 0);
    CHECK(statistics.Get(NST_STATISTICS_PACKETS_RECEIVED) == 3);
    CHECK(statistics.Get(NST_STATISTICS_PACKETS_FORWARDED) == 3);
#endif
}

TEST_CASE("Gateway dispatch fills every cached manifest batch to the transport size", "[gateway][manifest][network]")
{
    SocketBehaviorGuard behavior;
    BoundSocket output = BindLoopback(AF_INET);
    nst::gateway::Runtime runtime(RuntimeConfig(output.endpoint, {
                                                                     { "127.0.0.1", 0 }
    }));
    // Devices whose sensors differ much in size, so that neighboring batches hold different numbers of
    // sensors and the search for a batch has to move away from the size of the batch before it
    nst::gateway::ManifestCache reference;
    size_t sensors = 0;
    for(uint64_t device = 1; device <= 8; ++device)
    {
        const std::string path = "/redfish/v1/Chassis/" + std::string(device % 2 == 0 ? 300 : 8, 'p');
        for(size_t part = 0; part < 4; ++part)
        {
            std::vector<int32_t> ids;
            for(int32_t index = 0; index < 100; ++index)
                ids.push_back(static_cast<int32_t>(part) * 100 + index);
            const auto input = MakeContainer({
                { nst::IANA_OCP_ID, nst::PAYLOAD_TYPE_SENSOR_MANIFEST_V1, BuildDetailedManifest(ids, device, "model", protocol::PLDMSensorUnits_DegreesC, path + std::to_string(part)) }
            });
            ObserveContainer(reference, input);
            SendTo(runtime.BoundInput(0).endpoint, input);
            runtime.ForwardOne(0);
            CHECK(ReceiveFrom(output.socket.Get()).data == input);
            sensors += ids.size();
        }
    }

    // The batches are recorded where the gateway sends them: a socket would not hold all of them, and
    // a reader that falls behind the sender would lose some
    RecordedSends recorded;
    runtime.DispatchCachedManifest();
    const std::vector<std::vector<uint8_t>> packets = recorded.Take();
    const auto snapshot = reference.TakeSnapshot();
    REQUIRE(snapshot.sensors.size() == sensors);
    const size_t maximum_size = std::numeric_limits<uint16_t>::max() - 40 - 8 - sizeof(nst::ContainerHeader) - sizeof(nst::PayloadHeader);
    std::vector<size_t> counts;
    size_t begin = 0;
    for(const std::vector<uint8_t> &packet : packets)
    {
        const size_t count = VerifiedManifest(packet)->sensors()->size();
        REQUIRE(count >= 1);
        REQUIRE(begin + count <= sensors);
        // The batch is the snapshot's next sensors, built as before
        const auto expected = nst::gateway::ManifestCache::BuildPayload(snapshot, begin, begin + count, maximum_size);
        REQUIRE(expected);
        CHECK(packet
              == MakeContainer({
                  { nst::IANA_OCP_ID, nst::PAYLOAD_TYPE_SENSOR_MANIFEST_V1, *expected }
        }));
        // and one more sensor would not have fit
        if(begin + count < sensors)
            CHECK_FALSE(nst::gateway::ManifestCache::BuildPayload(snapshot, begin, begin + count + 1, maximum_size).has_value());
        counts.push_back(count);
        begin += count;
    }
    // Together the batches are the whole snapshot
    REQUIRE(begin == sensors);
    REQUIRE(counts.size() >= 4);
    // The batches really differ in size, both ways
    bool grew = false;
    bool shrank = false;
    for(size_t index = 1; index + 1 < counts.size(); ++index)
    {
        grew = grew || counts[index] > counts[index - 1] + 8;
        shrank = shrank || counts[index] + 8 < counts[index - 1];
    }
    CHECK(grew);
    CHECK(shrank);
}


TEST_CASE("Gateway cached manifest dispatch reports an oversized sensor", "[gateway][manifest][network]")
{
    SocketBehaviorGuard behavior;
    BoundSocket output = BindLoopback(AF_INET);
    nst::gateway::Runtime runtime(RuntimeConfig(output.endpoint, {
                                                                     { "127.0.0.1", 0 }
    }));
    // Size the model name so the rebuilt single-sensor manifest just exceeds the largest UDP payload
    constexpr size_t TARGET_SIZE = 65480;
    size_t length = TARGET_SIZE - 200;
    auto manifest = BuildDetailedManifest({ 4 }, 1, std::string(length, 'm'));
    nst::gateway::ManifestCache probe;
    probe.Observe(nst::IANA_OCP_ID, nst::PAYLOAD_TYPE_SENSOR_MANIFEST_V1, manifest.data(), static_cast<uint16_t>(manifest.size()));
    const auto probed = nst::gateway::ManifestCache::BuildPayload(probe.TakeSnapshot(), 0, 1, std::numeric_limits<size_t>::max());
    REQUIRE(probed);
    length += TARGET_SIZE - probed->size();
    manifest = BuildDetailedManifest({ 4 }, 1, std::string(length, 'm'));
    const auto input = MakeContainer({
        { nst::IANA_OCP_ID, nst::PAYLOAD_TYPE_SENSOR_MANIFEST_V1, manifest }
    });
    REQUIRE(input.size() <= 65507);
    SendTo(runtime.BoundInput(0).endpoint, input);
    runtime.ForwardOne(0);
    CHECK_THROWS_WITH(runtime.DispatchCachedManifest(), Catch::Matchers::ContainsSubstring("single cached sensor manifest exceeds"));
}

TEST_CASE("Gateway cached manifest dispatch reports an oversized sensor that follows a full batch", "[gateway][manifest][network]")
{
    SocketBehaviorGuard behavior;
    BoundSocket output = BindLoopback(AF_INET);
    nst::gateway::Runtime runtime(RuntimeConfig(output.endpoint, {
                                                                     { "127.0.0.1", 0 }
    }));
    nst::gateway::ManifestCache reference;
    // The gateway caches every manifest and forwards the ones its output can carry
    const auto observe = [&](const std::vector<uint8_t> &manifest, bool forwarded)
    {
        const auto input = MakeContainer({
            { nst::IANA_OCP_ID, nst::PAYLOAD_TYPE_SENSOR_MANIFEST_V1, manifest }
        });
        REQUIRE(input.size() <= 65507);
        ObserveContainer(reference, input);
        SendTo(runtime.BoundInput(0).endpoint, input);
        runtime.ForwardOne(0);
        if(forwarded)
            CHECK(ReceiveFrom(output.socket.Get()).data == input);
    };

    // A hundred small sensors, one whose rebuilt manifest just exceeds the largest UDP payload (sized
    // as in the case above), and a hundred small ones again
    std::vector<int32_t> ids;
    for(int32_t id = 0; id < 100; ++id)
        ids.push_back(id);
    observe(BuildDetailedManifest(ids, 1, "model"), true);
    constexpr size_t TARGET_SIZE = 65480;
    size_t length = TARGET_SIZE - 200;
    auto oversized = BuildDetailedManifest({ 4 }, 2, std::string(length, 'm'));
    nst::gateway::ManifestCache probe;
    probe.Observe(nst::IANA_OCP_ID, nst::PAYLOAD_TYPE_SENSOR_MANIFEST_V1, oversized.data(), static_cast<uint16_t>(oversized.size()));
    const auto probed = nst::gateway::ManifestCache::BuildPayload(probe.TakeSnapshot(), 0, 1, std::numeric_limits<size_t>::max());
    REQUIRE(probed);
    length += TARGET_SIZE - probed->size();
    observe(BuildDetailedManifest({ 4 }, 2, std::string(length, 'm')), false);
    observe(BuildDetailedManifest(ids, 3, "model"), true);

    const auto snapshot = reference.TakeSnapshot();
    REQUIRE(snapshot.sensors.size() == 201);
    const size_t maximum_size = std::numeric_limits<uint16_t>::max() - 40 - 8 - sizeof(nst::ContainerHeader) - sizeof(nst::PayloadHeader);
    const auto first_batch = nst::gateway::ManifestCache::BuildPayload(snapshot, 0, 100, maximum_size);
    REQUIRE(first_batch);
    REQUIRE_FALSE(nst::gateway::ManifestCache::BuildPayload(snapshot, 100, 101, maximum_size).has_value());
    REQUIRE(nst::gateway::ManifestCache::BuildPayload(snapshot, 101, 201, maximum_size).has_value());

    // The first batch ends before the oversized sensor. The search for the second one starts at the
    // hundred sensors of the first and has to come down to a single sensor before it gives up.
    // What the gateway sends is recorded in place of the socket, so that exactly the first batch shows
    RecordedSends recorded;
    CHECK_THROWS_WITH(runtime.DispatchCachedManifest(), Catch::Matchers::ContainsSubstring("single cached sensor manifest exceeds"));
    const std::vector<std::vector<uint8_t>> packets = recorded.Take();
    REQUIRE(packets.size() == 1);
    CHECK(packets[0]
          == MakeContainer({
              { nst::IANA_OCP_ID, nst::PAYLOAD_TYPE_SENSOR_MANIFEST_V1, *first_batch }
    }));
}

#ifndef NST_DISABLE_QUIC
TEST_CASE("Gateway cached manifest dispatch reports unavailable QUIC output", "[gateway][manifest][network][quic]")
{
    SocketBehaviorGuard behavior;
    auto config = RuntimeConfig(AvailableLoopbackEndpoint(), {
                                                                 { "127.0.0.1", 0 }
    });
    config.output.transport = nst::gateway::OutputTransport::QUIC;
    nst::gateway::Runtime runtime(std::move(config));
    const auto input = MakeContainer({
        { nst::IANA_OCP_ID, nst::PAYLOAD_TYPE_SENSOR_MANIFEST_V1, BuildDetailedManifest({ 5 }, 1, "offline") }
    });
    SendTo(runtime.BoundInput(0).endpoint, input);
    runtime.ForwardOne(0);
    CHECK_THROWS_WITH(runtime.DispatchCachedManifest(), Catch::Matchers::ContainsSubstring("output is unavailable"));
}
#endif

TEST_CASE("Gateway - drops datagrams that are not NST containers and forwards unknown payloads unchanged", "[gateway][network]")
{
    std::vector<uint8_t> truncated_payload = MakeContainer({
        { nst::IANA_OCP_ID, nst::PAYLOAD_TYPE_TIMESERIES_V1, BuildTimeseries({ 10 }, {}) },
    });
    truncated_payload.pop_back();

    for(const std::vector<uint8_t> &packet : {
            std::vector<uint8_t>{},
            std::vector<uint8_t>{ 0x01, 0x02, 0x03 },
            std::vector<uint8_t>{ 'T', 'E', 'L' },
            truncated_payload
    })
    {
        const ForwardResult result = ForwardThroughGateway(packet, true);
        CHECK(result.send_calls == 0);
        CHECK_THAT(result.diagnostics, Catch::Matchers::ContainsSubstring("not a NST container"));
    }

    const auto invalid_telemetry = MakeContainer({
        { nst::IANA_OCP_ID, nst::PAYLOAD_TYPE_TIMESERIES_V1, { 0x01, 0x02, 0x03 } }
    });
    const ForwardResult result = ForwardThroughGateway(invalid_telemetry);
    CHECK(result.data == invalid_telemetry);
    CHECK(result.send_calls == 1);
}

TEST_CASE("Gateway - concurrently forwards multiple IPv4 inputs unchanged", "[gateway][network]")
{
    SocketBehaviorGuard behavior;
    BoundSocket output = BindLoopback(AF_INET);
    nst::gateway::Runtime runtime(RuntimeConfig(output.endpoint, {
                                                                     { "127.0.0.1", 0 },
                                                                     { "127.0.0.1", 0 },
    }));
    REQUIRE(runtime.BoundInputCount() == 2);

    const std::vector<uint8_t> first = OpaqueContainer({ 0x01, 0x02, 0x03 });
    const std::vector<uint8_t> second = OpaqueContainer({ 0xF0, 0x00, 0xAA, 0x55 });
    SendTo(runtime.BoundInput(0).endpoint, first);
    SendTo(runtime.BoundInput(1).endpoint, second);

    std::exception_ptr first_error;
    std::exception_ptr second_error;
    std::thread first_worker(
        [&]
        {
            try
            {
                runtime.ForwardOne(0);
            }
            catch(...)
            {
                first_error = std::current_exception();
            }
        });
    std::thread second_worker(
        [&]
        {
            try
            {
                runtime.ForwardOne(1);
            }
            catch(...)
            {
                second_error = std::current_exception();
            }
        });
    first_worker.join();
    second_worker.join();

    if(first_error)
        std::rethrow_exception(first_error);
    if(second_error)
        std::rethrow_exception(second_error);

    const ReceivedDatagram received_first = ReceiveFrom(output.socket.Get());
    const ReceivedDatagram received_second = ReceiveFrom(output.socket.Get());
    const std::multiset<std::vector<uint8_t>> received{ received_first.data, received_second.data };

    CHECK((received == std::multiset<std::vector<uint8_t>>{ first, second }));
    CHECK(received_first.peer_port != 0);
    CHECK(received_first.peer_port == received_second.peer_port);
}

TEST_CASE("Gateway - an empty container forwards nothing", "[gateway][network]")
{
    const ForwardResult result = ForwardThroughGateway(MakeContainer({}));
    CHECK(result.send_calls == 0);
}

TEST_CASE("Gateway - wildcard inputs bind available address families", "[gateway][network]")
{
    SocketBehaviorGuard behavior;
    BoundSocket output = BindLoopback(AF_INET);
    bool ipv6_available = true;
    try
    {
        static_cast<void>(BindLoopback(AF_INET6));
    }
    catch(const std::exception &)
    {
        ipv6_available = false;
    }

    nst::gateway::Runtime runtime(RuntimeConfig(output.endpoint, {
                                                                     { "", 0 }
    }));

    bool found_ipv4 = false;
    bool found_ipv6 = false;
    for(size_t index = 0; index < runtime.BoundInputCount(); ++index)
    {
        const auto &input = runtime.BoundInput(index);
        if(input.address_family == AF_INET)
        {
            found_ipv4 = true;
            CHECK(input.endpoint.host == "0.0.0.0");
        }
        else if(input.address_family == AF_INET6)
        {
            found_ipv6 = true;
            CHECK(input.endpoint.host == "::");
        }
    }

    CHECK(found_ipv4);
    if(ipv6_available)
        CHECK(found_ipv6);
}

TEST_CASE("Gateway - forwards IPv6 when available", "[gateway][network]")
{
    SocketBehaviorGuard behavior;
    BoundSocket output;
    try
    {
        output = BindLoopback(AF_INET6);
    }
    catch(const std::exception &error)
    {
        SKIP("IPv6 loopback unavailable: " << error.what());
    }

    nst::gateway::Runtime runtime(RuntimeConfig(output.endpoint, {
                                                                     { "::1", 0 }
    }));
    const std::vector<uint8_t> payload = OpaqueContainer({ 0x60, 0x06 });
    SendTo(runtime.BoundInput(0).endpoint, payload);
    runtime.ForwardOne(0);

    CHECK(ReceiveFrom(output.socket.Get()).data == payload);
}

TEST_CASE("Gateway - send failures are attempted once and only logged in debug mode", "[gateway][network][debug]")
{
    for(const bool debug : { false, true })
    {
        DYNAMIC_SECTION("debug=" << debug)
        {
            SocketBehaviorGuard behavior;
            BoundSocket output = BindLoopback(AF_INET);
            CapturedStandardError captured_error;
            nst::gateway::Runtime runtime(RuntimeConfig(output.endpoint,
                {
                    { "127.0.0.1", 0 }
            },
                debug));

            SendTo(runtime.BoundInput(0).endpoint, OpaqueContainer({ 0x01 }));
            send_behavior = SendBehavior::FAIL_EIO;
            runtime.ForwardOne(0);
            CHECK(gateway_send_calls == 1);

            send_behavior = SendBehavior::PASS;
            SendTo(runtime.BoundInput(0).endpoint, OpaqueContainer({ 0x02 }));
            runtime.ForwardOne(0);
            CHECK(ReceiveFrom(output.socket.Get()).data == OpaqueContainer({ 0x02 }));

            if(debug)
            {
                CHECK_THAT(captured_error.Str(), Catch::Matchers::ContainsSubstring("output 127.0.0.1:"));
                CHECK_THAT(captured_error.Str(), Catch::Matchers::ContainsSubstring("dropped 1-byte payload"));
            }
            else
                CHECK(captured_error.Str().empty());
        }
    }
}

TEST_CASE("Gateway - interrupted and incomplete sends are not retried", "[gateway][network]")
{
    for(const SendBehavior failure : { SendBehavior::FAIL_EINTR, SendBehavior::INCOMPLETE })
    {
        DYNAMIC_SECTION("behavior=" << static_cast<int>(failure))
        {
            SocketBehaviorGuard behavior;
            BoundSocket output = BindLoopback(AF_INET);
            nst::gateway::Runtime runtime(RuntimeConfig(output.endpoint, {
                                                                             { "127.0.0.1", 0 }
            }));

            SendTo(runtime.BoundInput(0).endpoint, OpaqueContainer({ 0x01, 0x02 }));
            send_behavior = failure;
            runtime.ForwardOne(0);
            CHECK(gateway_send_calls == 1);
        }
    }
}

TEST_CASE("Gateway - interrupted receives resume waiting", "[gateway][network][debug]")
{
    SocketBehaviorGuard behavior;
    BoundSocket output = BindLoopback(AF_INET);
    CapturedStandardError captured_error;
    nst::gateway::Runtime runtime(RuntimeConfig(output.endpoint,
        {
            { "127.0.0.1", 0 }
    },
        true));

    SendTo(runtime.BoundInput(0).endpoint, OpaqueContainer({ 0x42 }));
    receive_interrupts = 1;
    runtime.ForwardOne(0);

    CHECK(gateway_receive_calls == 2);
    CHECK(ReceiveFrom(output.socket.Get()).data == OpaqueContainer({ 0x42 }));
    CHECK_THAT(captured_error.Str(), Catch::Matchers::ContainsSubstring("receive interrupted"));
}

TEST_CASE("Gateway - permanent receive failures are fatal to the forwarding path", "[gateway][network]")
{
    SocketBehaviorGuard behavior;
    BoundSocket output = BindLoopback(AF_INET);
    nst::gateway::Runtime runtime(RuntimeConfig(output.endpoint, {
                                                                     { "127.0.0.1", 0 }
    }));

    receive_failure = EIO;
    CHECK_THROWS_WITH(runtime.ForwardOne(0), Catch::Matchers::ContainsSubstring("receive failed"));
    CHECK(gateway_receive_calls == 1);
}

#ifdef NST_ENABLE_STATISTICS
TEST_CASE("Statistics - gateway counts accepted packets and output rejections", "[statistics][gateway][network]")
{
    for(const auto &packet : { OpaqueContainer({ 1 }), OpaqueContainer({ 1, 2, 3 }) })
    {
        const auto result = ForwardThroughGateway(packet);
        CHECK(result.data == packet);
        CHECK(result.counters[NST_STATISTICS_PACKETS_RECEIVED] == 1);
        CHECK(result.counters[NST_STATISTICS_PACKETS_FORWARDED] == 1);
        CHECK(result.counters[NST_STATISTICS_PACKETS_SENT] == 1);
        CHECK(result.counters[NST_STATISTICS_BYTES_RECEIVED] == packet.size());
        CHECK(result.counters[NST_STATISTICS_BYTES_SENT] == packet.size());
        CHECK(result.counters[NST_STATISTICS_SEND_FAILURES] == 0);
    }
    for(const auto failure : { SendBehavior::FAIL_EIO, SendBehavior::FAIL_EINTR, SendBehavior::INCOMPLETE, SendBehavior::FAIL_EMSGSIZE_ABOVE_LIMIT })
    {
        const auto packet = OpaqueContainer({ 1, 2, 3 });
        const auto result = ForwardThroughGateway(packet, false, failure);
        CHECK(result.counters[NST_STATISTICS_PACKETS_RECEIVED] == 1);
        CHECK(result.counters[NST_STATISTICS_BYTES_RECEIVED] == packet.size());
        CHECK(result.counters[NST_STATISTICS_PACKETS_FORWARDED] == 0);
        CHECK(result.counters[NST_STATISTICS_PACKETS_SENT] == 0);
        CHECK(result.counters[NST_STATISTICS_BYTES_SENT] == 0);
        CHECK(result.counters[NST_STATISTICS_SEND_FAILURES] == 1);
    }
}

TEST_CASE("Statistics - gateway aggregation rejection is not a send failure", "[statistics][gateway][aggregate][network]")
{
    auto large = BuildTimeseries({ 1 }, {});
    large.resize(65488);
    const auto oversized = MakeContainer({
        { nst::IANA_OCP_ID, nst::PAYLOAD_TYPE_TIMESERIES_V1, large }
    });
    const auto rejected = ForwardThroughGateway(oversized, false, SendBehavior::PASS, std::array<uint8_t, 16>{});
    CHECK(rejected.counters[NST_STATISTICS_PACKETS_RECEIVED] == 1);
    CHECK(rejected.counters[NST_STATISTICS_PACKETS_SENT] == 0);
    CHECK(rejected.counters[NST_STATISTICS_SEND_FAILURES] == 0);
    const auto packet = MakeContainer({
        { nst::IANA_OCP_ID, nst::PAYLOAD_TYPE_TIMESERIES_V1, BuildTimeseries({ 5 }, {}) }
    });
    const auto forwarded = ForwardThroughGateway(packet, false, SendBehavior::PASS, std::array<uint8_t, 16>{});
    CHECK(forwarded.counters[NST_STATISTICS_BYTES_RECEIVED] == packet.size());
    CHECK(forwarded.counters[NST_STATISTICS_BYTES_SENT] == forwarded.data.size());
    CHECK(forwarded.counters[NST_STATISTICS_PACKETS_FORWARDED] == 1);
}

TEST_CASE("Statistics - gateway outputs bind to their owning handle", "[statistics][gateway][network]")
{
    BoundSocket output = BindLoopback(AF_INET);
    CGatewayPtr first = CreateCGateway();
    CGatewayPtr second = CreateCGateway();
    REQUIRE(SetUdpOutput(first.get(), output.endpoint) == NST_GATEWAY_STATUS_OK);
    REQUIRE(SetUdpOutput(second.get(), output.endpoint) == NST_GATEWAY_STATUS_OK);
    const auto first_input = AvailableLoopbackEndpoint();
    REQUIRE(nst_gateway_add_input(first.get(), first_input.host.c_str(), first_input.port) == NST_GATEWAY_STATUS_OK);
    REQUIRE(nst_gateway_start(first.get()) == NST_GATEWAY_STATUS_OK);
    const auto second_input = AvailableLoopbackEndpoint();
    REQUIRE(nst_gateway_add_input(second.get(), second_input.host.c_str(), second_input.port) == NST_GATEWAY_STATUS_OK);
    REQUIRE(nst_gateway_start(second.get()) == NST_GATEWAY_STATUS_OK);
    const auto sent = [](nst_gateway_t *gateway)
    {
        uint64_t value = 0;
        REQUIRE(nst_gateway_get_statistics_counter(gateway, NST_STATISTICS_PACKETS_SENT, &value) == NST_GATEWAY_STATUS_OK);
        return value;
    };
    const std::vector<uint8_t> packet = OpaqueContainer({ 1, 2, 3 });
    SendTo(first_input, packet);
    REQUIRE(ReceiveFrom(output.socket.Get()).data == packet);
    REQUIRE(nst_gateway_stop(first.get()) == NST_GATEWAY_STATUS_OK);
    REQUIRE(nst_gateway_wait(first.get()) == NST_GATEWAY_STATUS_OK);
    CHECK(sent(first.get()) == 1);
    CHECK(sent(second.get()) == 0);
    SendTo(second_input, packet);
    REQUIRE(ReceiveFrom(output.socket.Get()).data == packet);
    REQUIRE(nst_gateway_stop(second.get()) == NST_GATEWAY_STATUS_OK);
    REQUIRE(nst_gateway_wait(second.get()) == NST_GATEWAY_STATUS_OK);
    REQUIRE(nst_gateway_reset_statistics(first.get()) == NST_GATEWAY_STATUS_OK);
    CHECK(sent(first.get()) == 0);
    CHECK(sent(second.get()) == 1);
}
#endif
