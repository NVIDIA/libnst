// SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include <arpa/inet.h>
#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <catch2/matchers/catch_matchers_predicate.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <filesystem>
#include <functional>
#include <future>
#include <limits>
#include <mutex>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <optional>
#include <stdexcept>
#include <string>
#include <sys/socket.h>
#include <system_error>
#include <thread>
#include <unistd.h>
#include <vector>
#include "network_transport_tcp.h"
#include "nst_defs.h"
#include "support/callback_gate.h"
#include "support/tcp_peer.h"
#include "support/tcp_port.h"
#include "uri.h"


using nst::NetworkHandlers;
using nst::NetworkPeer;
using nst::NetworkTransportTCP;
using nst::TcpEndpoint;
using nst::TcpOptions;
using nst::TcpWhenFull;
using nst::network::Role;
using nst::test::Bytes;
using nst::test::EVENT_TIMEOUT;
using nst::test::ReceivedPayload;
using nst::test::TcpConnectionId;

constexpr uint32_t TEST_IANA_ID = 32473;
constexpr uint32_t TEST_PAYLOAD_TYPE = 7;
const Bytes CONTAINER_HEADER{ 'T', 'E', 'L', nst::CONTAINER_VERSION };

static TcpEndpoint Parse(std::string_view text, const TcpOptions &defaults = {})
{
    const nst::network::UriParseResult parsed = nst::network::parse_uri(text);
    if(!parsed)
        throw std::invalid_argument(parsed.message);
    return nst::parse_tcp_endpoint(parsed.uri, defaults);
}


using nst::test::TcpPeer;

static auto ErrorCode(int error_number)
{
    return Catch::Matchers::Predicate<std::system_error>([error_number](const std::system_error &error) { return error.code().value() == error_number; },
        "has error code " + std::to_string(error_number));
}


static TcpOptions FastReconnect()
{
    TcpOptions options;
    options.reconnect_min = std::chrono::milliseconds(10);
    options.reconnect_max = std::chrono::milliseconds(40);
    return options;
}


static TcpEndpoint Listen(uint16_t port, TcpOptions options = {})
{
    return TcpEndpoint{
        Role::LISTEN, nst::network::Endpoint{ "127.0.0.1", port },
         options
    };
}


static NetworkPeer PeerOf(TcpConnectionId connection)
{
    NetworkPeer peer;
    peer.connection = connection;
    return peer;
}


static TcpEndpoint Connect(uint16_t port, TcpOptions options = FastReconnect())
{
    return TcpEndpoint{
        Role::CONNECT, nst::network::Endpoint{ "127.0.0.1", port },
         options
    };
}


// Buffers one payload and dispatches it.
static bool SendPayload(nst::NetworkTransport &transport, const Bytes &payload, const NetworkPeer *peer = nullptr, uint32_t payload_type_id = TEST_PAYLOAD_TYPE)
{
    REQUIRE(transport.AddPayload(TEST_IANA_ID, payload_type_id, payload.data(), static_cast<uint16_t>(payload.size())));
    return transport.DispatchPayloads(peer);
}


// One payload record as it appears on a TCP stream.
static Bytes Record(const Bytes &payload, uint32_t payload_type_id = TEST_PAYLOAD_TYPE)
{
    const nst::PayloadHeader header{ TEST_IANA_ID, payload_type_id, static_cast<uint16_t>(payload.size()) };
    Bytes record(sizeof(header));
    std::memcpy(record.data(), &header, sizeof(header));
    record.insert(record.end(), payload.begin(), payload.end());
    return record;
}


static void CheckPayload(const std::optional<ReceivedPayload> &received, const Bytes &data, uint32_t payload_type_id = TEST_PAYLOAD_TYPE)
{
    REQUIRE(received);
    CHECK(received->iana_id == TEST_IANA_ID);
    CHECK(received->payload_type_id == payload_type_id);
    CHECK(received->data == data);
}


static nst::network::FileDescriptor RawConnect(uint16_t port)
{
    nst::network::FileDescriptor socket_fd(socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0));
    REQUIRE(socket_fd);
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_port = htons(port);
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    REQUIRE(connect(socket_fd.Get(), reinterpret_cast<const sockaddr *>(&address), sizeof(address)) == 0);
    timeval timeout{ 5, 0 };
    REQUIRE(setsockopt(socket_fd.Get(), SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout)) == 0);
    return socket_fd;
}


static void RawSend(int socket_fd, const Bytes &bytes)
{
    REQUIRE(send(socket_fd, bytes.data(), bytes.size(), MSG_NOSIGNAL) == static_cast<ssize_t>(bytes.size()));
}


// Reads exactly the expected bytes and compares them.
static void RawExpect(int socket_fd, const Bytes &expected)
{
    Bytes received(expected.size());
    REQUIRE(recv(socket_fd, received.data(), received.size(), MSG_WAITALL) == static_cast<ssize_t>(received.size()));
    CHECK(received == expected);
}


