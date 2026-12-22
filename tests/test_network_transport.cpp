// SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include <arpa/inet.h>
#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <catch2/matchers/catch_matchers_predicate.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstring>
#include <exception>
#include <fcntl.h>
#include <functional>
#include <memory>
#include <mutex>
#include <netinet/in.h>
#include <optional>
#include <stdexcept>
#include <string>
#include <system_error>
#include <tuple>
#include <unistd.h>
#include <utility>
#include <vector>
#include "network_transport.h"
#include "network_transport_udp.h"
#include "nst_defs.h"
#include "stream_record_parser.h"
#include "support/tcp_port.h"
#include "uri.h"

using nst::NetworkHandlers;
using nst::NetworkPeer;
using nst::NetworkTransport;
using nst::NetworkTransportUDP;
using nst::UdpEndpoint;
using nst::UdpOptions;
using nst::network::Role;
using Bytes = std::vector<uint8_t>;

constexpr auto NETWORK_EVENT_TIMEOUT = std::chrono::seconds(5);
constexpr uint32_t TEST_IANA_ID = 32473;
constexpr uint32_t TEST_PAYLOAD_TYPE = 7;

namespace nst::test
{

struct Message
{
    NetworkPeer peer;
    uint32_t iana_id = 0;
    uint32_t payload_type_id = 0;
    Bytes data;
};

// Records what a transport delivers so tests can wait for it without fixed sleeps.
class NetworkCollector
{
public:
    NetworkHandlers Handlers()
    {
        NetworkHandlers handlers;
        handlers.receive = [this](const NetworkPeer &peer, uint32_t iana_id, uint32_t payload_type_id, const uint8_t *data, uint16_t size)
        {
            std::scoped_lock lock(_mutex);
            _messages.push_back(Message{ peer, iana_id, payload_type_id, Bytes(data, data + size) });
            _condition.notify_all();
        };
        handlers.connection = [this](const NetworkPeer &, bool connected)
        {
            std::scoped_lock lock(_mutex);
            _connections += connected ? 1 : 0;
            _condition.notify_all();
        };
        return handlers;
    }

    std::optional<Message> WaitMessage(size_t index)
    {
        std::unique_lock lock(_mutex);
        if(!_condition.wait_for(lock, NETWORK_EVENT_TIMEOUT, [this, index] { return _messages.size() > index; }))
            return std::nullopt;
        return _messages[index];
    }

    bool WaitConnected()
    {
        std::unique_lock lock(_mutex);
        return _condition.wait_for(lock, NETWORK_EVENT_TIMEOUT, [this] { return _connections > 0; });
    }

private:
    std::mutex _mutex;
    std::condition_variable _condition;
    std::vector<Message> _messages;
    size_t _connections = 0;
};

}

using nst::test::NetworkCollector;


// Buffers one payload and dispatches it.
static bool SendPayload(NetworkTransport &transport, const Bytes &payload, const NetworkPeer *peer = nullptr, uint32_t payload_type_id = TEST_PAYLOAD_TYPE)
{
    REQUIRE(transport.AddPayload(TEST_IANA_ID, payload_type_id, payload.data(), static_cast<uint16_t>(payload.size())));
    return transport.DispatchPayloads(peer);
}


// A container header, then a payload record for each payload, numbering payload types from 1.
static Bytes Datagram(const std::vector<Bytes> &payloads)
{
    Bytes datagram{ 'T', 'E', 'L', nst::CONTAINER_VERSION };
    uint32_t payload_type_id = 1;
    for(const Bytes &payload : payloads)
    {
        const nst::PayloadHeader header{ TEST_IANA_ID, payload_type_id++, static_cast<uint16_t>(payload.size()) };
        const size_t offset = datagram.size();
        datagram.resize(offset + sizeof(header));
        std::memcpy(datagram.data() + offset, &header, sizeof(header));
        datagram.insert(datagram.end(), payload.begin(), payload.end());
    }
    return datagram;
}


static UdpEndpoint ParseUdp(const std::string &text)
{
    const nst::network::UriParseResult parsed = nst::network::parse_uri(text);
    REQUIRE(parsed);
    return nst::parse_udp_endpoint(parsed.uri);
}


