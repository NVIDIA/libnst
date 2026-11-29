// SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include <arpa/inet.h>
#include <array>
#include <atomic>
#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <chrono>
#include <cstring>
#include <future>
#include <memory>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <system_error>
#include <thread>
#include <unistd.h>
#include <vector>
#include "MockNvmlClient.h"
#include "NstPublisher.h"
#include "PollLoop.h"
#include "SensorRegistry.h"
#include "nst_defs.h"
#include "support/tcp_port.h"

using nstoscope::GpuInfo;
using nstoscope::NstPublisher;
using nstoscope::SensorRegistry;
using nstoscope::testing::MockNvmlClient;

namespace
{

struct UdpListener
{
    int sockfd = -1;
    int port = 0;

    explicit UdpListener()
    {
        sockfd = socket(AF_INET, SOCK_DGRAM, 0);
        REQUIRE(sockfd >= 0);

        timeval tv{};
        tv.tv_sec = 2;
        tv.tv_usec = 0;
        REQUIRE(setsockopt(sockfd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv)) == 0);

        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        addr.sin_port = 0; // ephemeral
        REQUIRE(bind(sockfd, reinterpret_cast<sockaddr *>(&addr), sizeof(addr)) == 0);

        sockaddr_in bound{};
        socklen_t len = sizeof(bound);
        REQUIRE(getsockname(sockfd, reinterpret_cast<sockaddr *>(&bound), &len) == 0);
        port = ntohs(bound.sin_port);
    }

    ~UdpListener()
    {
        if(sockfd >= 0)
        {
            close(sockfd);
        }
    }

    bool ReceivePacket(std::vector<uint8_t> &out)
    {
        uint8_t buf[2048];
        sockaddr_in src{};
        socklen_t srclen = sizeof(src);
        ssize_t n = recvfrom(sockfd, buf, sizeof(buf), 0, reinterpret_cast<sockaddr *>(&src), &srclen);
        if(n <= 0)
        {
            return false;
        }
        out.assign(buf, buf + n);
        return true;
    }
};

GpuInfo MakeGpu(uint32_t i)
{
    GpuInfo info;
    info.index = i;
    info.uuid = "GPU-test-" + std::to_string(i);
    info.name = "TestCard";
    info.serial = "SN" + std::to_string(i);
    return info;
}

void DrainPackets(UdpListener &listener)
{
    std::vector<uint8_t> drain;
    while(listener.ReceivePacket(drain))
    {
    }
}

void RequireTelMagic(const std::vector<uint8_t> &packet)
{
    REQUIRE(packet.size() >= 4);
    CHECK(packet[0] == 'T');
    CHECK(packet[1] == 'E');
    CHECK(packet[2] == 'L');
}

void PublishAllSamples(NstPublisher &publisher, SensorRegistry &registry)
{
    for(const auto &entry : registry.Entries())
    {
        publisher.Publish(entry, registry.Sample(entry));
    }
}

} // namespace

TEST_CASE("NstPublisher emits a TEL-magic UDP packet on dispatch (readings mode)", "[publisher]")
{
    UdpListener listener;
    const std::string endpoint = "udp://127.0.0.1:" + std::to_string(listener.port);

    MockNvmlClient nvml;
    nvml.AddGpu(MakeGpu(0));
    SensorRegistry registry(nvml, { MakeGpu(0) });
    REQUIRE_FALSE(registry.Entries().empty());

    {
        NstPublisher publisher(endpoint, /*manifestIntervalMs=*/60000, /*useSnapshot=*/false, registry.Entries(), registry, std::atomic<bool>(false));

        // The constructor calls DispatchManifest(), which should produce at
        // least one UDP datagram with the "TEL" magic.
        std::vector<uint8_t> firstPacket;
        bool got = false;
        for(int i = 0; i < 5 && !got; ++i)
        {
            got = listener.ReceivePacket(firstPacket);
        }
        REQUIRE(got);
        RequireTelMagic(firstPacket);

        DrainPackets(listener);

        PublishAllSamples(publisher, registry);
        publisher.Dispatch();

        std::vector<uint8_t> samplePacket;
        got = false;
        for(int i = 0; i < 5 && !got; ++i)
        {
            got = listener.ReceivePacket(samplePacket);
        }
        REQUIRE(got);
        RequireTelMagic(samplePacket);
    }
}