// A raw peer that completed the container header exchange.
static nst::network::FileDescriptor RawHandshake(uint16_t port)
{
    nst::network::FileDescriptor socket_fd = RawConnect(port);
    RawSend(socket_fd.Get(), CONTAINER_HEADER);
    RawExpect(socket_fd.Get(), CONTAINER_HEADER);
    return socket_fd;
}


static bool PeerClosed(int socket_fd)
{
    uint8_t byte = 0;
    return recv(socket_fd, &byte, 1, 0) == 0;
}


static uint16_t PortOf(const sockaddr_storage &address)
{
    return ntohs(reinterpret_cast<const sockaddr_in &>(address).sin_port);
}


// Finds this process's connected TCP sockets whose local or peer port matches.
static std::vector<int> ConnectedSockets(uint16_t port, bool local)
{
    std::vector<int> found;
    for(const auto &entry : std::filesystem::directory_iterator("/proc/self/fd"))
    {
        const int socket_fd = std::stoi(entry.path().filename().string());
        sockaddr_storage address{};
        socklen_t length = sizeof(address);
        sockaddr_storage peer{};
        socklen_t peer_length = sizeof(peer);
        if(getsockname(socket_fd, reinterpret_cast<sockaddr *>(&address), &length) != 0 || address.ss_family != AF_INET)
            continue;
        if(getpeername(socket_fd, reinterpret_cast<sockaddr *>(&peer), &peer_length) != 0)
            continue;
        if(PortOf(local ? address : peer) == port)
            found.push_back(socket_fd);
    }
    return found;
}


static int SocketOption(int socket_fd, int level, int option)
{
    int value = -1;
    socklen_t length = sizeof(value);
    REQUIRE(getsockopt(socket_fd, level, option, &value, &length) == 0);
    return value;
}


TEST_CASE("TCP endpoint parser applies defaults and every option", "[tcp][uri]")
{
    TcpOptions defaults;
    defaults.max_clients = 7;
    const TcpEndpoint plain = Parse("tcp://collector.example.com:9000", defaults);
    CHECK(plain.role == Role::CONNECT);
    CHECK(plain.endpoint.host == "collector.example.com");
    CHECK(plain.endpoint.port == 9000);
    CHECK(plain.options.max_clients == 7);
    CHECK(plain.options.user_timeout == std::chrono::milliseconds(20000));
    CHECK(plain.options.handshake_timeout == std::chrono::milliseconds(5000));

    const TcpEndpoint wildcard = Parse("tcp://:9000?listen");
    CHECK(wildcard.role == Role::LISTEN);
    CHECK(wildcard.endpoint.host.empty());

    const std::string every_option = std::string("tcp://[::1]:1?nodelay=0&keepalive=0&keepalive_idle_s=32767&keepalive_interval_s=1&keepalive_count=127")
                                   + "&user_timeout_ms=1&send_timeout_ms=2147483647&handshake_timeout_ms=2" + "&connect_timeout_ms=3&reconnect_min_ms=4&reconnect_max_ms=4";
    const TcpEndpoint connect = Parse(every_option);
    CHECK(connect.endpoint.host == "::1");
    CHECK_FALSE(connect.options.no_delay);
    CHECK_FALSE(connect.options.keepalive);
    CHECK(connect.options.keepalive_idle == std::chrono::seconds(32767));
    CHECK(connect.options.keepalive_interval == std::chrono::seconds(1));
    CHECK(connect.options.keepalive_count == 127);
    CHECK(connect.options.user_timeout == std::chrono::milliseconds(1));
    CHECK(connect.options.send_timeout == std::chrono::milliseconds(2147483647));
    CHECK(connect.options.handshake_timeout == std::chrono::milliseconds(2));
    CHECK(connect.options.connect_timeout == std::chrono::milliseconds(3));
    CHECK(connect.options.reconnect_min == std::chrono::milliseconds(4));
    CHECK(connect.options.reconnect_max == std::chrono::milliseconds(4));

    const TcpEndpoint listen = Parse("tcp://127.0.0.1:1?max_clients=1&when_full=replace_oldest&listen&handshake_timeout_ms=9");
    CHECK(listen.role == Role::LISTEN);
    CHECK(listen.options.max_clients == 1);
    CHECK(listen.options.when_full == TcpWhenFull::REPLACE_OLDEST);
    CHECK(listen.options.handshake_timeout == std::chrono::milliseconds(9));
    CHECK(Parse("tcp://:1?listen&when_full=reject", listen.options).options.when_full == TcpWhenFull::REJECT);
}