static auto ErrorCode(int error_number)
{
    return Catch::Matchers::Predicate<std::system_error>([error_number](const std::system_error &error) { return error.code().value() == error_number; },
        "has error code " + std::to_string(error_number));
}


TEST_CASE("UDP transports receive payloads and reply to their sender", "[network]")
{
    NetworkCollector server;
    NetworkTransportUDP listener(
        UdpEndpoint{
            Role::LISTEN, nst::network::Endpoint{ "127.0.0.1", 0 },
             UdpOptions()
    },
        server.Handlers());
    REQUIRE(listener.Bound().size() == 1);
    const uint16_t port = listener.Bound()[0].endpoint.port;

    NetworkCollector client;
    NetworkTransportUDP connector(
        UdpEndpoint{
            Role::CONNECT, nst::network::Endpoint{ "127.0.0.1", port },
             UdpOptions()
    },
        client.Handlers());
    listener.Start();
    connector.Start();

    const Bytes request{ 0x01, 0x02 };
    REQUIRE(SendPayload(connector, request));
    const auto received = server.WaitMessage(0);
    REQUIRE(received);
    CHECK(received->data == request);
    CHECK(received->iana_id == TEST_IANA_ID);
    CHECK(received->payload_type_id == TEST_PAYLOAD_TYPE);
    CHECK(received->peer.address_length != 0);

    const Bytes reply{ 0x7f };
    listener.SetPacketSize(sizeof(nst::ContainerHeader) + sizeof(nst::PayloadHeader) + reply.size());
    CHECK_FALSE(listener.AddPayload(TEST_IANA_ID, TEST_PAYLOAD_TYPE, request.data(), static_cast<uint16_t>(request.size())));
    REQUIRE(SendPayload(listener, reply, &received->peer));
    const auto replied = client.WaitMessage(0);
    REQUIRE(replied);
    CHECK(replied->data == reply);

    CHECK_THROWS_MATCHES(SendPayload(listener, reply), std::system_error, ErrorCode(ENOTCONN));
}


TEST_CASE("UDP transports deliver every payload of a datagram and drop malformed ones", "[network]")
{
#ifdef NST_ENABLE_STATISTICS
    nst::Statistics statistics;
#endif
    NetworkCollector server;
    NetworkTransportUDP listener(
        UdpEndpoint{
            Role::LISTEN, nst::network::Endpoint{ "127.0.0.1", 0 },
             UdpOptions()
    },
        server.Handlers());
    // Bind counters before the worker can receive malformed datagrams.
#ifdef NST_ENABLE_STATISTICS
    listener.SetStatistics(statistics);
#endif
    listener.Start();
    const uint16_t port = listener.Bound()[0].endpoint.port;

    nst::network::FileDescriptor sender(socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0));
    REQUIRE(sender);
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_port = htons(port);
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    const auto send_datagram = [&](const Bytes &datagram)
    { REQUIRE(sendto(sender.Get(), datagram.data(), datagram.size(), 0, reinterpret_cast<const sockaddr *>(&address), sizeof(address)) == static_cast<ssize_t>(datagram.size())); };

    Bytes truncated = Datagram({
        { 1, 2, 3 }
    });
    truncated.pop_back();
    Bytes wrong_version = Datagram({ { 1 } });
    wrong_version[3] = nst::CONTAINER_VERSION + 1;
    Bytes trailing = Datagram({ { 1 } });
    trailing.push_back(0);
    Bytes reserved_id = Datagram({ { 1 } });
    reserved_id.insert(reserved_id.end(), { 'T', 'E', 'L', 0, 1, 0, 0, 0, 1, 0, 0x2a });
    // Each malformed datagram is dropped whole, including its valid leading payloads.
    for(const Bytes &malformed : {
            Bytes{},
            Bytes{ 0x01, 0x02 },
            truncated, wrong_version, trailing, reserved_id, Datagram({ { 1 }, {} }
            )
    })
        send_datagram(malformed);
    send_datagram(Datagram({
        { 0xa1 },
        { 0xb1, 0xb2 },
        { 0xc1 }
    }));

    for(size_t index = 0; index < 3; ++index)
    {
        const auto message = server.WaitMessage(index);
        REQUIRE(message);
        CHECK(message->payload_type_id == index + 1);
    }
    CHECK(server.WaitMessage(1)->data == Bytes{ 0xb1, 0xb2 });
