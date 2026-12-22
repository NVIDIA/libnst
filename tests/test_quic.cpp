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
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <future>
#include <iterator>
#include <mutex>
#include <netinet/in.h>
#include <optional>
#include <poll.h>
#include <stdexcept>
#include <string>
#include <string_view>
#include <sys/socket.h>
#include <sys/wait.h>
#include <system_error>
#include <thread>
#include <unistd.h>
#include <v1/actuation_generated.h>
#include <vector>
#include "network_transport_quic.h"
#include "nst_api.h"
#include "nst_defs.h"
#include "nst_gateway.h"
#include "output.h"
#include "private/device_urn.h"
#include "private/nst.h"
#include "private/protocol.h"
#include "socket.h"
#include "support/quic_test_probe.h"
#include "support/tcp_port.h"
#include "uri.h"


using nst::ConfigKey;
using nst::DispatchFailurePolicy;
using nst::NetworkHandlers;
using nst::NetworkPeer;
using nst::NetworkTransport;
using nst::NetworkTransportQUIC;
using nst::Nst;
using nst::QuicTlsConfig;

static constexpr auto EVENT_TIMEOUT = std::chrono::seconds(5);


static nst::QuicEndpoint Parse(std::string_view text)
{
    const nst::network::UriParseResult parsed = nst::network::parse_uri(text);
    if(!parsed)
        throw std::invalid_argument(parsed.message);
    return nst::parse_quic_endpoint(parsed.uri);
}


static void run_openssl(const std::vector<std::string> &arguments)
{
    std::vector<std::string> owned = arguments;
    std::vector<char *> argv;
    argv.push_back(const_cast<char *>("openssl"));
    for(std::string &argument : owned)
        argv.push_back(argument.data());
    argv.push_back(nullptr);

    const pid_t process = fork();
    if(process < 0)
        throw std::runtime_error("fork failed");
    if(process == 0)
    {
        execvp(argv[0], argv.data());
        _exit(127);
    }

    int status = 0;
    while(waitpid(process, &status, 0) < 0)
    {
        if(errno != EINTR)
            throw std::runtime_error("waitpid failed");
    }
    if(!WIFEXITED(status) || WEXITSTATUS(status) != 0)
        throw std::runtime_error("openssl command failed");
}


struct TestCertificates
{
    std::filesystem::path directory;
    std::filesystem::path ca_certificate;
    std::filesystem::path server_certificate;
    std::filesystem::path server_key;

    TestCertificates() = default;
    TestCertificates(const TestCertificates &) = delete;
    TestCertificates &operator=(const TestCertificates &) = delete;
    TestCertificates(TestCertificates &&other) noexcept
        : directory(std::move(other.directory))
        , ca_certificate(std::move(other.ca_certificate))
        , server_certificate(std::move(other.server_certificate))
        , server_key(std::move(other.server_key))
    {
        other.directory.clear();
    }
    TestCertificates &operator=(TestCertificates &&) = delete;

    ~TestCertificates()
    {
        if(directory.empty())
            return;
        std::error_code error;
        std::filesystem::remove_all(directory, error);
    }
};


static TestCertificates GenerateCertificates()
{
    const std::string pattern = "/tmp/nst-quic-XXXXXX";
    std::vector<char> directory_template(pattern.begin(), pattern.end());
    directory_template.push_back('\0');
    char *directory = mkdtemp(directory_template.data());
    if(directory == nullptr)
        throw std::runtime_error("mkdtemp failed");

    TestCertificates files;
    files.directory = directory;
    files.ca_certificate = files.directory / "ca.pem";
    files.server_certificate = files.directory / "server.pem";
    files.server_key = files.directory / "server.key";
    const std::filesystem::path ca_key = files.directory / "ca.key";
    const std::filesystem::path server_request = files.directory / "server.csr";

    const std::filesystem::path san = files.directory / "san.cnf";
    {
        std::ofstream out(san);
        if(!out)
            throw std::runtime_error("failed to write the SAN extension file");
        out << "subjectAltName=DNS:localhost,IP:127.0.0.1\n";
    }
    run_openssl({ "req", "-x509", "-newkey", "rsa:2048", "-nodes", "-keyout", ca_key.string(), "-out", files.ca_certificate.string(), "-subj", "/CN=Nst Test CA", "-days", "1" });
    run_openssl({ "req", "-new", "-newkey", "rsa:2048", "-nodes", "-keyout", files.server_key.string(), "-out", server_request.string(), "-subj", "/CN=localhost" });
    run_openssl({ "x509", "-req", "-in", server_request.string(), "-CA", files.ca_certificate.string(), "-CAkey", ca_key.string(), "-CAcreateserial", "-out", files.server_certificate.string(),
        "-days", "1", "-extfile", san.string() });
    return files;
}


static nst::QuicEndpoint LoopbackListener()
{
    nst::QuicEndpoint endpoint;
    endpoint.role = nst::network::Role::LISTEN;
    endpoint.endpoint.host = "127.0.0.1";
    endpoint.endpoint.port = 0;
    return endpoint;
}


static nst::QuicEndpoint LoopbackClient(uint16_t port)
{
    nst::QuicEndpoint endpoint;
    endpoint.endpoint.host = "127.0.0.1";
    endpoint.endpoint.port = port;
    return endpoint;
}


static uint16_t BoundPort(const NetworkTransportQUIC &transport)
{
    const std::vector<nst::network::BoundAddress> bound = transport.Bound();
    if(bound.empty())
        throw std::runtime_error("QUIC listener has no bound address");
    return bound.front().endpoint.port;
}


// Pick a free UDP port. The socket is closed before the caller binds, so this
// only narrows the race with another process.
static uint16_t EphemeralUdpPort()
{
    nst::network::FileDescriptor socket_fd(socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0));
    if(!socket_fd)
        throw std::runtime_error("udp socket failed");
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if(bind(socket_fd.Get(), reinterpret_cast<const sockaddr *>(&address), sizeof(address)) != 0)
        throw std::runtime_error("udp bind failed");
    socklen_t length = sizeof(address);
    if(getsockname(socket_fd.Get(), reinterpret_cast<sockaddr *>(&address), &length) != 0)
        throw std::runtime_error("getsockname failed");
    return ntohs(address.sin_port);
}


// One payload delivered through NetworkHandlers::receive.
struct ReceivedPayload
{
    uint32_t iana_id = 0;
    uint32_t payload_type_id = 0;
    std::vector<uint8_t> data;
    uint64_t connection = 0;
};


class DatagramRecorder
{
public:
    NetworkHandlers Handlers()
    {
        NetworkHandlers handlers;
        handlers.receive = [this](const NetworkPeer &peer, uint32_t iana_id, uint32_t payload_type_id, const uint8_t *data, uint16_t size)
        {
            std::scoped_lock lock(_mutex);
            _payloads.push_back(ReceivedPayload{ iana_id, payload_type_id, std::vector<uint8_t>(data, data + size), peer.connection });
            _condition.notify_all();
        };
        handlers.connection = [this](const NetworkPeer &, bool connected)
        {
            std::scoped_lock lock(_mutex);
            if(connected)
                ++_connected;
            else
                ++_disconnected;
            _condition.notify_all();
        };
        handlers.log = [this](const std::string &message)
        {
            std::scoped_lock lock(_mutex);
            _logs.push_back(message);
            _condition.notify_all();
        };
        return handlers;
    }

    bool WaitLog(std::string_view text)
    {
        std::unique_lock lock(_mutex);
        return _condition.wait_for(lock, EVENT_TIMEOUT,
            [this, text] { return std::any_of(_logs.begin(), _logs.end(), [text](const std::string &log) { return log.find(text) != std::string::npos; }); });
    }

    bool Connected()
    {
        std::scoped_lock lock(_mutex);
        return _connected > 0;
    }

    bool WaitConnected()
    {
        std::unique_lock lock(_mutex);
        return _condition.wait_for(lock, EVENT_TIMEOUT, [this] { return _connected > 0; });
    }

    bool WaitDisconnected()
    {
        std::unique_lock lock(_mutex);
        return _condition.wait_for(lock, EVENT_TIMEOUT, [this] { return _disconnected > 0; });
    }

    bool WaitPayload()
    {
        std::unique_lock lock(_mutex);
        return _condition.wait_for(lock, EVENT_TIMEOUT, [this] { return !_payloads.empty(); });
    }

    bool WaitPayloadType(uint32_t payload_type_id, std::chrono::milliseconds timeout = EVENT_TIMEOUT)
    {
        std::unique_lock lock(_mutex);
        return _condition.wait_for(lock, timeout,
            [this, payload_type_id] { return std::any_of(_payloads.begin(), _payloads.end(), [payload_type_id](const ReceivedPayload &p) { return p.payload_type_id == payload_type_id; }); });
    }

    bool WaitCount(size_t count, std::chrono::milliseconds timeout = EVENT_TIMEOUT)
    {
        std::unique_lock lock(_mutex);
        return _condition.wait_for(lock, timeout, [this, count] { return _payloads.size() >= count; });
    }

    size_t Count()
    {
        std::scoped_lock lock(_mutex);
        return _payloads.size();
    }

    bool Disconnected()
    {
        std::scoped_lock lock(_mutex);
        return _disconnected > 0;
    }

    std::vector<ReceivedPayload> All()
    {
        std::scoped_lock lock(_mutex);
        return _payloads;
    }

    ReceivedPayload First()
    {
        std::scoped_lock lock(_mutex);
        return _payloads.at(0);
    }

    ReceivedPayload OfType(uint32_t payload_type_id)
    {
        std::scoped_lock lock(_mutex);
        for(const ReceivedPayload &payload : _payloads)
        {
            if(payload.payload_type_id == payload_type_id)
                return payload;
        }
        throw std::runtime_error("no payload of the requested type was received");
    }

private:
    std::mutex _mutex;
    std::condition_variable _condition;
    std::vector<ReceivedPayload> _payloads;
    std::vector<std::string> _logs;
    size_t _connected = 0;
    size_t _disconnected = 0;
};


static QuicTlsConfig ServerTls(const TestCertificates &certificates)
{
    QuicTlsConfig tls;
    tls.certificate_path = certificates.server_certificate.string();
    tls.private_key_path = certificates.server_key.string();
    return tls;
}


static QuicTlsConfig ClientTls(const TestCertificates &certificates)
{
    QuicTlsConfig tls;
    tls.ca_path = certificates.ca_certificate.string();
    tls.server_name = "localhost";
    return tls;
}


static std::string QuicUrl(const std::string &host, uint16_t port, nst::network::Role role, const QuicTlsConfig &tls = {})
{
    std::vector<std::string> options;
    if(role == nst::network::Role::LISTEN)
        options.emplace_back("listen");
    if(!tls.ca_path.empty())
        options.push_back("ca=" + nst::network::percent_encode(tls.ca_path));
    if(!tls.certificate_path.empty())
        options.push_back("cert=" + nst::network::percent_encode(tls.certificate_path));
    if(!tls.private_key_path.empty())
        options.push_back("key=" + nst::network::percent_encode(tls.private_key_path));
    if(!tls.server_name.empty())
        options.push_back("server_name=" + nst::network::percent_encode(tls.server_name));

    std::string url = "quic://" + host + ":" + std::to_string(port);
    for(size_t index = 0; index < options.size(); ++index)
    {
        url += (index == 0 ? '?' : '&');
        url += options[index];
    }
    return url;
}