TEST_CASE("TCP endpoint parser rejects invalid URIs and options", "[tcp][uri]")
{
    const std::vector<std::pair<std::string_view, std::string_view>> invalid{
        { "udp://host:1",                                         "scheme"                   },
        { "tcp://:1",                                             "requires a host"          },
        { "tcp://host:1?bogus=1",                                 "unknown TCP URI option"   },
        { "tcp://host:1?max_frame_size=65535",                    "unknown TCP URI option"   },
        { "tcp://host:1?listen=1",                                "takes no value"           },
        { "tcp://host:1?nodelay",                                 "requires a value"         },
        { "tcp://host:1?nodelay=1&nodelay=1",                     "more than once"           },
        { "tcp://host:1?nodelay=1&",                              "empty option"             },
        { "tcp://host:1?&nodelay=1",                              "empty option"             },
        { "tcp://host:1?nodelay=2",                               "0 or 1"                   },
        { "tcp://host:1?keepalive=yes",                           "0 or 1"                   },
        { "tcp://host:1?keepalive_idle_s=0",                      "keepalive_idle_s"         },
        { "tcp://host:1?keepalive_idle_s=32768",                  "keepalive_idle_s"         },
        { "tcp://host:1?keepalive_interval_s=32768",              "keepalive_interval_s"     },
        { "tcp://host:1?keepalive_count=128",                     "keepalive_count"          },
        { "tcp://host:1?user_timeout_ms=0",                       "user_timeout_ms"          },
        { "tcp://host:1?send_timeout_ms=2147483648",              "send_timeout_ms"          },
        { "tcp://host:1?handshake_timeout_ms=0",                  "handshake_timeout_ms"     },
        { "tcp://host:1?connect_timeout_ms=1x",                   "connect_timeout_ms"       },
        { "tcp://host:1?reconnect_min_ms=",                       "reconnect_min_ms"         },
        { "tcp://host:1?reconnect_min_ms=20&reconnect_max_ms=10", "must not exceed"          },
        { "tcp://host:1?max_clients=1",                           "listen role"              },
        { "tcp://host:1?when_full=reject",                        "listen role"              },
        { "tcp://host:1?listen&connect_timeout_ms=1",             "connect role"             },
        { "tcp://host:1?listen&reconnect_max_ms=1",               "connect role"             },
        { "tcp://host:1?listen&max_clients=0",                    "max_clients"              },
        { "tcp://host:1?listen&when_full=oldest",                 "reject or replace_oldest" },
        { "tcp://host:1?listen&listen",                           "more than once"           },
    };
    for(const auto &[uri, expected] : invalid)
    {
        INFO(uri);
        CHECK_THROWS_WITH(Parse(uri), Catch::Matchers::ContainsSubstring(std::string(expected)));
    }
}


TEST_CASE("TCP transport exchanges payloads in both directions", "[tcp][network]")
{
    TcpPeer server;
    NetworkTransportTCP listener(Listen(0), server.Handlers());
    listener.Start();
    const uint16_t port = listener.Bound().at(0).endpoint.port;

    TcpPeer client;
    NetworkTransportTCP connector(Connect(port), client.Handlers());
    connector.Start();
    REQUIRE(client.WaitConnected(1));
    REQUIRE(server.WaitConnected(1));

    const Bytes request{ 0x01, 0x02, 0x03 };
    REQUIRE(SendPayload(connector, request));
    const auto received = server.WaitPayload(0);
    CheckPayload(received, request);
    CHECK(received->connection == server.Connected(0));

    const Bytes reply{ 0xaa };
    const NetworkPeer peer = PeerOf(received->connection);
    REQUIRE(SendPayload(listener, reply, &peer));
    CheckPayload(client.WaitPayload(0), reply);

    // One dispatch of several payloads arrives as separate payloads, in order.
    for(const uint32_t payload_type_id : { 10u, 11u, 12u })
    {
        const Bytes payload(payload_type_id, static_cast<uint8_t>(payload_type_id));
        REQUIRE(connector.AddPayload(TEST_IANA_ID, payload_type_id, payload.data(), static_cast<uint16_t>(payload.size())));
    }
    REQUIRE(connector.DispatchPayloads());
    for(const uint32_t payload_type_id : { 10u, 11u, 12u })
        CheckPayload(server.WaitPayload(payload_type_id - 9), Bytes(payload_type_id, static_cast<uint8_t>(payload_type_id)), payload_type_id);

    const Bytes largest(std::numeric_limits<uint16_t>::max(), 0x5c);
    connector.SetPacketSize(sizeof(nst::ContainerHeader) + sizeof(nst::PayloadHeader) + largest.size());
    REQUIRE(SendPayload(connector, largest));
    CheckPayload(server.WaitPayload(4), largest);

    const NetworkPeer gone = PeerOf(received->connection + 1000);
    CHECK_FALSE(SendPayload(listener, reply, &gone));
    CHECK(listener.DispatchPayloads());
    CHECK_FALSE(server.Failed());
    CHECK_FALSE(client.Failed());
}