#ifdef NST_ENABLE_STATISTICS
    // Seven rejected datagrams and one container count independently of its three payloads.
    CHECK(statistics.Get(NST_STATISTICS_TOTAL_DATAGRAMS) == 8);
    CHECK(statistics.Get(NST_STATISTICS_INVALID_DATAGRAMS) == 7);
#endif
}


TEST_CASE("UDP transports hand a container's records to the container handler in one call", "[network]")
{
    std::mutex mutex;
    std::condition_variable condition;
    std::vector<Bytes> containers;
    size_t payloads = 0;
    nst::NetworkHandlers handlers;
    handlers.receive = [&](const NetworkPeer &, uint32_t, uint32_t, const uint8_t *, uint16_t)
    {
        std::scoped_lock lock(mutex);
        ++payloads;
    };
    handlers.container = [&](const NetworkPeer &, const uint8_t *records, size_t size)
    {
        std::scoped_lock lock(mutex);
        containers.emplace_back(records, records + size);
        condition.notify_all();
    };
    NetworkTransportUDP listener(
        UdpEndpoint{
            Role::LISTEN, nst::network::Endpoint{ "127.0.0.1", 0 },
             UdpOptions()
    },
        std::move(handlers));
    listener.Start();

    nst::network::FileDescriptor sender(socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0));
    REQUIRE(sender);
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_port = htons(listener.Bound()[0].endpoint.port);
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    const auto send_datagram = [&](const Bytes &datagram)
    { REQUIRE(sendto(sender.Get(), datagram.data(), datagram.size(), 0, reinterpret_cast<const sockaddr *>(&address), sizeof(address)) == static_cast<ssize_t>(datagram.size())); };

    // A malformed datagram reaches neither handler
    Bytes truncated = Datagram({
        { 1, 2, 3 }
    });
    truncated.pop_back();
    send_datagram(truncated);
    const Bytes three = Datagram({
        { 0xa1 },
        { 0xb1, 0xb2 },
        { 0xc1 }
    });
    const Bytes one = Datagram({
        { 0xd1, 0xd2, 0xd3 }
    });
    send_datagram(three);
    send_datagram(one);

    std::unique_lock lock(mutex);
    REQUIRE(condition.wait_for(lock, std::chrono::seconds(5), [&] { return containers.size() == 2; }));
    // The records as they were sent, without the container header, and no call per payload
    CHECK(containers[0] == Bytes(three.begin() + sizeof(nst::ContainerHeader), three.end()));
    CHECK(containers[1] == Bytes(one.begin() + sizeof(nst::ContainerHeader), one.end()));
    CHECK(payloads == 0);
}


TEST_CASE("A transport keeps the storage of its container and empties it after every dispatch", "[network]")
{
    class Recorder final : public NetworkTransport
    {
    public:
        uint64_t GetPacketSize() const override
        {
            return 2000;
        }

        void SetPacketSize(uint64_t) override
        {
            // The size is fixed
        }

        std::vector<const uint8_t *> storage;
        std::vector<Bytes> containers;
        bool fail = false;
        bool refuse = false;

    protected:
        bool SendContainer(const NetworkPeer *, const uint8_t *data, uint64_t size) override
        {
            storage.push_back(data);
            containers.emplace_back(data, data + size);
            if(fail)
                throw std::runtime_error("send failed");
            return !refuse;
        }
    };
    Recorder transport;
    const size_t framing = sizeof(nst::ContainerHeader) + sizeof(nst::PayloadHeader);
    const Bytes large(800, 0xa5);
    const Bytes small(700, 0x5a);

    REQUIRE(SendPayload(transport, large));
    REQUIRE(SendPayload(transport, small));
    REQUIRE(transport.containers.size() == 2);
    CHECK(transport.containers[1].size() == framing + small.size());
    // The second container fits the storage of the first, so nothing was allocated for it
    CHECK(transport.storage[1] == transport.storage[0]);

    // A send that throws leaves no payload behind
    transport.fail = true;
    CHECK_THROWS_WITH(SendPayload(transport, Bytes{ 1, 2, 3 }), "send failed");
    transport.fail = false;
    CHECK(transport.DispatchPayloads());
    REQUIRE(transport.containers.size() == 3);
    REQUIRE(SendPayload(transport, small));
    REQUIRE(transport.containers.size() == 4);
    CHECK(transport.containers[3] == transport.containers[1]);
    CHECK(transport.storage[3] == transport.storage[0]);

    // Nor does a send that the transport refuses, the way a peer that left is reported
    transport.refuse = true;
    CHECK_FALSE(SendPayload(transport, large));
    transport.refuse = false;
    CHECK(transport.DispatchPayloads());
    REQUIRE(transport.containers.size() == 5);
    REQUIRE(SendPayload(transport, small));
    REQUIRE(transport.containers.size() == 6);
    CHECK(transport.containers[5] == transport.containers[1]);
    CHECK(transport.storage[5] == transport.storage[0]);
}