TEST_CASE("NstPublisher emits a TEL-magic UDP packet on dispatch (snapshot mode)", "[publisher]")
{
    UdpListener listener;
    const std::string endpoint = "udp://127.0.0.1:" + std::to_string(listener.port);

    MockNvmlClient nvml;
    nvml.AddGpu(MakeGpu(0));
    SensorRegistry registry(nvml, { MakeGpu(0) });
    REQUIRE_FALSE(registry.Entries().empty());

    {
        NstPublisher publisher(endpoint, /*manifestIntervalMs=*/60000, /*useSnapshot=*/true, registry.Entries(), registry, std::atomic<bool>(false));

        std::vector<uint8_t> firstPacket;
        bool got = false;
        for(int i = 0; i < 5 && !got; ++i)
        {
            got = listener.ReceivePacket(firstPacket);
        }
        REQUIRE(got);
        RequireTelMagic(firstPacket);

        DrainPackets(listener);

        PublishAllSamples(publisher, registry);
        publisher.Dispatch();

        std::vector<uint8_t> samplePacket;
        got = false;
        for(int i = 0; i < 5 && !got; ++i)
        {
            got = listener.ReceivePacket(samplePacket);
        }
        REQUIRE(got);
        RequireTelMagic(samplePacket);
    }
}

TEST_CASE("NstPublisher::Publish throws when given an unknown sensor id (readings mode)", "[publisher]")
{
    UdpListener listener;
    const std::string endpoint = "udp://127.0.0.1:" + std::to_string(listener.port);

    MockNvmlClient nvml;
    nvml.AddGpu(MakeGpu(0));
    SensorRegistry registry(nvml, { MakeGpu(0) });
    REQUIRE_FALSE(registry.Entries().empty());

    NstPublisher publisher(endpoint, /*manifestIntervalMs=*/60000, /*useSnapshot=*/false, registry.Entries(), registry, std::atomic<bool>(false));

    nstoscope::SensorEntry bogus = registry.Entries().front();
    bogus.sensorId = 9999;
    REQUIRE_THROWS_AS(publisher.Publish(bogus, 1.0f), std::runtime_error);
}

TEST_CASE("NstPublisher::Publish throws when given an unknown sensor id (snapshot mode)", "[publisher]")
{
    UdpListener listener;
    const std::string endpoint = "udp://127.0.0.1:" + std::to_string(listener.port);

    MockNvmlClient nvml;
    nvml.AddGpu(MakeGpu(0));
    SensorRegistry registry(nvml, { MakeGpu(0) });
    REQUIRE_FALSE(registry.Entries().empty());

    NstPublisher publisher(endpoint, /*manifestIntervalMs=*/60000, /*useSnapshot=*/true, registry.Entries(), registry, std::atomic<bool>(false));

    // A known sensor is accepted; an unknown id is rejected (matching reading mode).
    REQUIRE_NOTHROW(publisher.Publish(registry.Entries().front(), 1.0f));

    nstoscope::SensorEntry bogus = registry.Entries().front();
    bogus.sensorId = 9999;
    REQUIRE_THROWS_AS(publisher.Publish(bogus, 1.0f), std::runtime_error);
}

TEST_CASE("NstPublisher with no entries still dispatches manifest cleanly", "[publisher]")
{
    UdpListener listener;
    const std::string endpoint = "udp://127.0.0.1:" + std::to_string(listener.port);

    MockNvmlClient nvml; // no GPUs
    SensorRegistry registry(nvml, {});
    REQUIRE(registry.Entries().empty());

    REQUIRE_NOTHROW(NstPublisher(endpoint, /*manifestIntervalMs=*/60000, /*useSnapshot=*/false, registry.Entries(), registry, std::atomic<bool>(false)));
}