TEST_CASE("TCP transport buffers payloads up to the packet size", "[tcp][network]")
{
    NetworkTransportTCP listener(Listen(0), {});
    const Bytes payload(10, 0x01);
    listener.SetPacketSize(sizeof(nst::ContainerHeader) + 2 * (sizeof(nst::PayloadHeader) + payload.size()));
    CHECK(listener.AddPayload(TEST_IANA_ID, TEST_PAYLOAD_TYPE, payload.data(), static_cast<uint16_t>(payload.size())));
    CHECK(listener.AddPayload(TEST_IANA_ID, TEST_PAYLOAD_TYPE, payload.data(), static_cast<uint16_t>(payload.size())));
    CHECK_FALSE(listener.AddPayload(TEST_IANA_ID, TEST_PAYLOAD_TYPE, payload.data(), 1));
    CHECK_THROWS_AS(listener.AddPayload(TEST_IANA_ID, TEST_PAYLOAD_TYPE, payload.data(), 0), std::invalid_argument);

    // A failed dispatch still empties the buffer.
    CHECK_THROWS_MATCHES(listener.DispatchPayloads(), std::system_error, ErrorCode(ENOTCONN));
    CHECK(listener.DispatchPayloads());
    CHECK(listener.AddPayload(TEST_IANA_ID, TEST_PAYLOAD_TYPE, payload.data(), static_cast<uint16_t>(payload.size())));
}


TEST_CASE("TCP transport exchanges payloads over IPv6 loopback", "[tcp][network]")
{
    TcpPeer server;
    TcpEndpoint endpoint = Listen(0);
    endpoint.endpoint.host = "::1";
    NetworkTransportTCP listener(std::move(endpoint), server.Handlers());
    listener.Start();
    TcpPeer client;
    NetworkTransportTCP connector(Parse("tcp://[::1]:" + std::to_string(listener.Bound().at(0).endpoint.port)), client.Handlers());
    connector.Start();
    REQUIRE(client.WaitConnected(1));
    REQUIRE(server.WaitConnected(1));

    const Bytes payload{ 0x01, 0x02 };
    REQUIRE(SendPayload(connector, payload));
    const auto received = server.WaitPayload(0);
    CheckPayload(received, payload);
    const NetworkPeer peer = PeerOf(received->connection);
    REQUIRE(SendPayload(listener, payload, &peer));
    CheckPayload(client.WaitPayload(0), payload);
}


TEST_CASE("Socket address failures have a dedicated exception type", "[tcp][network]")
{
    const sockaddr address{};
    CHECK_THROWS_AS(nst::network::numeric_endpoint(&address, sizeof(address)), nst::network::AddressError);
    std::string error;
    CHECK_FALSE(nst::network::resolve({ "invalid host", 9000 }, SOCK_STREAM, false, error));
    CHECK_THAT(error, Catch::Matchers::ContainsSubstring("failed to resolve"));
}


TEST_CASE("TCP transport rejects a repeated start", "[tcp][network]")
{
    NetworkTransportTCP listener(Listen(0), {});
    listener.Start();
    CHECK_THROWS_MATCHES(listener.Start(), std::system_error, ErrorCode(EALREADY));
}


TEST_CASE("TCP transport contains callback exceptions and still closes peers", "[tcp][network]")
{
    TcpPeer server;
    NetworkHandlers handlers = server.Handlers();
    handlers.receive = [](const NetworkPeer &, uint32_t, uint32_t, const uint8_t *, uint16_t) { throw 42; };
    handlers.failure = [record = handlers.failure](std::exception_ptr failure)
    {
        record(failure);
        throw 43;
    };
    NetworkTransportTCP listener(Listen(0), std::move(handlers));
    listener.Start();
    TcpPeer client;
    NetworkTransportTCP connector(Connect(listener.Bound().at(0).endpoint.port), client.Handlers());
    connector.Start();
    REQUIRE(client.WaitConnected(1));
    REQUIRE(server.WaitConnected(1));

    const Bytes payload{ 0x01 };
    REQUIRE(SendPayload(connector, payload));
    REQUIRE(client.WaitDisconnected(1));
    listener.Join();
    CHECK(server.WaitDisconnected(1));
    CHECK(server.Failed());
    CHECK_FALSE(client.Failed());
    CHECK_THROWS_AS(SendPayload(listener, payload), int);
    const NetworkPeer peer = PeerOf(server.Connected(0));
    CHECK_THROWS_AS(SendPayload(listener, payload, &peer), int);
}


TEST_CASE("TCP transport reports every remaining peer disconnected on stop", "[tcp][network]")
{
    const bool fail_disconnect = GENERATE(false, true);
    TcpPeer server;
    NetworkHandlers handlers = server.Handlers();
    if(fail_disconnect)
    {
        handlers.connection = [record = handlers.connection](const NetworkPeer &peer, bool connected)
        {
            record(peer, connected);
            if(!connected)
                throw 42;
        };
    }
    NetworkTransportTCP listener(Listen(0), std::move(handlers));
    listener.Start();
    const uint16_t port = listener.Bound().at(0).endpoint.port;
    TcpPeer first;
    TcpPeer second;
    NetworkTransportTCP first_connector(Connect(port), first.Handlers());
    NetworkTransportTCP second_connector(Connect(port), second.Handlers());
    first_connector.Start();
    second_connector.Start();
    REQUIRE(first.WaitConnected(1));
    REQUIRE(second.WaitConnected(1));
    REQUIRE(server.WaitConnected(2));

    listener.Stop();
    listener.Join();
    CHECK(server.WaitDisconnected(2));
    CHECK(first.WaitDisconnected(1));
    CHECK(second.WaitDisconnected(1));
    CHECK(server.Failed() == fail_disconnect);
    if(fail_disconnect)
    {
        const NetworkPeer peer = PeerOf(server.Connected(0));
        CHECK_THROWS_AS(SendPayload(listener, Bytes{ 1 }, &peer), int);
    }
}