TEST_CASE("TCP transports created from URIs exchange payloads and replies", "[network]")
{
    const auto reservation = nst::test::ReserveLoopbackPort();
    const std::string endpoint = "tcp://127.0.0.1:" + std::to_string(reservation.port);

    NetworkCollector server;
    const auto listener = NetworkTransport::Create(endpoint + "?listen", server.Handlers());
    NetworkCollector client;
    const auto connector = NetworkTransport::Create(endpoint + "?reconnect_min_ms=10&reconnect_max_ms=40", client.Handlers());
    REQUIRE(listener->Bound().size() == 1);
    CHECK(connector->Bound().empty());
    listener->Start();
    connector->Start();
    REQUIRE(server.WaitConnected());
    REQUIRE(client.WaitConnected());

    const Bytes request{ 0x10, 0x20 };
    REQUIRE(SendPayload(*connector, request));
    const auto received = server.WaitMessage(0);
    REQUIRE(received);
    CHECK(received->peer.connection != 0);
    CHECK(received->data == request);

    const Bytes reply{ 0x30 };
    CHECK(SendPayload(*listener, reply, &received->peer));
    const auto replied = client.WaitMessage(0);
    REQUIRE(replied);
    CHECK(replied->data == reply);
}


TEST_CASE("UDP endpoint URIs select a role and receive buffer", "[network][uri]")
{
    const UdpEndpoint remote = ParseUdp("udp://collector.example.com:9000");
    CHECK(remote.role == Role::CONNECT);
    CHECK(remote.endpoint.host == "collector.example.com");
    CHECK(remote.options.receive_buffer_size == 0);

    const UdpEndpoint local = ParseUdp("udp://:9000?receive_buffer_size=4194304&listen");
    CHECK(local.role == Role::LISTEN);
    CHECK(local.endpoint.host.empty());
    CHECK(local.options.receive_buffer_size == 4194304);

    for(const char *uri : { "udp://host:1?bogus=1", "udp://host:1?listen&listen", "udp://host:1?listen=1", "udp://host:1?receive_buffer_size=0", "udp://host:1?receive_buffer_size=1073741824",
            "udp://host:1?receive_buffer_size", "udp://host:1?listen&" })
    {
        INFO(uri);
        CHECK_THROWS_WITH(ParseUdp(uri), Catch::Matchers::ContainsSubstring("invalid UDP URI option"));
    }
    CHECK_THROWS_WITH(ParseUdp("udp://:9000"), Catch::Matchers::ContainsSubstring("requires a host"));
    CHECK_THROWS_WITH(NetworkTransport::Create("udp://:9000"), Catch::Matchers::ContainsSubstring("requires a host"));
}


TEST_CASE("UDP wildcard listener binds IPv4 and reports its sockets", "[network]")
{
    NetworkTransportUDP listener(
        UdpEndpoint{
            Role::LISTEN, nst::network::Endpoint{ "", 0 },
             UdpOptions()
    },
        {});
    bool ipv4 = false;
    for(const nst::network::BoundAddress &bound : listener.Bound())
        ipv4 = ipv4 || bound.address_family == AF_INET;
    CHECK(ipv4);
}