TEST_CASE("Percent-encoding leaves only ASCII unreserved bytes", "[quic][uri]")
{
    const std::string high(1, static_cast<char>(0xE9));
    CHECK(nst::network::percent_encode("aZ0-._~/ ") == "aZ0-._~%2F%20");
    CHECK(nst::network::percent_encode(high) == "%E9");
}


TEST_CASE("QUIC endpoint parser accepts connect and listen", "[quic][uri]")
{
    const nst::QuicEndpoint connect = Parse("quic://collector.example.com:4433");
    CHECK(connect.role == nst::network::Role::CONNECT);
    CHECK(connect.endpoint.host == "collector.example.com");
    CHECK(connect.endpoint.port == 4433);

    const nst::QuicEndpoint listen = Parse("quic://:9443?listen");
    CHECK(listen.role == nst::network::Role::LISTEN);
    CHECK(listen.endpoint.host.empty());
    CHECK(listen.endpoint.port == 9443);

    const nst::QuicEndpoint tls = Parse("quic://collector.example.com:4433?ca=%2Fetc%2Fca.pem&cert=%2Fetc%2Fcert.pem&key=%2Fetc%2Fkey.pem&server_name=collector");
    CHECK(tls.role == nst::network::Role::CONNECT);
    CHECK(tls.tls.ca_path == "/etc/ca.pem");
    CHECK(tls.tls.certificate_path == "/etc/cert.pem");
    CHECK(tls.tls.private_key_path == "/etc/key.pem");
    CHECK(tls.tls.server_name == "collector");

    const nst::QuicEndpoint listen_tls = Parse("quic://:9443?listen&cert=%2Fc.pem&key=%2Fk.pem");
    CHECK(listen_tls.role == nst::network::Role::LISTEN);
    CHECK(listen_tls.tls.certificate_path == "/c.pem");
    CHECK(listen_tls.tls.private_key_path == "/k.pem");

    CHECK_FALSE(connect.stream);
    CHECK(Parse("quic://:9443?listen&mode=stream").stream);
    CHECK_FALSE(Parse("quic://collector.example.com:4433?mode=datagram").stream);

    CHECK_THROWS_WITH(Parse("quic://:9443"), Catch::Matchers::ContainsSubstring("requires a host"));
    CHECK_THROWS_WITH(Parse("quic://collector.example.com:4433?mode=streams"), Catch::Matchers::ContainsSubstring("expected stream or datagram"));
    CHECK_THROWS_WITH(Parse("quic://collector.example.com:4433?retry=1"), Catch::Matchers::ContainsSubstring("invalid QUIC URI option"));
    CHECK_THROWS_WITH(Parse("quic://collector.example.com:4433?listen=1"), Catch::Matchers::ContainsSubstring("takes no value"));
    CHECK_THROWS_WITH(Parse("quic://collector.example.com:4433?ca=a&ca=b"), Catch::Matchers::ContainsSubstring("more than once"));
    CHECK_THROWS_WITH(Parse("quic://collector.example.com:4433?ca"), Catch::Matchers::ContainsSubstring("requires a value"));
    CHECK_THROWS_WITH(Parse("quic://collector.example.com:4433?cert=%2"), Catch::Matchers::ContainsSubstring("percent-encoding"));
    CHECK_THROWS_WITH(Parse("quic://collector.example.com:4433?cert=%zz"), Catch::Matchers::ContainsSubstring("percent-encoding"));
    CHECK_THROWS_WITH(Parse("udp://collector.example.com:4433"), Catch::Matchers::ContainsSubstring("scheme must be quic"));
}


TEST_CASE("QUIC dispatch fails until a peer is connected", "[quic][network]")
{
    const auto transport = NetworkTransport::Create("quic://127.0.0.1:9");
    transport->Start();
    const uint8_t byte = 1;
    REQUIRE(transport->AddPayload(32473, 1, &byte, sizeof(byte)));
    REQUIRE_THROWS_AS(transport->DispatchPayloads(), std::system_error);
}


TEST_CASE("QUIC listen requires a certificate pair", "[quic][tls]")
{
    const auto transport = NetworkTransport::Create("quic://127.0.0.1:9?listen");
    REQUIRE_THROWS_WITH(transport->Start(), Catch::Matchers::ContainsSubstring("requires a certificate"));

    QuicTlsConfig certificate_only;
    certificate_only.certificate_path = "server.pem";
    REQUIRE_THROWS_WITH(static_cast<NetworkTransportQUIC *>(transport.get())->SetTls(certificate_only), Catch::Matchers::ContainsSubstring("must both be set"));
}