TEST_CASE("TCP stop disconnects peers before a blocked callback finishes", "[tcp][network]")
{
    nst::test::CallbackGate gate;
    TcpPeer server;
    NetworkHandlers handlers = server.Handlers();
    handlers.receive = [&](const NetworkPeer &, uint32_t, uint32_t, const uint8_t *, uint16_t) { gate.Block(); };
    NetworkTransportTCP listener(Listen(0), std::move(handlers));
    TcpPeer client;
    NetworkTransportTCP connector(Connect(listener.Bound().at(0).endpoint.port), client.Handlers());
    std::future<void> joined;
    nst::test::CallbackRelease release(gate);
    listener.Start();
    connector.Start();
    REQUIRE(server.WaitConnected(1));
    REQUIRE(client.WaitConnected(1));
    REQUIRE(SendPayload(connector, Bytes{ 1 }));
    REQUIRE(gate.WaitEntered());
    listener.Stop();
    listener.Stop();
    joined = std::async(std::launch::async, [&] { listener.Join(); });
    REQUIRE(client.WaitDisconnected(1));
    CHECK(joined.wait_for(std::chrono::milliseconds(0)) == std::future_status::timeout);
    gate.Release();
    REQUIRE(joined.wait_for(EVENT_TIMEOUT) == std::future_status::ready);
    joined.get();
    CHECK(server.WaitDisconnected(1));
}


TEST_CASE("TCP peers are connected only after exchanging container headers", "[tcp][network]")
{
    TcpPeer server;
    NetworkTransportTCP listener(Listen(0), server.Handlers());
    listener.Start();
    const uint16_t port = listener.Bound().at(0).endpoint.port;

    // The listener sends its header at once but waits for ours before reporting the peer.
    nst::network::FileDescriptor raw = RawConnect(port);
    RawExpect(raw.Get(), CONTAINER_HEADER);
    CHECK(server.ConnectedCount() == 0);
    CHECK_THROWS_MATCHES(SendPayload(listener, Bytes{ 1 }), std::system_error, ErrorCode(ENOTCONN));

    RawSend(raw.Get(), CONTAINER_HEADER);
    REQUIRE(server.WaitConnected(1));
    REQUIRE(SendPayload(listener, Bytes{ 2 }));
    RawExpect(raw.Get(), Record({ 2 }));
}


TEST_CASE("TCP closes a peer that sends no NST container header", "[tcp][network]")
{
    const Bytes header = GENERATE(Bytes{ 'T', 'E', 'X', nst::CONTAINER_VERSION }, Bytes{ 'T', 'E', 'L', nst::CONTAINER_VERSION + 1 }, Bytes{ 'G', 'E', 'T', ' ' });
    TcpPeer server;
    NetworkTransportTCP listener(Listen(0), server.Handlers());
    listener.Start();

    nst::network::FileDescriptor raw = RawConnect(listener.Bound().at(0).endpoint.port);
    RawExpect(raw.Get(), CONTAINER_HEADER);
    RawSend(raw.Get(), header);
    CHECK(PeerClosed(raw.Get()));
    CHECK(server.WaitForLog("did not send a NST container header"));
    CHECK(server.ConnectedCount() == 0);
}


TEST_CASE("TCP closes a silent peer after the handshake timeout", "[tcp][network]")
{
    const bool partial_header = GENERATE(false, true);
    TcpPeer server;
    TcpOptions options;
    options.handshake_timeout = std::chrono::milliseconds(50);
    NetworkTransportTCP listener(Listen(0, options), server.Handlers());
    // Queue partial input before the I/O thread starts the handshake deadline.
    nst::network::FileDescriptor raw = RawConnect(listener.Bound().at(0).endpoint.port);
    if(partial_header)
        RawSend(raw.Get(), { 'T', 'E' });
    listener.Start();
    RawExpect(raw.Get(), CONTAINER_HEADER);
    CHECK(PeerClosed(raw.Get()));
    CHECK(server.WaitForLog("sent no NST container header within 50 ms"));
    CHECK(server.ConnectedCount() == 0);
}