TEST_CASE("UDP listener stopped before it starts does not leave workers blocked", "[network]")
{
    NetworkCollector collector;
    NetworkTransportUDP listener(
        UdpEndpoint{
            Role::LISTEN, nst::network::Endpoint{ "127.0.0.1", 0 },
             UdpOptions()
    },
        collector.Handlers());
    listener.Stop();
    listener.Start();
    const auto before = std::chrono::steady_clock::now();
    listener.Join();
    CHECK(std::chrono::steady_clock::now() - before < NETWORK_EVENT_TIMEOUT);
}


TEST_CASE("UDP worker reports the original receive failure and contains notification exceptions", "[network]")
{
    bool throw_notification = false;
    SECTION("failure callback returns") {}
    SECTION("failure callback throws")
    {
        throw_notification = true;
    }

    std::mutex mutex;
    std::condition_variable condition;
    std::exception_ptr failure;
    size_t notifications = 0;
    NetworkHandlers handlers;
    handlers.receive = [](const NetworkPeer &, uint32_t, uint32_t, const uint8_t *, uint16_t) { throw std::runtime_error("receive callback failed"); };
    handlers.failure = [&](std::exception_ptr error)
    {
        {
            std::scoped_lock lock(mutex);
            failure = error;
            ++notifications;
        }
        condition.notify_one();
        if(throw_notification)
            throw std::logic_error("failure callback failed");
    };
    NetworkTransportUDP listener(
        UdpEndpoint{
            Role::LISTEN, nst::network::Endpoint{ "127.0.0.1", 0 },
             UdpOptions()
    },
        std::move(handlers));
    NetworkTransportUDP sender(
        UdpEndpoint{
            Role::CONNECT, nst::network::Endpoint{ "127.0.0.1", listener.Bound()[0].endpoint.port },
             UdpOptions()
    },
        {});
    listener.Start();
    REQUIRE(SendPayload(sender, Bytes{ 1 }));
    {
        std::unique_lock lock(mutex);
        REQUIRE(condition.wait_for(lock, NETWORK_EVENT_TIMEOUT, [&] { return failure != nullptr; }));
    }
    listener.Stop();
    listener.Join();
    CHECK(notifications == 1);
    CHECK_THROWS_WITH(std::rethrow_exception(failure), "receive callback failed");
}


TEST_CASE("File descriptor moves preserve unique ownership and close replaced resources", "[network]")
{
    const int original = open("/dev/null", O_RDONLY | O_CLOEXEC);
    REQUIRE(original >= 0);
    {
        nst::network::FileDescriptor source(original);
        nst::network::FileDescriptor moved(std::move(source));
        CHECK_FALSE(source);
        CHECK(moved.Get() == original);

        nst::network::FileDescriptor destination(open("/dev/null", O_RDONLY | O_CLOEXEC));
        REQUIRE(destination);
        const int replaced = destination.Get();
        destination = std::move(moved);
        CHECK_FALSE(moved);
        CHECK(destination.Get() == original);
        CHECK(fcntl(replaced, F_GETFD) == -1);
        CHECK(errno == EBADF);

        std::vector<nst::network::FileDescriptor> owners;
        owners.reserve(1);
        owners.push_back(std::move(destination));
        owners.emplace_back();
        CHECK_FALSE(destination);
        CHECK(owners.front().Get() == original);
        CHECK(fcntl(original, F_GETFD) >= 0);
    }
    CHECK(fcntl(original, F_GETFD) == -1);
    CHECK(errno == EBADF);
}


static void AppendRecord(Bytes &stream, uint32_t iana_id, uint32_t payload_type_id, const Bytes &body)
{
    const nst::PayloadHeader header{ iana_id, payload_type_id, static_cast<uint16_t>(body.size()) };
    const auto *bytes = reinterpret_cast<const uint8_t *>(&header);
    stream.insert(stream.end(), bytes, bytes + sizeof(header));
    stream.insert(stream.end(), body.begin(), body.end());
}