TEST_CASE("NstPublisher waits for the TCP handshake before sending its initial manifest", "[publisher][tcp]")
{
    const bool useSnapshot = GENERATE(false, true);
    auto listener = nst::test::ReserveLoopbackPort();
    REQUIRE(listen(listener.socket.Get(), 1) == 0);

    MockNvmlClient nvml;
    nvml.AddGpu(MakeGpu(0));
    SensorRegistry registry(nvml, { MakeGpu(0) });
    const std::string endpoint = "tcp://127.0.0.1:" + std::to_string(listener.port);
    auto initialization = std::async(std::launch::async, [&] { return std::make_unique<NstPublisher>(endpoint, 60000, useSnapshot, registry.Entries(), registry, std::atomic<bool>(false)); });

    pollfd pending{ listener.socket.Get(), POLLIN, 0 };
    REQUIRE(poll(&pending, 1, 2000) == 1);
    nst::network::FileDescriptor peer(accept(listener.socket.Get(), nullptr, nullptr));
    REQUIRE(peer);
    const timeval timeout{ 2, 0 };
    REQUIRE(setsockopt(peer.Get(), SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout)) == 0);

    std::array<uint8_t, sizeof(nst::ContainerHeader)> header{};
    REQUIRE(recv(peer.Get(), header.data(), header.size(), MSG_WAITALL) == static_cast<ssize_t>(header.size()));
    CHECK(header == std::array<uint8_t, 4>{ 'T', 'E', 'L', nst::CONTAINER_VERSION });
    // Withhold the server header: a TCP connection alone must not finish initialization.
    CHECK(initialization.wait_for(std::chrono::milliseconds(50)) == std::future_status::timeout);
    REQUIRE(send(peer.Get(), header.data(), header.size(), MSG_NOSIGNAL) == static_cast<ssize_t>(header.size()));
    REQUIRE(initialization.wait_for(std::chrono::seconds(2)) == std::future_status::ready);
    auto publisher = initialization.get();

    const auto receive_payload_type = [&]
    {
        std::array<uint8_t, sizeof(nst::PayloadHeader)> bytes{};
        REQUIRE(recv(peer.Get(), bytes.data(), bytes.size(), MSG_WAITALL) == static_cast<ssize_t>(bytes.size()));
        nst::PayloadHeader payload_header{};
        std::memcpy(&payload_header, bytes.data(), bytes.size());
        std::vector<uint8_t> payload(payload_header.payload_size);
        REQUIRE(recv(peer.Get(), payload.data(), payload.size(), MSG_WAITALL) == static_cast<ssize_t>(payload.size()));
        return payload_header.payload_type_id;
    };
    CHECK(receive_payload_type() == nst::PAYLOAD_TYPE_SENSOR_MANIFEST_V1);
    PublishAllSamples(*publisher, registry);
    publisher->Dispatch();
    CHECK(receive_payload_type() == nst::PAYLOAD_TYPE_TIMESERIES_V1);

    // Prevent reconnects and wait for the client to process the receiver's EOF.
    listener.socket = nst::network::FileDescriptor();
    REQUIRE(shutdown(peer.Get(), SHUT_WR) == 0);
    uint8_t remaining;
    REQUIRE(recv(peer.Get(), &remaining, sizeof(remaining), 0) == 0);

    // Disconnected dispatch returns failure internally without escaping the polling path.
    nstoscope::PollLoop loop(registry, *publisher, std::chrono::milliseconds(10), std::chrono::milliseconds(10));
    REQUIRE_NOTHROW(loop.RunOnce());
    // Stopping immediately exercises the final dispatch on the worker thread.
    loop.Start();
    loop.Stop();
}


TEST_CASE("NstPublisher stops waiting for TCP after five seconds", "[publisher][tcp]")
{
    const auto unavailable = nst::test::ReserveLoopbackPort();
    MockNvmlClient nvml;
    nvml.AddGpu(MakeGpu(0));
    SensorRegistry registry(nvml, { MakeGpu(0) });
    const std::string endpoint = "tcp://127.0.0.1:" + std::to_string(unavailable.port);
    const auto started = std::chrono::steady_clock::now();
    try
    {
        NstPublisher publisher(endpoint, 60000, false, registry.Entries(), registry, std::atomic<bool>(false));
        FAIL("publisher initialized without a TCP peer");
    }
    catch(const std::system_error &error)
    {
        CHECK(error.code() == std::errc::not_connected);
    }
    const auto elapsed = std::chrono::steady_clock::now() - started;
    CHECK(elapsed >= std::chrono::seconds(5));
    CHECK(elapsed < std::chrono::seconds(7));
}