TEST_CASE("TCP connect role backs off after a failed handshake", "[tcp][network]")
{
    const auto reservation = nst::test::ReserveLoopbackPort();
    nst::network::FileDescriptor listening(socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0));
    REQUIRE(listening);
    const int enabled = 1;
    REQUIRE(setsockopt(listening.Get(), SOL_SOCKET, SO_REUSEADDR, &enabled, sizeof(enabled)) == 0);
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_port = htons(reservation.port);
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    REQUIRE(bind(listening.Get(), reinterpret_cast<const sockaddr *>(&address), sizeof(address)) == 0);
    REQUIRE(listen(listening.Get(), 4) == 0);
    timeval timeout{ 5, 0 };
    REQUIRE(setsockopt(listening.Get(), SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout)) == 0);

    TcpPeer client;
    TcpOptions options;
    options.reconnect_min = std::chrono::milliseconds(200);
    options.reconnect_max = std::chrono::milliseconds(400);
    NetworkTransportTCP connector(Connect(reservation.port, options), client.Handlers());
    connector.Start();

    // A service that answers with something other than a NST container header.
    std::vector<std::chrono::steady_clock::time_point> accepted;
    for(int attempt = 0; attempt < 2; ++attempt)
    {
        nst::network::FileDescriptor peer(accept4(listening.Get(), nullptr, nullptr, SOCK_CLOEXEC));
        REQUIRE(peer);
        accepted.push_back(std::chrono::steady_clock::now());
        REQUIRE(setsockopt(peer.Get(), SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout)) == 0);
        RawExpect(peer.Get(), CONTAINER_HEADER);
        RawSend(peer.Get(), { 'H', 'T', 'T', 'P' });
        CHECK(PeerClosed(peer.Get()));
    }
    CHECK(accepted[1] - accepted[0] >= std::chrono::milliseconds(150));
    CHECK(client.ConnectedCount() == 0);
}


TEST_CASE("TCP listener reassembles split payloads and closes empty ones", "[tcp][network]")
{
    TcpPeer server;
    NetworkTransportTCP listener(Listen(0), server.Handlers());
    listener.Start();

    nst::network::FileDescriptor raw = RawHandshake(listener.Bound().at(0).endpoint.port);
    REQUIRE(server.WaitConnected(1));
    const Bytes first{ 1, 2, 3, 4, 5, 6, 7, 8 };
    const Bytes record = Record(first);
    RawSend(raw.Get(), { record.begin(), record.begin() + 2 });
    RawSend(raw.Get(), { record.begin() + 2, record.begin() + 12 });
    RawSend(raw.Get(), { record.begin() + 12, record.end() });
    Bytes combined = Record({ 9 }, 20);
    const Bytes second = Record({ 10, 11 }, 21);
    combined.insert(combined.end(), second.begin(), second.end());
    RawSend(raw.Get(), combined);

    CheckPayload(server.WaitPayload(0), first);
    CheckPayload(server.WaitPayload(1), { 9 }, 20);
    CheckPayload(server.WaitPayload(2), { 10, 11 }, 21);

    RawSend(raw.Get(), Record({}));
    CHECK(PeerClosed(raw.Get()));
    CHECK(server.WaitDisconnected(1));
    CHECK(server.WaitForLog("empty payload"));
    CHECK(server.PayloadCount() == 3);
}


TEST_CASE("TCP rejects truncated headers and payload records", "[tcp][network]")
{
    const int boundary = GENERATE(0, 1, 2);
    TcpPeer server;
    NetworkTransportTCP listener(Listen(0), server.Handlers());
    listener.Start();
    const uint16_t port = listener.Bound().at(0).endpoint.port;

    // Leave either the connection header, record header, or payload body incomplete.
    auto raw = boundary == 0 ? RawConnect(port) : RawHandshake(port);
    if(boundary == 0)
        RawExpect(raw.Get(), CONTAINER_HEADER);
    else
        REQUIRE(server.WaitConnected(1));
    Bytes truncated = boundary == 0 ? CONTAINER_HEADER : Record({ 1, 2, 3 });
    truncated.resize(boundary == 2 ? truncated.size() - 1 : 2);
    RawSend(raw.Get(), truncated);
    REQUIRE(shutdown(raw.Get(), SHUT_WR) == 0);
    REQUIRE(PeerClosed(raw.Get()));
    CHECK(server.WaitForLog(boundary == 0 ? "closed before sending" : "incomplete payload"));
}


TEST_CASE("TCP discards truncated payload records when a peer resets", "[tcp][network]")
{
    const bool partial_body = GENERATE(false, true);
    TcpPeer server;
    NetworkTransportTCP listener(Listen(0), server.Handlers());
    listener.Start();
    auto raw = RawHandshake(listener.Bound().at(0).endpoint.port);
    REQUIRE(server.WaitConnected(1));

    // Abort after either a partial payload header or a partial payload body.
    Bytes truncated = Record({ 1, 2, 3 });
    truncated.resize(partial_body ? truncated.size() - 1 : 2);
    RawSend(raw.Get(), truncated);
    const linger reset{ 1, 0 };
    REQUIRE(setsockopt(raw.Get(), SOL_SOCKET, SO_LINGER, &reset, sizeof(reset)) == 0);
    raw = nst::network::FileDescriptor();
    REQUIRE(server.WaitDisconnected(1));
    CHECK(server.PayloadCount() == 0);
}