TEST_CASE("Stream record parser reassembles records from any split and rejects malformed streams", "[network]")
{
    const size_t chunk = GENERATE(1, 3, 1000);
    // A repeated container header between records is skipped
    Bytes stream{ 'T', 'E', 'L', nst::CONTAINER_VERSION };
    AppendRecord(stream, nst::IANA_NVIDIA_ID, nst::PAYLOAD_TYPE_ACTUATION_REQUEST_V1, { 1, 2, 3 });
    stream.insert(stream.end(), { 'T', 'E', 'L', nst::CONTAINER_VERSION });
    AppendRecord(stream, 1, 2, { 4 });
    using Record = std::tuple<uint32_t, uint32_t, Bytes>;
    std::vector<Record> records;
    size_t starts = 0;
    const auto start = [&starts] { ++starts; };
    const auto record = [&records, &starts](uint32_t iana_id, uint32_t payload_type_id, uint8_t *data, uint16_t size)
    {
        CHECK(starts == 1);
        CHECK(reinterpret_cast<uintptr_t>(data) % alignof(uint64_t) == 0);
        records.emplace_back(iana_id, payload_type_id, Bytes(data, data + size));
    };
    // About 64 KiB, too large for the stack
    const auto parser = std::make_unique<nst::StreamRecordParser>();
    CHECK(std::string(parser->Finish()) == "peer closed before sending a NST container header");
    for(size_t offset = 0; offset < stream.size(); offset += chunk)
        REQUIRE(parser->Append(stream.data() + offset, std::min(chunk, stream.size() - offset), start, record) == nullptr);
    CHECK(starts == 1);
    CHECK(records
          == std::vector<Record>{
              { nst::IANA_NVIDIA_ID, nst::PAYLOAD_TYPE_ACTUATION_REQUEST_V1, { 1, 2, 3 } },
              { 1,                   2,                                      { 4 }       }
    });
    // The peer may end its direction between records, not inside one
    CHECK(parser->Finish() == nullptr);
    REQUIRE(parser->Append(stream.data() + 4, 5, start, record) == nullptr);
    CHECK(std::string(parser->Finish()) == "peer closed with an incomplete payload");

    // Errors persist until the next stream
    const Bytes bad_header{ 'Z', 'A', 'X', nst::CONTAINER_VERSION };
    parser->Reset();
    CHECK(std::string(parser->Append(bad_header.data(), bad_header.size(), start, record)) == "peer did not send a NST container header");
    CHECK(parser->Append(stream.data(), stream.size(), start, record) != nullptr);
    CHECK(std::string(parser->Finish()) == "peer did not send a NST container header");
    Bytes empty_payload{ 'T', 'E', 'L', nst::CONTAINER_VERSION };
    AppendRecord(empty_payload, 1, 2, {});
    parser->Reset();
    CHECK(std::string(parser->Append(empty_payload.data(), empty_payload.size(), start, record)) == "peer sent an empty payload");
    Bytes repeated_version{ 'T', 'E', 'L', nst::CONTAINER_VERSION, 'T', 'E', 'L', static_cast<uint8_t>(nst::CONTAINER_VERSION + 1) };
    parser->Reset();
    CHECK(std::string(parser->Append(repeated_version.data(), repeated_version.size(), start, record)) == "peer sent an unsupported NST container version");
    CHECK(records.size() == 2);
    CHECK(starts == 3);
}


TEST_CASE("IANA ids beginning with the container identifier are reserved on every transport", "[network]")
{
    uint32_t reserved = 0;
    std::memcpy(&reserved, nst::NST_CONTAINER_ID.data(), nst::NST_CONTAINER_ID.size());
    CHECK(nst::NetworkTransport::ReservedIanaId(reserved));
    CHECK(nst::NetworkTransport::ReservedIanaId(reserved | 0xff000000U));
    CHECK_FALSE(nst::NetworkTransport::ReservedIanaId(nst::IANA_NVIDIA_ID));
    CHECK_FALSE(nst::NetworkTransport::ReservedIanaId(nst::IANA_OCP_ID));

    NetworkTransportUDP transport(
        UdpEndpoint{
            Role::CONNECT, { "127.0.0.1", 9 },
             {}
    },
        {});
    const uint8_t body = 1;
    CHECK_THROWS_AS(transport.AddPayload(reserved, 1, &body, 1), std::invalid_argument);
    CHECK(transport.AddPayload(nst::IANA_NVIDIA_ID, 1, &body, 1));
}