TEST_CASE("QUIC datagrams travel from a client to a listener", "[quic][network]")
{
    const TestCertificates certificates = GenerateCertificates();
    DatagramRecorder recorder;

    auto listener = std::make_unique<NetworkTransportQUIC>(LoopbackListener(), recorder.Handlers());
    listener->SetTls(ServerTls(certificates));
    listener->Start();

    auto client = std::make_unique<NetworkTransportQUIC>(LoopbackClient(BoundPort(*listener)), NetworkHandlers{});
    client->SetTls(ClientTls(certificates));
    client->Start();

    const std::vector<uint8_t> payload{ 1, 7 };
    const auto deadline = std::chrono::steady_clock::now() + EVENT_TIMEOUT;
    bool sent = false;
    while(std::chrono::steady_clock::now() < deadline)
    {
        REQUIRE(client->AddPayload(32473, 5, payload.data(), static_cast<uint16_t>(payload.size())));
        try
        {
            client->DispatchPayloads();
            sent = true;
            break;
        }
        catch(const std::system_error &)
        {
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
    }
    REQUIRE(sent);
    REQUIRE(recorder.WaitPayload());
    const ReceivedPayload received = recorder.First();
    CHECK(received.iana_id == 32473);
    CHECK(received.payload_type_id == 5);
    CHECK(received.data == payload);

    client->Stop();
    client->Join();
    client.reset();
    listener->Stop();
    listener->Join();
}


TEST_CASE("QUIC stream mode carries containers both ways on one stream", "[quic][network][stream]")
{
    const TestCertificates certificates = GenerateCertificates();
    DatagramRecorder server;
    DatagramRecorder client_side;

    nst::QuicEndpoint listen = LoopbackListener();
    listen.stream = true;
    auto listener = std::make_unique<NetworkTransportQUIC>(listen, server.Handlers());
    listener->SetTls(ServerTls(certificates));
    listener->Start();

    nst::QuicEndpoint connect = LoopbackClient(BoundPort(*listener));
    connect.stream = true;
    auto client = std::make_unique<NetworkTransportQUIC>(connect, client_side.Handlers());
    client->SetTls(ClientTls(certificates));
    // No datagram limit applies to a stream
    client->SetPacketSize(200000);
    client->Start();
    REQUIRE(client_side.WaitConnected());

    const std::vector<uint8_t> small{ 1, 7 };
    const std::vector<uint8_t> large(60000, 0xab);
    REQUIRE(client->AddPayload(32473, 1, small.data(), static_cast<uint16_t>(small.size())));
    REQUIRE(client->AddPayload(32473, 2, large.data(), static_cast<uint16_t>(large.size())));
    REQUIRE(client->DispatchPayloads());
    REQUIRE(client->AddPayload(32473, 3, small.data(), static_cast<uint16_t>(small.size())));
    REQUIRE(client->DispatchPayloads());
    REQUIRE(server.WaitCount(3));
    const std::vector<ReceivedPayload> received = server.All();
    REQUIRE(received.size() == 3);
    CHECK(received[0].payload_type_id == 1);
    CHECK(received[0].data == small);
    CHECK(received[1].payload_type_id == 2);
    CHECK(received[1].data == large);
    CHECK(received[2].payload_type_id == 3);

    // The listener replies on the sender's stream
    NetworkPeer peer;
    peer.connection = received[0].connection;
    REQUIRE(listener->AddPayload(32473, 4, small.data(), static_cast<uint16_t>(small.size())));
    CHECK(listener->DispatchPayloads(&peer));
    REQUIRE(client_side.WaitPayloadType(4));
    CHECK(client_side.OfType(4).data == small);

    client->Stop();
    client->Join();
    client.reset();
    listener->Stop();
    listener->Join();
}


TEST_CASE("QUIC stream sends leave the connect thread asleep", "[quic][network][stream]")
{
    const TestCertificates certificates = GenerateCertificates();
    DatagramRecorder server;
    DatagramRecorder client_side;

    nst::QuicEndpoint listen = LoopbackListener();
    listen.stream = true;
    auto listener = std::make_unique<NetworkTransportQUIC>(listen, server.Handlers());
    listener->SetTls(ServerTls(certificates));
    listener->Start();

    nst::QuicEndpoint connect = LoopbackClient(BoundPort(*listener));
    connect.stream = true;
    auto client = std::make_unique<NetworkTransportQUIC>(connect, client_side.Handlers());
    client->SetTls(ClientTls(certificates));
    client->Start();
    REQUIRE(client_side.WaitConnected());

    // The first send lets the events that follow the handshake pass
    const std::vector<uint8_t> body(600, 0x5a);
    REQUIRE(client->AddPayload(32473, 1, body.data(), static_cast<uint16_t>(body.size())));
    REQUIRE(client->DispatchPayloads());
    REQUIRE(server.WaitCount(1));
    std::this_thread::sleep_for(std::chrono::milliseconds(200));

    // Every send completes in a stream callback once the peer acknowledged it. None of them changes
    // what the connect thread waits for, so none may wake it.
    constexpr size_t SENDS = 50;
    const uint64_t before = QuicTestProbe::WaiterWakeups(*client);
    for(size_t i = 0; i < SENDS; ++i)
    {
        REQUIRE(client->AddPayload(32473, 2, body.data(), static_cast<uint16_t>(body.size())));
        REQUIRE(client->DispatchPayloads());
    }
    REQUIRE(server.WaitCount(1 + SENDS));
    std::this_thread::sleep_for(std::chrono::milliseconds(200));
    CHECK(QuicTestProbe::WaiterWakeups(*client) - before < SENDS / 5);

    // Stopping still wakes the waiters: Join() returns once the connection and its callbacks are gone
    client->Stop();
    client->Join();
    CHECK(QuicTestProbe::WaiterWakeups(*client) > before);
    client.reset();
    listener->Stop();
    listener->Join();
}


TEST_CASE("QUIC datagrams leave the waiters asleep and a closed connection wakes the connect thread", "[quic][network]")
{
    const TestCertificates certificates = GenerateCertificates();
    DatagramRecorder server;
    DatagramRecorder client_side;

    auto listener = std::make_unique<NetworkTransportQUIC>(LoopbackListener(), server.Handlers());
    listener->SetTls(ServerTls(certificates));
    listener->Start();

    auto client = std::make_unique<NetworkTransportQUIC>(LoopbackClient(BoundPort(*listener)), client_side.Handlers());
    client->SetTls(ClientTls(certificates));
    client->Start();

    // A dispatch throws while no connection is ready, and a datagram sent into a closing one is lost
    const std::vector<uint8_t> body(600, 0x5a);
    const auto deliver = [&](uint32_t payload_type_id)
    {
        const auto deadline = std::chrono::steady_clock::now() + EVENT_TIMEOUT;
        while(std::chrono::steady_clock::now() < deadline)
        {
            REQUIRE(client->AddPayload(32473, payload_type_id, body.data(), static_cast<uint16_t>(body.size())));
            try
            {
                client->DispatchPayloads();
            }
            catch(const std::system_error &)
            {
                // Not connected yet
            }
            if(server.WaitPayloadType(payload_type_id, std::chrono::milliseconds(50)))
                return true;
        }
        return false;
    };
    REQUIRE(deliver(1));
    std::this_thread::sleep_for(std::chrono::milliseconds(200));

    // A datagram reports its send states in connection callbacks, and its arrival in one on the peer.
    // None of them changes what a waiter is after, so none may wake one, on either side.
    constexpr size_t SENDS = 50;
    const size_t received = server.All().size();
    const uint64_t client_before = QuicTestProbe::WaiterWakeups(*client);
    const uint64_t listener_before = QuicTestProbe::WaiterWakeups(*listener);
    for(size_t i = 0; i < SENDS; ++i)
    {
        REQUIRE(client->AddPayload(32473, 2, body.data(), static_cast<uint16_t>(body.size())));
        REQUIRE(client->DispatchPayloads());
        REQUIRE(server.WaitCount(received + i + 1));
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(200));
    CHECK(QuicTestProbe::WaiterWakeups(*client) - client_before < SENDS / 5);
    CHECK(QuicTestProbe::WaiterWakeups(*listener) - listener_before < SENDS / 5);

    // The peer closes the connection. The connect thread waits for exactly that: it has to be woken
    // to connect again. Only once the client has seen the close, so that nothing travels on the old
    // connection, a datagram that arrives shows the new one.
    const uint64_t before_close = QuicTestProbe::WaiterWakeups(*client);
    QuicTestProbe::CloseConnections(*listener);
    REQUIRE(client_side.WaitDisconnected());
    CHECK(QuicTestProbe::WaiterWakeups(*client) > before_close);
    REQUIRE(deliver(3));

    client->Stop();
    client->Join();
    client.reset();
    listener->Stop();
    listener->Join();
}


// Bytes that change along a payload and from one payload to the next, so that a send which took
// them from the wrong place, or let go of them too early, does not go unnoticed
static std::vector<uint8_t> PatternedBytes(size_t size, uint8_t seed)
{
    std::vector<uint8_t> bytes(size);
    for(size_t index = 0; index < size; ++index)
        bytes[index] = static_cast<uint8_t>(seed + index * 7 + index / 251);
    return bytes;
}


TEST_CASE("QUIC stream sends carry their bytes unchanged at every size, singly and batched", "[quic][network][stream]")
{
    const TestCertificates certificates = GenerateCertificates();
    DatagramRecorder server;
    DatagramRecorder client_side;

    nst::QuicEndpoint listen = LoopbackListener();
    listen.stream = true;
    auto listener = std::make_unique<NetworkTransportQUIC>(listen, server.Handlers());
    listener->SetTls(ServerTls(certificates));
    listener->SetPacketSize(400000);
    listener->Start();

    nst::QuicEndpoint connect = LoopbackClient(BoundPort(*listener));
    connect.stream = true;
    auto client = std::make_unique<NetworkTransportQUIC>(connect, client_side.Handlers());
    client->SetTls(ClientTls(certificates));
    client->SetPacketSize(400000);
    client->Start();
    REQUIRE(client_side.WaitConnected());

    // From one byte to the largest payload, around the sizes where a copy or an alignment could slip
    const std::vector<size_t> sizes{ 1, 2, 3, 7, 8, 9, 15, 16, 17, 255, 256, 1179, 4096, 60000, 65535 };
    std::vector<std::vector<uint8_t>> payloads;
    for(size_t index = 0; index < sizes.size(); ++index)
        payloads.push_back(PatternedBytes(sizes[index], static_cast<uint8_t>(17 * index + 1)));
    const auto add = [&payloads](NetworkTransport &transport, size_t index, uint32_t first_type)
    { REQUIRE(transport.AddPayload(32473, first_type + static_cast<uint32_t>(index), payloads[index].data(), static_cast<uint16_t>(payloads[index].size()))); };
    const auto check = [&payloads](const std::vector<ReceivedPayload> &received, size_t offset, uint32_t first_type)
    {
        REQUIRE(received.size() >= offset + payloads.size());
        for(size_t index = 0; index < payloads.size(); ++index)
        {
            CAPTURE(first_type, index);
            CHECK(received[offset + index].iana_id == 32473);
            CHECK(received[offset + index].payload_type_id == first_type + index);
            CHECK(received[offset + index].data == payloads[index]);
        }
    };

    // Each payload in a send of its own, then all of them in one send
    for(size_t index = 0; index < payloads.size(); ++index)
    {
        add(*client, index, 100);
        REQUIRE(client->DispatchPayloads());
    }
    for(size_t index = 0; index < payloads.size(); ++index)
        add(*client, index, 200);
    REQUIRE(client->DispatchPayloads());
    REQUIRE(server.WaitCount(2 * payloads.size()));
    std::vector<ReceivedPayload> received = server.All();
    check(received, 0, 100);
    check(received, payloads.size(), 200);

    // The accepting side sends the same way, to the peer it names
    NetworkPeer peer;
    peer.connection = received[0].connection;
    for(size_t index = 0; index < payloads.size(); ++index)
        add(*listener, index, 300);
    REQUIRE(listener->DispatchPayloads(&peer));
    REQUIRE(client_side.WaitCount(payloads.size()));
    check(client_side.All(), 0, 300);

    // A send is freed when MsQuic completes it, on one of its threads, and only then gives back its
    // part of the connection's 4 MiB send queue. More than the queue holds goes through in sends
    // that follow one another only if every completed one was released.
    const std::vector<uint8_t> block = PatternedBytes(60000, 0x3c);
    constexpr size_t BLOCKS = 100;
    for(size_t index = 0; index < BLOCKS; ++index)
    {
        REQUIRE(client->AddPayload(32473, 400, block.data(), static_cast<uint16_t>(block.size())));
        REQUIRE(client->DispatchPayloads());
        if(index % 10 == 9)
            REQUIRE(server.WaitCount(2 * payloads.size() + index + 1));
    }
    received = server.All();
    REQUIRE(received.size() == 2 * payloads.size() + BLOCKS);
    for(size_t index = 2 * payloads.size(); index < received.size(); ++index)
    {
        CAPTURE(index);
        REQUIRE(received[index].payload_type_id == 400);
        REQUIRE(received[index].data == block);
    }

    client->Stop();
    client->Join();
    client.reset();
    listener->Stop();
    listener->Join();
}


TEST_CASE("QUIC datagram sends carry their bytes unchanged", "[quic][network]")
{
    const TestCertificates certificates = GenerateCertificates();
    DatagramRecorder server;
    DatagramRecorder client_side;

    auto listener = std::make_unique<NetworkTransportQUIC>(LoopbackListener(), server.Handlers());
    listener->SetTls(ServerTls(certificates));
    listener->Start();

    auto client = std::make_unique<NetworkTransportQUIC>(LoopbackClient(BoundPort(*listener)), client_side.Handlers());
    client->SetTls(ClientTls(certificates));
    client->Start();
    REQUIRE(client_side.WaitConnected());

    // One payload per datagram, then three in one datagram
    const std::vector<size_t> sizes{ 1, 2, 17, 600, 1000 };
    std::vector<std::vector<uint8_t>> payloads;
    for(size_t index = 0; index < sizes.size(); ++index)
        payloads.push_back(PatternedBytes(sizes[index], static_cast<uint8_t>(29 * index + 3)));
    for(size_t index = 0; index < payloads.size(); ++index)
    {
        REQUIRE(client->AddPayload(32473, 100 + static_cast<uint32_t>(index), payloads[index].data(), static_cast<uint16_t>(payloads[index].size())));
        REQUIRE(client->DispatchPayloads());
        REQUIRE(server.WaitCount(index + 1));
    }
    for(size_t index = 0; index < 3; ++index)
        REQUIRE(client->AddPayload(32473, 200 + static_cast<uint32_t>(index), payloads[index].data(), static_cast<uint16_t>(payloads[index].size())));
    REQUIRE(client->DispatchPayloads());
    REQUIRE(server.WaitCount(payloads.size() + 3));

    const std::vector<ReceivedPayload> received = server.All();
    REQUIRE(received.size() == payloads.size() + 3);
    for(size_t index = 0; index < received.size(); ++index)
    {
        CAPTURE(index);
        const size_t payload = index < payloads.size() ? index : index - payloads.size();
        CHECK(received[index].payload_type_id == (index < payloads.size() ? 100 : 200) + payload);
        CHECK(received[index].data == payloads[payload]);
    }

    client->Stop();
    client->Join();
    client.reset();
    listener->Stop();
    listener->Join();
}


// Forwards datagrams between one client and a fixed server on loopback. Frozen, it holds them back in
// both directions: what the client sends is neither received nor acknowledged, and no MsQuic thread
// waits on anything. Unfrozen, it first forwards what it held, in order, so that nothing needs to be
// retransmitted. Without acknowledgements the client keeps no more than its congestion window in
// flight, so little is held. The socket buffers are large and each wakeup drains every waiting
// datagram, so that a burst is not lost when the relay thread runs late, as it does under valgrind.
class UdpRelay
{
public:
    explicit UdpRelay(uint16_t server_port)
    {
        _server.sin_family = AF_INET;
        _server.sin_port = htons(server_port);
        _server.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        sockaddr_in address{};
        address.sin_family = AF_INET;
        address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        socklen_t length = sizeof(address);
        if(_socket < 0 || bind(_socket, AsSockaddr(&address), sizeof(address)) != 0 || getsockname(_socket, AsSockaddr(&address), &length) != 0)
        {
            if(_socket >= 0)
                close(_socket);
            throw std::runtime_error("UDP relay socket");
        }
        _port = ntohs(address.sin_port);
        // The kernel caps these at its maximum; a smaller buffer only costs retransmissions
        constexpr int BUFFER_SIZE = 16 * 1024 * 1024;
        static_cast<void>(setsockopt(_socket, SOL_SOCKET, SO_RCVBUF, &BUFFER_SIZE, sizeof(BUFFER_SIZE)));
        static_cast<void>(setsockopt(_socket, SOL_SOCKET, SO_SNDBUF, &BUFFER_SIZE, sizeof(BUFFER_SIZE)));
        _thread = std::thread([this] { Run(); });
    }

    UdpRelay(const UdpRelay &) = delete;
    UdpRelay &operator=(const UdpRelay &) = delete;
    UdpRelay(UdpRelay &&) = delete;
    UdpRelay &operator=(UdpRelay &&) = delete;

    ~UdpRelay()
    {
        _stop = true;
        _thread.join();
        close(_socket);
    }

    uint16_t Port() const
    {
        return _port;
    }

    void Freeze(bool frozen)
    {
        _frozen = frozen;
    }

private:
    static sockaddr *AsSockaddr(sockaddr_in *address)
    {
        return static_cast<sockaddr *>(static_cast<void *>(address));
    }

    struct Held
    {
        std::vector<uint8_t> bytes;
        bool to_server = false;
    };

    void Forward(const uint8_t *data, size_t size, bool to_server)
    {
        sockaddr_in &to = to_server ? _server : _client;
        static_cast<void>(sendto(_socket, data, size, 0, AsSockaddr(&to), sizeof(to)));
    }

    void Run()
    {
        // Bounded, so that a steady stream does not keep an unfreeze or a stop waiting
        constexpr size_t MAXIMUM_DRAINED = 1024;
        std::array<uint8_t, 65536> buffer{};
        while(!_stop)
        {
            // Read once, so that a datagram received after an unfreeze is not forwarded before the held ones
            const bool frozen = _frozen;
            if(!frozen)
            {
                for(const Held &datagram : _held)
                    Forward(datagram.bytes.data(), datagram.bytes.size(), datagram.to_server);
                _held.clear();
            }
            if(pollfd descriptor{ _socket, POLLIN, 0 }; poll(&descriptor, 1, 10) <= 0)
                continue;
            for(size_t drained = 0; drained < MAXIMUM_DRAINED; ++drained)
            {
                sockaddr_in from{};
                socklen_t length = sizeof(from);
                const ssize_t received = recvfrom(_socket, buffer.data(), buffer.size(), MSG_DONTWAIT, AsSockaddr(&from), &length);
                if(received < 0)
                    break;
                Relay(buffer.data(), static_cast<size_t>(received), from, frozen);
            }
        }
    }

    void Relay(const uint8_t *data, size_t size, const sockaddr_in &from, bool frozen)
    {
        constexpr size_t MAXIMUM_HELD = 4096;
        const bool to_server = from.sin_port != _server.sin_port;
        if(to_server)
        {
            _client = from;
            _clientKnown = true;
        }
        else if(!_clientKnown)
            return;
        if(!frozen)
            Forward(data, size, to_server);
        else if(_held.size() < MAXIMUM_HELD)
            _held.push_back(Held{ std::vector<uint8_t>(data, data + size), to_server });
    }

    int _socket = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    sockaddr_in _server{};
    uint16_t _port = 0;
    std::atomic<bool> _stop = false;
    std::atomic<bool> _frozen = false;
    // Only the relay thread touches these
    std::vector<Held> _held;
    sockaddr_in _client{};
    bool _clientKnown = false;
    std::thread _thread;
};


TEST_CASE("QUIC stream refuses a send its queue cannot hold and stops with sends pending", "[quic][network][stream]")
{
    // The client reaches the listener through a relay that is frozen once the connection is up, so
    // that nothing the client sends is acknowledged and its sends stay queued. Holding the data back
    // in a callback of the listener instead would block an MsQuic thread, which the client's
    // connection may share.
    const TestCertificates certificates = GenerateCertificates();
    DatagramRecorder server;
    DatagramRecorder client_side;

    nst::QuicEndpoint listen = LoopbackListener();
    listen.stream = true;
    auto listener = std::make_unique<NetworkTransportQUIC>(listen, server.Handlers());
    listener->SetTls(ServerTls(certificates));
    listener->Start();
    UdpRelay relay(BoundPort(*listener));

    nst::QuicEndpoint connect = LoopbackClient(relay.Port());
    connect.stream = true;
    auto client = std::make_unique<NetworkTransportQUIC>(connect, client_side.Handlers());
    client->SetTls(ClientTls(certificates));
    // No datagram limit applies to a stream
    client->SetPacketSize(200000);
    client->Start();
    REQUIRE(client_side.WaitConnected());
    relay.Freeze(true);

    // Sends are accepted until the 4 MiB queue is full. The one that does not fit is freed without
    // ever reaching MsQuic, and the dispatch reports it.
    const std::vector<uint8_t> block = PatternedBytes(60000, 0x71);
    constexpr size_t MAXIMUM_ATTEMPTS = 256;
    size_t accepted = 0;
    bool refused = false;
    while(accepted < MAXIMUM_ATTEMPTS && !refused)
    {
        REQUIRE(client->AddPayload(32473, 1, block.data(), static_cast<uint16_t>(block.size())));
        try
        {
            // Outside an assertion, which would report the exception itself
            const bool sent = client->DispatchPayloads();
            REQUIRE(sent);
            ++accepted;
        }
        catch(const std::system_error &)
        {
            refused = true;
        }
    }
    REQUIRE(refused);
    CHECK(accepted * block.size() >= 4U * 1024U * 1024U - block.size());
    // Next to the queue, at most what was in flight when the relay froze
    CHECK(accepted * block.size() <= 5U * 1024U * 1024U);
    REQUIRE(client_side.WaitLog("QUIC send queue reached 4 MiB"));

    SECTION("the queued sends arrive unchanged and later ones go through")
    {
        // The relay forwards what it held, and the listener acknowledges it
        relay.Freeze(false);
        // 4 MiB through TLS and the relay, which under valgrind takes far longer than one event
        constexpr auto DELIVERY_TIMEOUT = std::chrono::seconds(60);
        const bool delivered = server.WaitCount(accepted, DELIVERY_TIMEOUT);
        INFO("delivered " << server.Count() << " of " << accepted << ", client disconnected: " << client_side.Disconnected());
        REQUIRE(delivered);
        // Queue space is back once the peer acknowledged
        const std::vector<uint8_t> later = PatternedBytes(33, 0x05);
        const auto deadline = std::chrono::steady_clock::now() + EVENT_TIMEOUT;
        bool sent = false;
        while(!sent && std::chrono::steady_clock::now() < deadline)
        {
            REQUIRE(client->AddPayload(32473, 2, later.data(), static_cast<uint16_t>(later.size())));
            try
            {
                sent = client->DispatchPayloads();
            }
            catch(const std::system_error &)
            {
                std::this_thread::sleep_for(std::chrono::milliseconds(10));
            }
        }
        REQUIRE(sent);
        REQUIRE(server.WaitCount(accepted + 1));
        const std::vector<ReceivedPayload> received = server.All();
        // Nothing of the refused send, nor anything else, came in between
        REQUIRE(received.size() == accepted + 1);
        for(size_t index = 0; index < accepted; ++index)
        {
            CAPTURE(index);
            REQUIRE(received[index].payload_type_id == 1);
            REQUIRE(received[index].data == block);
        }
        CHECK(received[accepted].payload_type_id == 2);
        CHECK(received[accepted].data == later);
    }

    SECTION("a stop cancels the queued sends without the peer")
    {
        // MsQuic completes every queued send as canceled, which frees it; Join() waits for that. The
        // relay stays frozen, so the peer acknowledges nothing, not even the close.
        const auto started = std::chrono::steady_clock::now();
        client->Stop();
        client->Join();
        CHECK(std::chrono::steady_clock::now() - started < EVENT_TIMEOUT);
    }

    client->Stop();
    client->Join();
    client.reset();
    listener->Stop();
    listener->Join();
}


TEST_CASE("QUIC listener on all interfaces reports its port and accepts loopback clients", "[quic][network]")
{
    const TestCertificates certificates = GenerateCertificates();
    DatagramRecorder server;
    DatagramRecorder client_side;
    auto listener = std::make_unique<NetworkTransportQUIC>(Parse(QuicUrl("", EphemeralUdpPort(), nst::network::Role::LISTEN, ServerTls(certificates))), server.Handlers());
    listener->Start();
    const std::vector<nst::network::BoundAddress> bound = listener->Bound();
    REQUIRE(bound.size() == 1);
    CHECK(bound.front().endpoint.host.empty());
    CHECK(bound.front().address_family == AF_UNSPEC);

    auto client = std::make_unique<NetworkTransportQUIC>(LoopbackClient(bound.front().endpoint.port), client_side.Handlers());
    client->SetTls(ClientTls(certificates));
    client->Start();
    REQUIRE(client_side.WaitConnected());

    client->Stop();
    client->Join();
    listener->Stop();
    listener->Join();
}


TEST_CASE("QUIC endpoint URL validates TLS material", "[quic][config]")
{
    const nst::NstPtr nst = Nst::Create();

    // A listener without a certificate is rejected when the transport starts.
    REQUIRE_THROWS_WITH(nst->SetConfig(ConfigKey::ENDPOINT_URL, QuicUrl("127.0.0.1", 9, nst::network::Role::LISTEN)), Catch::Matchers::ContainsSubstring("requires a certificate"));

    // A certificate without its matching key is rejected.
    QuicTlsConfig certificate_only;
    certificate_only.certificate_path = "server.pem";
    REQUIRE_THROWS_WITH(nst->SetConfig(ConfigKey::ENDPOINT_URL, QuicUrl("127.0.0.1", 9, nst::network::Role::LISTEN, certificate_only)), Catch::Matchers::ContainsSubstring("must both be set"));

    // A path with reserved characters is percent-encoded and round-trips through the parser.
    QuicTlsConfig client;
    client.ca_path = "/etc/nst/ca.pem";
    client.server_name = "collector";
    const std::string encoded = QuicUrl("127.0.0.1", 4433, nst::network::Role::CONNECT, client);
    CHECK_THAT(encoded, Catch::Matchers::ContainsSubstring("ca=%2Fetc%2Fnst%2Fca.pem"));
    CHECK_THAT(encoded, Catch::Matchers::ContainsSubstring("server_name=collector"));
    CHECK(Parse(encoded).tls.ca_path == "/etc/nst/ca.pem");
}


TEST_CASE("Nst dispatches telemetry over QUIC", "[quic][e2e]")
{
    const TestCertificates certificates = GenerateCertificates();
    DatagramRecorder recorder;
    auto listener = std::make_unique<NetworkTransportQUIC>(LoopbackListener(), recorder.Handlers());
    listener->SetTls(ServerTls(certificates));
    listener->Start();

    const nst::NstPtr nst = Nst::Create();
    nst->SetConfig(ConfigKey::DISPATCH_FAILURE_POLICY, DispatchFailurePolicy::RETAIN_BUFFERED);
    nst->SetConfig(ConfigKey::ENDPOINT_URL, QuicUrl("127.0.0.1", BoundPort(*listener), nst::network::Role::CONNECT, ClientTls(certificates)));
    nst->SetConfig(ConfigKey::TRANSPORT_PACKET_SIZE, 1024ULL);
    REQUIRE(std::get<uint64_t>(nst->GetConfig(ConfigKey::TRANSPORT_PACKET_SIZE)) == 1024);
    nst->SetConfig(ConfigKey::ACTIVE, true);

    nst::Device *device = nst->AddDevice(32473, 1, 1);
    nst::Reading *reading = device->AcquireReading(1, Nst::Precision::FLOAT32);
    reading->AddValue(1.25f);

    const auto deadline = std::chrono::steady_clock::now() + EVENT_TIMEOUT;
    bool sent = false;
    while(std::chrono::steady_clock::now() < deadline)
    {
        if(nst->Dispatch())
        {
            sent = true;
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    REQUIRE(sent);
    REQUIRE(recorder.WaitPayloadType(nst::PAYLOAD_TYPE_TIMESERIES_V1));

    const ReceivedPayload timeseries_payload = recorder.OfType(nst::PAYLOAD_TYPE_TIMESERIES_V1);
    flatbuffers::Verifier verifier(timeseries_payload.data.data(), timeseries_payload.data.size());
    REQUIRE(verifier.VerifyBuffer<nst::protocol::Timeseries>(nullptr));
    const auto *timeseries = flatbuffers::GetRoot<nst::protocol::Timeseries>(timeseries_payload.data.data());
    REQUIRE(timeseries->readings() != nullptr);
    REQUIRE(timeseries->readings()->size() == 1);
    const auto *parsed_reading = timeseries->readings()->Get(0);
    REQUIRE(parsed_reading->sensor_id() == 1);
    const auto *readings = parsed_reading->instances_as_InstanceReadingsArrayFloat32();
    REQUIRE(readings != nullptr);
    REQUIRE(readings->items() != nullptr);
    REQUIRE(readings->items()->size() == 1);
    REQUIRE(readings->items()->Get(0)->values() != nullptr);
    REQUIRE(readings->items()->Get(0)->values()->size() == 1);
    REQUIRE(readings->items()->Get(0)->values()->Get(0) == 1.25f);

    device->ReleaseReading(reading);

    listener->Stop();
    listener->Join();
}


TEST_CASE("QUIC stop before start does not block Join", "[quic][network]")
{
    const auto transport = NetworkTransport::Create("quic://127.0.0.1:9");
    transport->Stop();
    transport->Start();
    const auto before = std::chrono::steady_clock::now();
    transport->Join();
    CHECK(std::chrono::steady_clock::now() - before < EVENT_TIMEOUT);
}


TEST_CASE("QUIC worker contains a throwing failure notification", "[quic][network]")
{
    std::mutex mutex;
    std::condition_variable condition;
    std::exception_ptr failure;
    int notifications = 0;
    std::atomic<bool> fail_log = true;
    NetworkHandlers handlers;
    handlers.log = [&](const std::string &)
    {
        if(fail_log.exchange(false))
            throw std::runtime_error("log failed");
    };
    handlers.failure = [&](std::exception_ptr error)
    {
        {
            std::scoped_lock lock(mutex);
            failure = std::move(error);
            ++notifications;
        }
        condition.notify_one();
        throw std::logic_error("failure callback failed");
    };

    const auto transport = NetworkTransport::Create("quic://127.0.0.1:9", std::move(handlers));
    transport->Start();
    {
        std::unique_lock lock(mutex);
        REQUIRE(condition.wait_for(lock, EVENT_TIMEOUT, [&] { return failure != nullptr; }));
    }
    transport->Stop();
    transport->Join();
    CHECK(notifications == 1);
    REQUIRE(failure != nullptr);
    CHECK_THROWS_WITH(std::rethrow_exception(failure), "log failed");
}


TEST_CASE("QUIC listener reloads credentials in place from a new endpoint URL", "[quic][tls]")
{
    const TestCertificates original = GenerateCertificates();
    const TestCertificates rotated = GenerateCertificates();
    const uint16_t port = EphemeralUdpPort();

    const nst::NstPtr listener = Nst::Create();
    listener->SetConfig(ConfigKey::TELEMETRY_INTERVAL_MS, 10000ULL);
    listener->SetConfig(ConfigKey::TELEMETRY_AUTO_SEND, true);
    listener->SetConfig(ConfigKey::ENDPOINT_URL, QuicUrl("127.0.0.1", port, nst::network::Role::LISTEN, ServerTls(original)));
    listener->SetConfig(ConfigKey::ACTIVE, true);

    // Buffer telemetry so the worker schedules a deadline we can watch across the reload.
    nst::Device *device = listener->AddDevice(32473, 1, 1);
    nst::Reading *reading = device->AcquireReading(1, Nst::Precision::FLOAT32);
    reading->AddValue(1.5f);
    const auto deadline = QuicTestProbe::TelemetryDeadline(listener.get());
    REQUIRE(deadline.has_value());

    // A client that trusts the original CA connects to the first credentials.
    DatagramRecorder original_client;
    auto client = std::make_unique<NetworkTransportQUIC>(LoopbackClient(port), original_client.Handlers());
    client->SetTls(ClientTls(original));
    client->Start();
    REQUIRE(original_client.WaitConnected());
    client->Stop();
    client->Join();

    // Only the TLS material changes, so the listener keeps its socket and reloads credentials in place.
    listener->SetConfig(ConfigKey::ENDPOINT_URL, QuicUrl("127.0.0.1", port, nst::network::Role::LISTEN, ServerTls(rotated)));
    CHECK(QuicTestProbe::TelemetryDeadline(listener.get()) == deadline);

    // A client that trusts the rotated CA connects on the same port after the reload.
    DatagramRecorder rotated_client;
    auto replacement = std::make_unique<NetworkTransportQUIC>(LoopbackClient(port), rotated_client.Handlers());
    replacement->SetTls(ClientTls(rotated));
    replacement->Start();
    REQUIRE(rotated_client.WaitConnected());
    replacement->Stop();
    replacement->Join();

    device->ReleaseReading(reading);
}


static std::string ReadText(const std::filesystem::path &path)
{
    std::ifstream file(path, std::ios::binary);
    if(!file)
        throw std::runtime_error("cannot open " + path.string());
    return std::string{ std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>() };
}


// Points OpenSSL's default verify paths, which MsQuic loads as the system roots, at one file
class ScopedSystemRoots
{
public:
    explicit ScopedSystemRoots(const std::filesystem::path &file)
    {
        if(const char *previous = std::getenv(VARIABLE))
            _previous = previous;
        setenv(VARIABLE, file.c_str(), 1);
    }
    ~ScopedSystemRoots()
    {
        if(_previous)
            setenv(VARIABLE, _previous->c_str(), 1);
        else
            unsetenv(VARIABLE);
    }
    ScopedSystemRoots(const ScopedSystemRoots &) = delete;
    ScopedSystemRoots &operator=(const ScopedSystemRoots &) = delete;

private:
    static constexpr const char *VARIABLE = "SSL_CERT_FILE";
    std::optional<std::string> _previous;
};


static constexpr std::string_view UNTRUSTED_CHAIN = "does not chain to the configured CA";


TEST_CASE("PEM certificates decode to DER in file order", "[quic][tls]")
{
    const TestCertificates certificates = GenerateCertificates();
    const std::filesystem::path der = certificates.directory / "ca.der";
    run_openssl({ "x509", "-in", certificates.ca_certificate.string(), "-outform", "DER", "-out", der.string() });
    const std::string ca_der = ReadText(der);

    const std::string text = "comment\n" + ReadText(certificates.server_certificate) + "between\n" + ReadText(certificates.ca_certificate);
    const std::vector<std::vector<uint8_t>> decoded = nst::pem_certificates(text);
    REQUIRE(decoded.size() == 2);
    CHECK(decoded[1] == std::vector<uint8_t>(ca_der.begin(), ca_der.end()));

    CHECK(nst::pem_certificates("no certificates").empty());
    CHECK_THROWS_WITH(nst::pem_certificates("-----BEGIN CERTIFICATE-----\nAAAA\n"), Catch::Matchers::ContainsSubstring("unterminated"));
    CHECK_THROWS_WITH(nst::pem_certificates("-----BEGIN CERTIFICATE-----\nA*AA\n-----END CERTIFICATE-----\n"), Catch::Matchers::ContainsSubstring("invalid base64"));
}


// Decodes one PEM body; the decoder does not check that the bytes are a certificate
static std::string DecodePemBody(std::string_view body)
{
    const std::vector<std::vector<uint8_t>> decoded = nst::pem_certificates("-----BEGIN CERTIFICATE-----\n" + std::string(body) + "\n-----END CERTIFICATE-----\n");
    if(decoded.size() != 1)
        throw std::runtime_error("expected one PEM block");
    return std::string(decoded.front().begin(), decoded.front().end());
}


TEST_CASE("PEM base64 decoding handles padding, whitespace, and invalid characters", "[quic][tls]")
{
    CHECK(DecodePemBody("TWFu") == "Man");
    CHECK(DecodePemBody("TWE=") == "Ma");
    CHECK(DecodePemBody("TQ==") == "M");
    CHECK(DecodePemBody("").empty());
    CHECK(DecodePemBody("TWFu\r\nTWFu\n TQ==") == "ManManM");
    CHECK(DecodePemBody("AP8+/w==") == std::string("\x00\xff\x3e\xff", 4));

    CHECK_THROWS_WITH(DecodePemBody("TW-u"), Catch::Matchers::ContainsSubstring("invalid base64"));
    CHECK_THROWS_WITH(DecodePemBody("TW_u"), Catch::Matchers::ContainsSubstring("invalid base64"));
    CHECK_THROWS_WITH(DecodePemBody("TWFu\x80"), Catch::Matchers::ContainsSubstring("invalid base64"));
}


TEST_CASE("The last PKCS#7 certificate is the chain's trust anchor", "[quic][tls]")
{
    const TestCertificates certificates = GenerateCertificates();
    const std::filesystem::path chain = certificates.directory / "chain.pem";
    {
        std::ofstream out(chain, std::ios::binary);
        out << ReadText(certificates.server_certificate) << ReadText(certificates.ca_certificate);
    }
    const std::filesystem::path p7 = certificates.directory / "chain.p7b";
    run_openssl({ "crl2pkcs7", "-nocrl", "-certfile", chain.string(), "-outform", "DER", "-out", p7.string() });
    const std::string bytes = ReadText(p7);
    const auto *data = reinterpret_cast<const uint8_t *>(bytes.data());

    const std::vector<std::vector<uint8_t>> ca = nst::pem_certificates(ReadText(certificates.ca_certificate));
    REQUIRE(ca.size() == 1);
    CHECK(nst::last_pkcs7_certificate(data, bytes.size()) == ca.front());

    CHECK(nst::last_pkcs7_certificate(nullptr, 0).empty());
    CHECK(nst::last_pkcs7_certificate(data, bytes.size() - 1).empty());
    CHECK(nst::last_pkcs7_certificate(data, bytes.size() / 2).empty());
    const std::array<uint8_t, 4> garbage{ 0x30, 0x84, 0xFF, 0xFF };
    CHECK(nst::last_pkcs7_certificate(garbage.data(), garbage.size()).empty());
}


TEST_CASE("QUIC connections retain their CA across listener reloads", "[quic][tls]")
{
    const TestCertificates original = GenerateCertificates();
    const TestCertificates rotated = GenerateCertificates();
    DatagramRecorder server;
    NetworkTransportQUIC listener(LoopbackListener(), server.Handlers());
    QuicTlsConfig tls = ServerTls(original);
    tls.ca_path = original.ca_certificate.string();
    listener.SetTls(tls);
    listener.Start();

    DatagramRecorder peer;
    NetworkTransportQUIC client(LoopbackClient(BoundPort(listener)), peer.Handlers());
    QuicTlsConfig client_tls = ClientTls(original);
    client_tls.certificate_path = original.server_certificate.string();
    client_tls.private_key_path = original.server_key.string();
    client.SetTls(client_tls);
    client.Start();
    REQUIRE(server.WaitConnected());

    const std::filesystem::path p7 = original.directory / "anchor.p7b";
    run_openssl({ "crl2pkcs7", "-nocrl", "-certfile", original.ca_certificate.string(), "-outform", "DER", "-out", p7.string() });
    std::string bytes = ReadText(p7);
    QUIC_BUFFER chain{ static_cast<uint32_t>(bytes.size()), reinterpret_cast<uint8_t *>(bytes.data()) };
    REQUIRE(QuicTestProbe::TrustedChain(listener, chain));

    tls = ServerTls(rotated);
    tls.ca_path = rotated.ca_certificate.string();
    listener.ReplaceTls(tls);
    CHECK(QuicTestProbe::TrustedChain(listener, chain));

    tls.ca_path.clear();
    listener.ReplaceTls(tls);
    CHECK(QuicTestProbe::TrustedChain(listener, chain));
    client.Stop();
    client.Join();
}


TEST_CASE("QUIC client with a CA file does not trust the system roots", "[quic][tls]")
{
    const TestCertificates configured = GenerateCertificates();
    const TestCertificates system = GenerateCertificates();
    const ScopedSystemRoots roots(system.ca_certificate);

    auto listener = std::make_unique<NetworkTransportQUIC>(LoopbackListener(), NetworkHandlers{});
    listener->SetTls(ServerTls(system));
    listener->Start();

    // Without a CA file the client trusts the system roots, which hold the server's issuer.
    DatagramRecorder system_client;
    auto client = std::make_unique<NetworkTransportQUIC>(LoopbackClient(BoundPort(*listener)), system_client.Handlers());
    QuicTlsConfig system_tls;
    system_tls.server_name = "localhost";
    client->SetTls(system_tls);
    client->Start();
    REQUIRE(system_client.WaitConnected());
    client->Stop();
    client->Join();

    // With a CA file only that CA is trusted, so the same server is refused.
    DatagramRecorder configured_client;
    auto refused = std::make_unique<NetworkTransportQUIC>(LoopbackClient(BoundPort(*listener)), configured_client.Handlers());
    refused->SetTls(ClientTls(configured));
    refused->Start();
    CHECK(configured_client.WaitLog(UNTRUSTED_CHAIN));
    CHECK_FALSE(configured_client.Connected());
    refused->Stop();
    refused->Join();
}


TEST_CASE("QUIC listener with a CA file does not trust client certificates from the system roots", "[quic][tls]")
{
    const TestCertificates configured = GenerateCertificates();
    const TestCertificates system = GenerateCertificates();
    const ScopedSystemRoots roots(system.ca_certificate);

    DatagramRecorder server;
    auto listener = std::make_unique<NetworkTransportQUIC>(LoopbackListener(), server.Handlers());
    QuicTlsConfig server_tls = ServerTls(configured);
    server_tls.ca_path = configured.ca_certificate.string();
    listener->SetTls(server_tls);
    listener->Start();

    // The client presents a certificate issued by the system-trusted CA, not the listener's CA.
    auto client = std::make_unique<NetworkTransportQUIC>(LoopbackClient(BoundPort(*listener)), NetworkHandlers{});
    QuicTlsConfig client_tls = ClientTls(configured);
    client_tls.certificate_path = system.server_certificate.string();
    client_tls.private_key_path = system.server_key.string();
    client->SetTls(client_tls);
    client->Start();
    CHECK(server.WaitLog(UNTRUSTED_CHAIN));
    CHECK_FALSE(server.Connected());
    client->Stop();
    client->Join();
}

// nstener is a separate process. Its stdout and stderr share one pipe.
struct NstenerProcess
{
    pid_t _pid = -1;
    int _output = -1;

    explicit NstenerProcess(std::vector<std::string> arguments)
    {
        std::vector<char *> argv;
        argv.reserve(arguments.size() + 1);
        for(std::string &argument : arguments)
            argv.push_back(argument.data());
        argv.push_back(nullptr);

        int pipes[2] = { -1, -1 };
        if(pipe(pipes) != 0)
            throw std::runtime_error("pipe failed");
        const pid_t process = fork();
        if(process < 0)
        {
            close(pipes[0]);
            close(pipes[1]);
            throw std::runtime_error("fork failed");
        }
        if(process == 0)
        {
            dup2(pipes[1], STDOUT_FILENO);
            dup2(pipes[1], STDERR_FILENO);
            close(pipes[0]);
            close(pipes[1]);
            execv(argv[0], argv.data());
            _exit(127);
        }
        close(pipes[1]);
        _pid = process;
        _output = pipes[0];
    }

    NstenerProcess(const NstenerProcess &) = delete;
    NstenerProcess &operator=(const NstenerProcess &) = delete;

    ~NstenerProcess()
    {
        if(_pid > 0)
        {
            kill(_pid, SIGKILL);
            int status = 0;
            while(waitpid(_pid, &status, 0) < 0 && errno == EINTR)
            {
            }
        }
        if(_output >= 0)
            close(_output);
    }

    int Output() const
    {
        return _output;
    }

    void Interrupt() const
    {
        kill(_pid, SIGINT);
    }

    int Wait()
    {
        int status = 0;
        while(waitpid(_pid, &status, 0) < 0)
        {
            if(errno != EINTR)
                throw std::runtime_error("waitpid failed");
        }
        _pid = -1;
        return status;
    }
};


static std::string ReadUntil(int fd, std::string_view expected, std::chrono::milliseconds timeout)
{
    std::string collected;
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    while(collected.find(expected) == std::string::npos && std::chrono::steady_clock::now() < deadline)
    {
        const auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - std::chrono::steady_clock::now());
        pollfd ready{ fd, POLLIN, 0 };
        const int result = poll(&ready, 1, static_cast<int>(std::max<std::chrono::milliseconds::rep>(remaining.count(), 0)));
        if(result < 0)
        {
            if(errno == EINTR)
                continue;
            throw std::runtime_error("poll failed");
        }
        if(result == 0)
            break;
        std::array<char, 1024> buffer{};
        const ssize_t count = read(fd, buffer.data(), buffer.size());
        if(count < 0)
        {
            if(errno == EINTR)
                continue;
            throw std::runtime_error("read failed");
        }
        if(count == 0)
            break;
        collected.append(buffer.data(), static_cast<size_t>(count));
    }
    return collected;
}


TEST_CASE("Nstener decodes one QUIC payload", "[nstener][quic]")
{
    const bool stream = GENERATE(false, true);
    const TestCertificates certificates = GenerateCertificates();
    uint16_t port = 0;
    for(int attempt = 0; attempt < 8 && port < 1024; ++attempt)
        port = EphemeralUdpPort();
    REQUIRE(port >= 1024);

    const std::string mode = stream ? "stream" : "datagram";
    NstenerProcess nstener({
        NSTENER_EXECUTABLE_PATH,
        "--host",
        "127.0.0.1",
        "--port",
        std::to_string(port),
        "--transport",
        "quic",
        "--cert",
        certificates.server_certificate.string(),
        "--key",
        certificates.server_key.string(),
        "--quic-mode",
        mode,
    });
    std::string output = ReadUntil(nstener.Output(), "nstener listening", EVENT_TIMEOUT);
    INFO(output);
    REQUIRE(output.find("nstener listening") != std::string::npos);

    nst::QuicEndpoint endpoint = LoopbackClient(port);
    endpoint.stream = stream;
    auto client = std::make_unique<NetworkTransportQUIC>(std::move(endpoint), NetworkHandlers{});
    client->SetTls(ClientTls(certificates));
    client->Start();

    const std::vector<uint8_t> payload{ 1, 7 };
    const auto deadline = std::chrono::steady_clock::now() + EVENT_TIMEOUT;
    bool sent = false;
    while(std::chrono::steady_clock::now() < deadline)
    {
        REQUIRE(client->AddPayload(32473, 5, payload.data(), static_cast<uint16_t>(payload.size())));
        try
        {
            client->DispatchPayloads();
            sent = true;
            break;
        }
        catch(const std::system_error &)
        {
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
    }
    REQUIRE(sent);
    output += ReadUntil(nstener.Output(), "0x0107", EVENT_TIMEOUT);
    client->Stop();
    client->Join();
    nstener.Interrupt();
    const int status = nstener.Wait();
    output += ReadUntil(nstener.Output(), "raw payloads:", EVENT_TIMEOUT);
    INFO(output);
    INFO(mode);
    CHECK(WIFEXITED(status));
    CHECK(WEXITSTATUS(status) == 0);
    CHECK(output.find("0x0107") != std::string::npos);
    CHECK(output.find("total datagrams:\t1\n") != std::string::npos);
    CHECK(output.find("total payloads:\t1\n") != std::string::npos);
    CHECK(output.find("raw payloads:\t\t1\n") != std::string::npos);
}


using GatewayPtr = std::unique_ptr<nst_gateway_t, decltype(&nst_gateway_destroy)>;


static GatewayPtr CreateGateway()
{
    nst_gateway_t *gateway = nullptr;
    REQUIRE(nst_gateway_create(&gateway) == NST_GATEWAY_STATUS_OK);
    return GatewayPtr(gateway, &nst_gateway_destroy);
}


// A controller: a stream-mode QUIC client of a listening gateway
static std::unique_ptr<NetworkTransportQUIC> StartController(const TestCertificates &certificates, uint16_t port, DatagramRecorder &recorder)
{
    nst::QuicEndpoint endpoint = LoopbackClient(port);
    endpoint.stream = true;
    auto controller = std::make_unique<NetworkTransportQUIC>(endpoint, recorder.Handlers());
    controller->SetTls(ClientTls(certificates));
    controller->Start();
    REQUIRE(recorder.WaitConnected());
    return controller;
}


static void SendPayload(NetworkTransport &transport, uint32_t iana_id, uint32_t payload_type_id, const std::vector<uint8_t> &body)
{
    REQUIRE(transport.AddPayload(iana_id, payload_type_id, body.data(), static_cast<uint16_t>(body.size())));
    REQUIRE(transport.DispatchPayloads());
}


static std::vector<uint8_t> PowerRequest(uint64_t request_id, const nst::actuation::v1::DeviceLocator &device)
{
    namespace wire = nst::actuation::v1;
    flatbuffers::FlatBufferBuilder builder;
    const std::vector<flatbuffers::Offset<wire::Knob>> knobs{ wire::CreateKnob(builder, wire::UKnob_CPUPowerKnob, wire::CreateCPUPowerKnob(builder, &device, 100.0F).Union()) };
    builder.Finish(wire::CreateActuationRequestDirect(builder, request_id, &knobs));
    return std::vector<uint8_t>(builder.GetBufferPointer(), builder.GetBufferPointer() + builder.GetSize());
}


static std::vector<uint8_t> PowerQuery(uint64_t request_id, const nst::actuation::v1::DeviceLocator &device)
{
    namespace wire = nst::actuation::v1;
    flatbuffers::FlatBufferBuilder builder;
    const std::vector<flatbuffers::Offset<wire::KnobDescriptor>> queries{ wire::CreateKnobDescriptor(builder, wire::KnobType_CPUPower, &device) };
    builder.Finish(wire::CreateQueryRequestDirect(builder, request_id, &queries));
    return std::vector<uint8_t>(builder.GetBufferPointer(), builder.GetBufferPointer() + builder.GetSize());
}


static std::vector<uint64_t> ResponseIds(DatagramRecorder &recorder)
{
    std::vector<uint64_t> ids;
    for(const ReceivedPayload &payload : recorder.All())
    {
        if(payload.payload_type_id == nst::PAYLOAD_TYPE_ACTUATION_RESPONSE_V1)
            ids.push_back(flatbuffers::GetRoot<nst::actuation::v1::ActuationResponse>(payload.data.data())->request_id());
    }
    return ids;
}


struct GatewayLog
{
    std::mutex mutex;
    std::condition_variable condition;
    std::vector<std::string> lines;

    static void Capture(void *user_data, char const *message)
    {
        auto &log = *static_cast<GatewayLog *>(user_data);
        std::scoped_lock lock(log.mutex);
        log.lines.emplace_back(message);
        log.condition.notify_all();
    }

    bool Wait(std::string_view text)
    {
        std::unique_lock lock(mutex);
        return condition.wait_for(lock, EVENT_TIMEOUT,
            [this, text] { return std::any_of(lines.begin(), lines.end(), [text](const std::string &line) { return line.find(text) != std::string::npos; }); });
    }
};


TEST_CASE("Gateway QUIC output URI selects the listen role and validates its query", "[quic][gateway][config]")
{
    GatewayPtr gateway = CreateGateway();
    for(const char *uri : { "quic://:1", "quic://127.0.0.1:1?bogus=1", "quic://127.0.0.1:1?cert=a.pem", "quic://127.0.0.1:1?mode=both", "quic://127.0.0.1:1?ca=%zz", "udp://:1?listen" })
    {
        INFO(uri);
        CHECK(nst_gateway_set_output_uri(gateway.get(), uri) == NST_GATEWAY_STATUS_INVALID_ARGUMENT);
    }
    REQUIRE(nst_gateway_set_output_uri(gateway.get(), "quic://:1?listen&mode=datagram") == NST_GATEWAY_STATUS_OK);
    REQUIRE(nst_gateway_add_input_uri(gateway.get(), "udp://127.0.0.1:1?listen") == NST_GATEWAY_STATUS_OK);
    // A listener without a certificate fails when it starts, since nst_gateway_set_quic_tls may still supply one
    CHECK(nst_gateway_start(gateway.get()) == NST_GATEWAY_STATUS_RUNTIME_ERROR);
}


TEST_CASE("Gateway QUIC output listens and follows its newest controller", "[quic][gateway][stream][actuation]")
{
    namespace wire = nst::actuation::v1;
    const TestCertificates certificates = GenerateCertificates();
    const uint16_t output_port = EphemeralUdpPort();
    const uint16_t input_port = EphemeralUdpPort();
    GatewayLog log;
    GatewayPtr gateway = CreateGateway();
    REQUIRE(nst_gateway_set_log_callback(gateway.get(), &GatewayLog::Capture, &log) == NST_GATEWAY_STATUS_OK);
    // The URI alone makes the gateway the QUIC server
    const std::string output_uri = QuicUrl("", output_port, nst::network::Role::LISTEN, ServerTls(certificates)) + "&mode=stream";
    REQUIRE(nst_gateway_set_output_uri(gateway.get(), output_uri.c_str()) == NST_GATEWAY_STATUS_OK);
    const std::string input_uri = "udp://127.0.0.1:" + std::to_string(input_port) + "?listen";
    REQUIRE(nst_gateway_add_input_uri(gateway.get(), input_uri.c_str()) == NST_GATEWAY_STATUS_OK);
    REQUIRE(nst_gateway_start(gateway.get()) == NST_GATEWAY_STATUS_OK);

    std::unique_ptr<NetworkTransport> sender = NetworkTransport::Create("udp://127.0.0.1:" + std::to_string(input_port));
    // The gateway learns of a controller after the controller does, so telemetry is resent until it arrives
    const auto deliver = [&sender](DatagramRecorder &recorder, uint32_t payload_type_id)
    {
        const auto deadline = std::chrono::steady_clock::now() + EVENT_TIMEOUT;
        while(std::chrono::steady_clock::now() < deadline)
        {
            SendPayload(*sender, 32473, payload_type_id, { 1 });
            if(recorder.WaitPayloadType(payload_type_id, std::chrono::milliseconds(100)))
                return true;
        }
        return false;
    };

    DatagramRecorder first_side;
    auto first = StartController(certificates, output_port, first_side);
    REQUIRE(deliver(first_side, 1));

    DatagramRecorder second_side;
    auto second = StartController(certificates, output_port, second_side);
    REQUIRE(deliver(second_side, 2));
    // Once the newest controller receives telemetry it is the upstream, and the older one gets nothing more
    REQUIRE(deliver(second_side, 3));
    for(const ReceivedPayload &payload : first_side.All())
        CHECK(payload.payload_type_id != 3);

    // Only the upstream actuates; the gateway answers a request for an unknown device itself
    const wire::DeviceLocator unknown(wire::UUID(1, 2), wire::UUID(), 0);
    SendPayload(*first, nst::IANA_NVIDIA_ID, nst::PAYLOAD_TYPE_ACTUATION_REQUEST_V1, PowerRequest(11, unknown));
    REQUIRE(log.Wait("ignored an actuation request from a peer that is not the upstream"));
    SendPayload(*second, nst::IANA_NVIDIA_ID, nst::PAYLOAD_TYPE_ACTUATION_REQUEST_V1, PowerRequest(12, unknown));
    REQUIRE(second_side.WaitPayloadType(nst::PAYLOAD_TYPE_ACTUATION_RESPONSE_V1));
    CHECK(ResponseIds(second_side) == std::vector<uint64_t>{ 12 });
    CHECK(ResponseIds(first_side).empty());

    // When the upstream leaves, the remaining controller takes over
    QuicTestProbe::CloseConnections(*second);
    // Stop's silent shutdown would replace a close still in flight; stopping inside the reconnect backoff keeps it closed
    REQUIRE(second_side.WaitDisconnected());
    second->Stop();
    second->Join();
    second.reset();
    REQUIRE(deliver(first_side, 4));

    first->Stop();
    first->Join();
    REQUIRE(nst_gateway_stop(gateway.get()) == NST_GATEWAY_STATUS_OK);
    REQUIRE(nst_gateway_wait(gateway.get()) == NST_GATEWAY_STATUS_OK);
}


TEST_CASE("Gateway QUIC output rejects a reply from a retired upstream session", "[quic][gateway][stream][actuation]")
{
    using nst::gateway::Output;
    const TestCertificates certificates = GenerateCertificates();
    const uint16_t port = EphemeralUdpPort();
    nst::gateway::OutputConfig config;
    const auto uri = nst::network::parse_uri(QuicUrl("127.0.0.1", port, nst::network::Role::LISTEN, ServerTls(certificates)));
    REQUIRE(uri);
    nst::gateway::apply_quic_output_uri(config, uri.uri);

    std::promise<uint64_t> first_ready;
    std::promise<uint64_t> second_ready;
    auto first_session = first_ready.get_future();
    auto second_session = second_ready.get_future();
    auto output = nst::gateway::create_quic_output(config, {}, {}, {},
        [&](uint64_t generation, bool ready)
        {
            if(ready && generation == 1)
                first_ready.set_value(generation);
            else if(ready && generation == 2)
                second_ready.set_value(generation);
        });
    output->Start();
    DatagramRecorder first_side;
    auto first = StartController(certificates, port, first_side);
    REQUIRE(first_session.wait_for(EVENT_TIMEOUT) == std::future_status::ready);
    DatagramRecorder second_side;
    auto second = StartController(certificates, port, second_side);
    REQUIRE(second_session.wait_for(EVENT_TIMEOUT) == std::future_status::ready);

    const uint8_t body = 1;
    const auto reply = [&](uint64_t generation) { return output->Send(nst::IANA_NVIDIA_ID, nst::PAYLOAD_TYPE_ACTUATION_RESPONSE_V1, &body, sizeof(body), "test", generation); };
    CHECK(reply(first_session.get()) == Output::SendResult::FAILED);
    REQUIRE(reply(second_session.get()) == Output::SendResult::SENT);
    REQUIRE(second_side.WaitPayloadType(nst::PAYLOAD_TYPE_ACTUATION_RESPONSE_V1));
    output->Stop();
    output->Wait();
}


TEST_CASE("Gateway QUIC stream output sends the payloads of a batch in order", "[quic][gateway][stream]")
{
    using nst::gateway::Output;
    const TestCertificates certificates = GenerateCertificates();
    const uint16_t port = EphemeralUdpPort();
    nst::gateway::OutputConfig config;
    const auto uri = nst::network::parse_uri(QuicUrl("127.0.0.1", port, nst::network::Role::LISTEN, ServerTls(certificates)));
    REQUIRE(uri);
    nst::gateway::apply_quic_output_uri(config, uri.uri);
    REQUIRE(config.quic_mode == nst::gateway::QuicMode::STREAM);

    std::promise<void> ready;
    auto output = nst::gateway::create_quic_output(config, {}, {}, {},
        [&](uint64_t generation, bool is_ready)
        {
            if(is_ready && generation == 1)
                ready.set_value();
        });
    output->Start();

    const std::vector<uint8_t> first{ 0xa1 };
    const std::vector<uint8_t> second(700, 0xb2);
    const std::vector<uint8_t> third{ 0xc1, 0xc2, 0xc3 };
    const std::array<Output::Payload, 3> batch{
        Output::Payload{ 32473,            7, first.data(),  static_cast<uint16_t>(first.size())  },
        Output::Payload{ nst::IANA_OCP_ID, 1, second.data(), static_cast<uint16_t>(second.size()) },
        Output::Payload{ 32473,            9, third.data(),  static_cast<uint16_t>(third.size())  },
    };
    // Without a peer every payload of the batch is dropped, as single sends are
    CHECK(output->SendBatch(batch.data(), batch.size(), "test") == 0);

    DatagramRecorder controller_side;
    auto controller = StartController(certificates, port, controller_side);
    REQUIRE(ready.get_future().wait_for(EVENT_TIMEOUT) == std::future_status::ready);

    REQUIRE(output->SendBatch(batch.data(), batch.size(), "test") == batch.size());
    // A batch of one is a single send
    REQUIRE(output->SendBatch(batch.data(), 1, "test") == 1);
    REQUIRE(output->Send(32473, 10, third.data(), static_cast<uint16_t>(third.size()), "test") == Output::SendResult::SENT);
    REQUIRE(controller_side.WaitCount(5));
    const std::vector<ReceivedPayload> received = controller_side.All();
    REQUIRE(received.size() == 5);
    for(size_t index = 0; index < batch.size(); ++index)
    {
        CHECK(received[index].iana_id == batch[index].iana_id);
        CHECK(received[index].payload_type_id == batch[index].payload_type_id);
        CHECK(received[index].data == std::vector<uint8_t>(batch[index].data, batch[index].data + batch[index].size));
    }
    CHECK(received[3].payload_type_id == 7);
    CHECK(received[3].data == first);
    CHECK(received[4].payload_type_id == 10);
    CHECK(received[4].data == third);

    controller->Stop();
    controller->Join();
    output->Stop();
    output->Wait();
}


TEST_CASE("Gateway forwards every payload of a datagram to a QUIC stream in order", "[quic][gateway][stream]")
{
    const TestCertificates certificates = GenerateCertificates();
    const uint16_t output_port = EphemeralUdpPort();
    const uint16_t input_port = EphemeralUdpPort();
    GatewayPtr gateway = CreateGateway();
    const std::string output_uri = QuicUrl("127.0.0.1", output_port, nst::network::Role::LISTEN, ServerTls(certificates));
    REQUIRE(nst_gateway_set_output_uri(gateway.get(), output_uri.c_str()) == NST_GATEWAY_STATUS_OK);
    REQUIRE(nst_gateway_add_input(gateway.get(), "127.0.0.1", input_port) == NST_GATEWAY_STATUS_OK);
    REQUIRE(nst_gateway_start(gateway.get()) == NST_GATEWAY_STATUS_OK);

    DatagramRecorder controller_side;
    auto controller = StartController(certificates, output_port, controller_side);

    // Payloads that are only forwarded on both sides of a manifest, which the gateway also caches
    // (this one is not a valid manifest, so it is forwarded and nothing is cached)
    struct Record
    {
        uint32_t iana_id;
        uint32_t payload_type_id;
        std::vector<uint8_t> data;
    };
    const std::vector<Record> records{
        { nst::IANA_OCP_ID, nst::PAYLOAD_TYPE_TIMESERIES_V1, std::vector<uint8_t>(33, 0x11) },
        { 32473, 5, std::vector<uint8_t>{ 0x22 } },
        { nst::IANA_OCP_ID, nst::PAYLOAD_TYPE_SENSOR_MANIFEST_V1, std::vector<uint8_t>(17, 0x33) },
        { nst::IANA_OCP_ID, nst::PAYLOAD_TYPE_TIMESERIES_V1, std::vector<uint8_t>(400, 0x44) },
        { 32473, 6, std::vector<uint8_t>(2, 0x55) },
    };
    std::vector<uint8_t> datagram{ 'T', 'E', 'L', nst::CONTAINER_VERSION };
    for(const Record &record : records)
    {
        const nst::PayloadHeader header{ record.iana_id, record.payload_type_id, static_cast<uint16_t>(record.data.size()) };
        const auto *bytes = reinterpret_cast<const uint8_t *>(&header);
        datagram.insert(datagram.end(), bytes, bytes + sizeof(header));
        datagram.insert(datagram.end(), record.data.begin(), record.data.end());
    }
    nst::network::FileDescriptor sender(socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0));
    REQUIRE(sender);
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_port = htons(input_port);
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    const auto send_datagram = [&](const std::vector<uint8_t> &bytes)
    { REQUIRE(sendto(sender.Get(), bytes.data(), bytes.size(), 0, reinterpret_cast<const sockaddr *>(&address), sizeof(address)) == static_cast<ssize_t>(bytes.size())); };

    // The gateway drops what arrives before its output saw the controller: probe until one payload is through
    constexpr uint32_t PROBE_TYPE = 99;
    const nst::PayloadHeader probe_header{ 32473, PROBE_TYPE, 1 };
    std::vector<uint8_t> probe{ 'T', 'E', 'L', nst::CONTAINER_VERSION };
    probe.insert(probe.end(), reinterpret_cast<const uint8_t *>(&probe_header), reinterpret_cast<const uint8_t *>(&probe_header) + sizeof(probe_header));
    probe.push_back(0x99);
    bool through = false;
    for(int attempt = 0; attempt < 100 && !through; ++attempt)
    {
        send_datagram(probe);
        through = controller_side.WaitPayloadType(PROBE_TYPE, std::chrono::milliseconds(50));
    }
    REQUIRE(through);
    std::this_thread::sleep_for(std::chrono::milliseconds(200));
    const size_t probes = controller_side.All().size();
#ifdef NST_ENABLE_STATISTICS
    // Count the two datagrams below only
    const std::array<StatisticsCounter, 6> counters{ NST_STATISTICS_PACKETS_RECEIVED, NST_STATISTICS_BYTES_RECEIVED, NST_STATISTICS_PACKETS_FORWARDED, NST_STATISTICS_PACKETS_SENT,
        NST_STATISTICS_BYTES_SENT, NST_STATISTICS_SEND_FAILURES };
    for(const StatisticsCounter counter : counters)
        REQUIRE(nst_gateway_reset_statistics_counter(gateway.get(), counter) == NST_GATEWAY_STATUS_OK);
#endif

    // Twice: the second datagram must follow the whole first one
    send_datagram(datagram);
    send_datagram(datagram);
    REQUIRE(controller_side.WaitCount(probes + 2 * records.size()));
    const std::vector<ReceivedPayload> received = controller_side.All();
    REQUIRE(received.size() == probes + 2 * records.size());
    for(size_t index = 0; index < 2 * records.size(); ++index)
    {
        const Record &record = records[index % records.size()];
        CHECK(received[probes + index].iana_id == record.iana_id);
        CHECK(received[probes + index].payload_type_id == record.payload_type_id);
        CHECK(received[probes + index].data == record.data);
    }
#ifdef NST_ENABLE_STATISTICS
    // The payloads of a datagram are counted as when each was forwarded by itself: every one a
    // received, a forwarded and a sent container of its own
    const auto counted = [&gateway](StatisticsCounter counter)
    {
        uint64_t value = 0;
        REQUIRE(nst_gateway_get_statistics_counter(gateway.get(), counter, &value) == NST_GATEWAY_STATUS_OK);
        return value;
    };
    uint64_t container_bytes = 0;
    for(const Record &record : records)
        container_bytes += sizeof(nst::ContainerHeader) + sizeof(nst::PayloadHeader) + record.data.size();
    // The input thread counts a batch as forwarded once the output took it, which the controller may see first
    const auto counted_by = std::chrono::steady_clock::now() + EVENT_TIMEOUT;
    while(counted(NST_STATISTICS_PACKETS_FORWARDED) < 2 * records.size() && std::chrono::steady_clock::now() < counted_by)
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    CHECK(counted(NST_STATISTICS_PACKETS_RECEIVED) == 2 * records.size());
    CHECK(counted(NST_STATISTICS_BYTES_RECEIVED) == 2 * container_bytes);
    CHECK(counted(NST_STATISTICS_PACKETS_FORWARDED) == 2 * records.size());
    CHECK(counted(NST_STATISTICS_PACKETS_SENT) == 2 * records.size());
    CHECK(counted(NST_STATISTICS_BYTES_SENT) == 2 * container_bytes);
    CHECK(counted(NST_STATISTICS_SEND_FAILURES) == 0);
#endif

    controller->Stop();
    controller->Join();
    REQUIRE(nst_gateway_stop(gateway.get()) == NST_GATEWAY_STATUS_OK);
    REQUIRE(nst_gateway_wait(gateway.get()) == NST_GATEWAY_STATUS_OK);
}


TEST_CASE("Gateway relays actuation and query with both connection roles reversed by URI", "[quic][gateway][stream][actuation][query]")
{
    namespace wire = nst::actuation::v1;
    const TestCertificates certificates = GenerateCertificates();
    const uint16_t output_port = EphemeralUdpPort();
    const nst::test::PortReservation actuation = nst::test::ReserveLoopbackPort();

    // The libnst host listens for the gateway on its actuation channel
    std::mutex mutex;
    std::condition_variable condition;
    std::vector<float> applied;
    auto host = nst::Nst::Create();
    nst::DeviceLocator cpu{ {}, 0 };
    cpu.uuid.fill(0xC0);
    host->AddDevice(32473, 1, 1)
        ->SetPowerKnobs(
            nst::KnobType::CPU_POWER, { cpu },
            [&](const nst::DeviceLocator &, float watts)
            {
                std::scoped_lock lock(mutex);
                applied.push_back(watts);
                condition.notify_all();
                return nst::ActuationStatus::OK;
            },
            [&](const nst::DeviceLocator &, float &watts)
            {
                std::scoped_lock lock(mutex);
                watts = applied.empty() ? 0.0F : applied.back();
                return nst::ActuationStatus::OK;
            });
    host->SetConfig(nst::ConfigKey::ACTUATION_ENDPOINT_URL, "tcp://127.0.0.1:" + std::to_string(actuation.port) + "?listen");

    // The gateway connects to the host and listens for the controller, configured by URIs alone
    GatewayPtr gateway = CreateGateway();
    const std::string output_uri = QuicUrl("127.0.0.1", output_port, nst::network::Role::LISTEN, ServerTls(certificates));
    REQUIRE(nst_gateway_set_output_uri(gateway.get(), output_uri.c_str()) == NST_GATEWAY_STATUS_OK);
    const std::string input_uri = "tcp://127.0.0.1:" + std::to_string(actuation.port);
    REQUIRE(nst_gateway_add_input_uri(gateway.get(), input_uri.c_str()) == NST_GATEWAY_STATUS_OK);
    REQUIRE(nst_gateway_start(gateway.get()) == NST_GATEWAY_STATUS_OK);

    DatagramRecorder controller_side;
    auto controller = StartController(certificates, output_port, controller_side);
    REQUIRE(controller_side.WaitPayloadType(nst::PAYLOAD_TYPE_ACTUATION_ANNOUNCEMENT_V1));

    nst::DeviceURN urn = nst::make_device_urn(32473, 1, 1);
    wire::UUID wire_urn;
    static_assert(sizeof(wire_urn) == sizeof(urn));
    std::memcpy(static_cast<void *>(&wire_urn), &urn, sizeof(wire_urn));
    const wire::DeviceLocator device(wire_urn, wire::UUID(0xC0C0C0C0C0C0C0C0ULL, 0xC0C0C0C0C0C0C0C0ULL), 0);
    SendPayload(*controller, nst::IANA_NVIDIA_ID, nst::PAYLOAD_TYPE_ACTUATION_REQUEST_V1, PowerRequest(21, device));
    REQUIRE(controller_side.WaitPayloadType(nst::PAYLOAD_TYPE_ACTUATION_RESPONSE_V1));
    CHECK(ResponseIds(controller_side) == std::vector<uint64_t>{ 21 });
    const ReceivedPayload response = controller_side.OfType(nst::PAYLOAD_TYPE_ACTUATION_RESPONSE_V1);
    const auto *statuses = flatbuffers::GetRoot<wire::ActuationResponse>(response.data.data())->knob_statuses();
    REQUIRE(statuses != nullptr);
    REQUIRE(statuses->size() == 1);
    CHECK(statuses->Get(0) == wire::StatusCode_Ok);
    {
        std::scoped_lock lock(mutex);
        CHECK(applied == std::vector<float>{ 100.0F });
    }

    // Reading the knob back takes the same path, with the gateway completing the locator by index
    const wire::DeviceLocator by_index(wire_urn, wire::UUID(), 0);
    SendPayload(*controller, nst::IANA_NVIDIA_ID, nst::PAYLOAD_TYPE_QUERY_REQUEST_V1, PowerQuery(22, by_index));
    REQUIRE(controller_side.WaitPayloadType(nst::PAYLOAD_TYPE_QUERY_RESPONSE_V1));
    const ReceivedPayload query = controller_side.OfType(nst::PAYLOAD_TYPE_QUERY_RESPONSE_V1);
    flatbuffers::Verifier verifier(query.data.data(), query.data.size());
    REQUIRE(verifier.VerifyBuffer<wire::QueryResponse>(nullptr));
    const auto *values = flatbuffers::GetRoot<wire::QueryResponse>(query.data.data());
    CHECK(values->request_id() == 22);
    CHECK(values->status() == wire::StatusCode_Ok);
    REQUIRE(values->responses() != nullptr);
    REQUIRE(values->responses()->size() == 1);
    const auto *knob = values->responses()->Get(0)->knob_as_CPUPowerKnob();
    REQUIRE(knob != nullptr);
    CHECK(knob->value() == 100.0F);
    CHECK(knob->device()->uuid().high() == 0xC0C0C0C0C0C0C0C0ULL);

    controller->Stop();
    controller->Join();
    REQUIRE(nst_gateway_stop(gateway.get()) == NST_GATEWAY_STATUS_OK);
    REQUIRE(nst_gateway_wait(gateway.get()) == NST_GATEWAY_STATUS_OK);
}