TEST_CASE("TCP listener skips repeated container headers and rejects a close inside a record", "[tcp][network]")
{
    TcpPeer server;
    NetworkTransportTCP listener(Listen(0), server.Handlers());
    listener.Start();

    nst::network::FileDescriptor raw = RawHandshake(listener.Bound().at(0).endpoint.port);
    REQUIRE(server.WaitConnected(1));
    Bytes records = Record({ 1 });
    records.insert(records.end(), { 'T', 'E', 'L', nst::CONTAINER_VERSION });
    const Bytes second = Record({ 2 });
    records.insert(records.end(), second.begin(), second.end());
    RawSend(raw.Get(), records);
    CheckPayload(server.WaitPayload(0), { 1 });
    CheckPayload(server.WaitPayload(1), { 2 });

    const Bytes partial = Record({ 3, 4 });
    RawSend(raw.Get(), { partial.begin(), partial.end() - 1 });
    raw = nst::network::FileDescriptor();
    CHECK(server.WaitDisconnected(1));
    CHECK(server.WaitForLog("peer closed with an incomplete payload"));
    CHECK(server.PayloadCount() == 2);
}


TEST_CASE("TCP transports connect regardless of startup order", "[tcp][network]")
{
    const auto reservation = nst::test::ReserveLoopbackPort();
    const uint16_t port = reservation.port;
    TcpPeer client;
    NetworkTransportTCP connector(Connect(port), client.Handlers());
    connector.Start();

    const Bytes payload{ 0x42 };
    CHECK_THROWS_MATCHES(SendPayload(connector, payload), std::system_error, ErrorCode(ENOTCONN));
    REQUIRE(client.WaitForLog("connect failed"));

    TcpPeer server;
    NetworkTransportTCP listener(Listen(port), server.Handlers());
    listener.Start();
    REQUIRE(client.WaitConnected(1));
    REQUIRE(server.WaitConnected(1));
    REQUIRE(SendPayload(connector, payload));
    CheckPayload(server.WaitPayload(0), payload);
}


TEST_CASE("TCP connect role reconnects after the listener restarts", "[tcp][network]")
{
    const auto reservation = nst::test::ReserveLoopbackPort();
    const uint16_t port = reservation.port;
    auto server = std::make_unique<TcpPeer>();
    auto listener = std::make_unique<NetworkTransportTCP>(Listen(port), server->Handlers());
    listener->Start();

    TcpPeer client;
    NetworkTransportTCP connector(Connect(port), client.Handlers());
    connector.Start();
    REQUIRE(client.WaitConnected(1));
    REQUIRE(server->WaitConnected(1));

    // The listener closes its peers first, leaving TIME_WAIT on its port.
    listener.reset();
    REQUIRE(client.WaitDisconnected(1));

    server = std::make_unique<TcpPeer>();
    listener = std::make_unique<NetworkTransportTCP>(Listen(port), server->Handlers());
    listener->Start();
    REQUIRE(client.WaitConnected(2));
    REQUIRE(server->WaitConnected(1));

    const Bytes request{ 0x10 };
    REQUIRE(SendPayload(connector, request));
    const auto received = server->WaitPayload(0);
    CheckPayload(received, request);
    const Bytes reply{ 0x20 };
    const NetworkPeer peer = PeerOf(received->connection);
    REQUIRE(SendPayload(*listener, reply, &peer));
    CheckPayload(client.WaitPayload(0), reply);
}


TEST_CASE("TCP connect role resets its backoff after connecting", "[tcp][network]")
{
    const auto reservation = nst::test::ReserveLoopbackPort();
    const uint16_t port = reservation.port;
    TcpPeer client;
    NetworkTransportTCP connector(Connect(port), client.Handlers());
    connector.Start();
    REQUIRE(client.WaitForLog("retrying in 40 ms"));

    auto listener = std::make_unique<NetworkTransportTCP>(Listen(port), NetworkHandlers{});
    listener->Start();
    REQUIRE(client.WaitConnected(1));
    const size_t logged = client.LogSize();
    listener.reset();
    REQUIRE(client.WaitDisconnected(1));
    const auto retry = client.WaitForLog("connect failed", logged);
    REQUIRE(retry);
    // The backoff fell from 40 ms to 10 ms; a reconnect that slipped into the closing listener's
    // backlog fails its handshake and may double it once.
    CHECK_THAT(*retry, !Catch::Matchers::ContainsSubstring("retrying in 40 ms"));
}


TEST_CASE("TCP listener limits or replaces peers when full", "[tcp][network]")
{
    const bool replace = GENERATE(false, true);
    TcpOptions options;
    options.max_clients = 1;
    options.when_full = replace ? TcpWhenFull::REPLACE_OLDEST : TcpWhenFull::REJECT;
    TcpPeer server;
    NetworkTransportTCP listener(Listen(0, options), server.Handlers());
    listener.Start();
    const uint16_t port = listener.Bound().at(0).endpoint.port;

    // A silent peer stands in for a half-open connection from a crashed initiator.
    nst::network::FileDescriptor stale = RawHandshake(port);
    REQUIRE(server.WaitConnected(1));

    if(replace)
    {
        TcpPeer client;
        NetworkTransportTCP connector(Connect(port), client.Handlers());
        connector.Start();
        REQUIRE(client.WaitConnected(1));
        CHECK(PeerClosed(stale.Get()));
        REQUIRE(server.WaitConnected(2));
        REQUIRE(SendPayload(connector, Bytes{ 0x33 }));
        const auto received = server.WaitPayload(0);
        REQUIRE(received);
        CHECK(received->connection == server.Connected(1));
    }
    else
    {
        // A raw peer avoids racing its header write against the rejection close.
        const auto rejected = RawConnect(port);
        REQUIRE(PeerClosed(rejected.Get()));
        CHECK(server.ConnectedCount() == 1);
        RawSend(stale.Get(), Record({ 0x44 }));
        const auto received = server.WaitPayload(0);
        CheckPayload(received, { 0x44 });
        CHECK(received->connection == server.Connected(0));
    }
}


TEST_CASE("TCP listener sends to every connected peer", "[tcp][network]")
{
    TcpPeer server;
    NetworkTransportTCP listener(Listen(0), server.Handlers());
    listener.Start();
    const uint16_t port = listener.Bound().at(0).endpoint.port;

    CHECK_THROWS_AS(SendPayload(listener, Bytes{ 0x76 }), std::system_error);
    nst::network::FileDescriptor first = RawHandshake(port);
    nst::network::FileDescriptor second = RawHandshake(port);
    REQUIRE(server.WaitConnected(2));
    // A peer still in its handshake does not receive dispatches.
    nst::network::FileDescriptor pending = RawConnect(port);
    RawExpect(pending.Get(), CONTAINER_HEADER);

    const Bytes payload{ 0x77, 0x78 };
    REQUIRE(SendPayload(listener, payload));
    for(const int socket_fd : { first.Get(), second.Get() })
        RawExpect(socket_fd, Record(payload));

    RawSend(pending.Get(), CONTAINER_HEADER);
    REQUIRE(server.WaitConnected(3));
    const Bytes later{ 0x79 };
    REQUIRE(SendPayload(listener, later));
    RawExpect(pending.Get(), Record(later));
}


TEST_CASE("TCP URI options reach connected and accepted sockets", "[tcp][network]")
{
    const TcpEndpoint listen_endpoint = Parse("tcp://127.0.0.1:1?listen&nodelay=0&keepalive_idle_s=7&keepalive_interval_s=3&keepalive_count=4&user_timeout_ms=1234");
    NetworkTransportTCP listener(Listen(0, listen_endpoint.options), {});
    listener.Start();
    const uint16_t port = listener.Bound().at(0).endpoint.port;

    TcpOptions connect_options = Parse("tcp://127.0.0.1:1?keepalive=0&user_timeout_ms=4321").options;
    connect_options.reconnect_min = std::chrono::milliseconds(10);
    TcpPeer client;
    NetworkTransportTCP connector(Connect(port, connect_options), client.Handlers());
    connector.Start();
    REQUIRE(client.WaitConnected(1));

    // The listener may still be accepting; poll the process's sockets until it has.
    std::vector<int> accepted;
    const auto deadline = std::chrono::steady_clock::now() + EVENT_TIMEOUT;
    while((accepted = ConnectedSockets(port, true)).size() != 1 && std::chrono::steady_clock::now() < deadline)
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    REQUIRE(accepted.size() == 1);
    CHECK(SocketOption(accepted[0], IPPROTO_TCP, TCP_NODELAY) == 0);
    CHECK(SocketOption(accepted[0], SOL_SOCKET, SO_KEEPALIVE) != 0);
    CHECK(SocketOption(accepted[0], IPPROTO_TCP, TCP_KEEPIDLE) == 7);
    CHECK(SocketOption(accepted[0], IPPROTO_TCP, TCP_KEEPINTVL) == 3);
    CHECK(SocketOption(accepted[0], IPPROTO_TCP, TCP_KEEPCNT) == 4);
    CHECK(SocketOption(accepted[0], IPPROTO_TCP, TCP_USER_TIMEOUT) == 1234);

    const std::vector<int> connected = ConnectedSockets(port, false);
    REQUIRE(connected.size() == 1);
    CHECK(SocketOption(connected[0], IPPROTO_TCP, TCP_NODELAY) != 0);
    CHECK(SocketOption(connected[0], SOL_SOCKET, SO_KEEPALIVE) == 0);
    CHECK(SocketOption(connected[0], IPPROTO_TCP, TCP_USER_TIMEOUT) == 4321);
}
