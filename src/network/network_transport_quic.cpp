// SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include "network_transport_quic.h"
#include <algorithm>
#include <array>
#include <cctype>
#include <cstring>
#include <fstream>
#include <iterator>
#include <limits>
#include <new>
#include <string_view>
#include <system_error>
#include <type_traits>
#include <utility>
#include <vector>
#include "nst_defs.h"
#include "socket.h"
#include "stream_record_parser.h"
#include "throw_error.h"



namespace nst
{

constexpr std::string_view QUIC_ALPN = "nst-quic-v1";
static_assert(QUIC_ALPN.size() == 11, "QUIC ALPN storage must match nst-quic-v1");
constexpr std::chrono::milliseconds INITIAL_RECONNECT_DELAY(100);
constexpr std::chrono::milliseconds MAXIMUM_RECONNECT_DELAY(5000);


struct NetworkTransportQUIC::Connection
{
    std::vector<std::vector<uint8_t>> trustAnchors;
    HQUIC handle = nullptr;
    uint64_t id = 0;
    int sends = 0;
    bool accepted = false;
    bool connected = false;
    bool datagram_known = false;
    bool datagram_enabled = false;
    bool shutdown_complete = false;
    bool close_when_idle = false;
    bool announced = false;
    bool stop_sent = false;
    bool reconnect = false;
    bool established = false;                     ///< the connect role counted this connection's TLS handshake
    uint64_t max_send_length = 0;
    uint64_t queued = 0;                          ///< bytes of sends not yet completed
    HQUIC stream = nullptr;                       ///< stream mode; closed with the connection
    bool stream_ready = false;                    ///< the container header went out; payload records may follow
    std::unique_ptr<StreamRecordParser> received; ///< the peer's direction of the stream
};


// One allocation holds the context and, behind it, the bytes MsQuic refers to until the send completes
struct NetworkTransportQUIC::SendContext
{
    QUIC_BUFFER buffer{};
    HQUIC connection = nullptr;
    uint64_t connection_id = 0;
    uint64_t size = 0; ///< bytes counted against the connection's queue
    bool released = false;

    // Nothing to destroy: the storage is freed as it was allocated
    static void Destroy(SendContext *send) noexcept
    {
        static_assert(std::is_trivially_destructible_v<SendContext>, "Destroy frees the storage without running a destructor");
        ::operator delete(send);
    }

    using Pointer = std::unique_ptr<SendContext, void (*)(SendContext *) noexcept>;

    static Pointer Create(const uint8_t *data, uint32_t size)
    {
        Pointer send(new (::operator new(sizeof(SendContext) + size)) SendContext(), &Destroy);
        auto *bytes = reinterpret_cast<uint8_t *>(send.get() + 1);
        if(size != 0)
            std::memcpy(bytes, data, size);
        send->buffer.Buffer = bytes;
        send->buffer.Length = size;
        return send;
    }
};


static bool terminal_send_state(QUIC_DATAGRAM_SEND_STATE state)
{
    switch(state)
    {
    case QUIC_DATAGRAM_SEND_LOST_DISCARDED:
    case QUIC_DATAGRAM_SEND_CANCELED:
    case QUIC_DATAGRAM_SEND_ACKNOWLEDGED:
    case QUIC_DATAGRAM_SEND_ACKNOWLEDGED_SPURIOUS:
        return true;
    default:
        return false;
    }
}


static std::string status_text(QUIC_STATUS status)
{
    return fmt::format("0x{:08x}", static_cast<uint32_t>(status));
}


static void check_status(QUIC_STATUS status, const std::string &action)
{
    if(QUIC_FAILED(status))
        throw_error("{} failed with {}", action, status_text(status));
}


struct ResolvedPeer
{
    QUIC_ADDR address{};
    QUIC_ADDRESS_FAMILY family = QUIC_ADDRESS_FAMILY_UNSPEC;
    std::string description;
};


static std::vector<ResolvedPeer> resolve_peers(const network::Endpoint &endpoint, bool passive, std::string &error)
{
    const network::AddressInfo addresses = network::resolve(endpoint, SOCK_DGRAM, passive, error);
    if(!addresses)
        return {};

    std::vector<ResolvedPeer> resolved;
    for(const addrinfo *candidate = addresses.get(); candidate != nullptr; candidate = candidate->ai_next)
    {
        if((candidate->ai_family != AF_INET && candidate->ai_family != AF_INET6) || candidate->ai_addrlen > sizeof(QUIC_ADDR))
            continue;
        ResolvedPeer peer;
        std::memcpy(&peer.address, candidate->ai_addr, candidate->ai_addrlen);
        peer.family = static_cast<QUIC_ADDRESS_FAMILY>(candidate->ai_family);
        peer.description = network::format_endpoint(network::numeric_endpoint(candidate->ai_addr, candidate->ai_addrlen).host, endpoint.port);
        resolved.push_back(std::move(peer));
    }
    if(resolved.empty())
        error = "QUIC endpoint " + network::format_endpoint(endpoint.host, endpoint.port) + " has no usable address";
    return resolved;
}


static std::vector<uint8_t> base64_decode(std::string_view text)
{
    constexpr std::string_view ALPHABET = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::vector<uint8_t> decoded;
    uint32_t bits = 0;
    int count = 0;
    for(const char c : text.substr(0, text.find('=')))
    {
        if(std::isspace(static_cast<unsigned char>(c)))
            continue;
        const size_t value = ALPHABET.find(c);
        if(value == std::string_view::npos)
            throw_error("CA file holds a certificate with invalid base64");
        bits = (bits << 6) | static_cast<uint32_t>(value);
        count += 6;
        if(count >= 8)
        {
            count -= 8;
            decoded.push_back(static_cast<uint8_t>(bits >> count));
        }
    }
    return decoded;
}


std::vector<std::vector<uint8_t>> pem_certificates(std::string_view text)
{
    constexpr std::string_view BEGIN = "-----BEGIN CERTIFICATE-----";
    constexpr std::string_view END = "-----END CERTIFICATE-----";
    std::vector<std::vector<uint8_t>> certificates;
    for(size_t begin = text.find(BEGIN); begin != std::string_view::npos; begin = text.find(BEGIN, begin))
    {
        begin += BEGIN.size();
        const size_t end = text.find(END, begin);
        if(end == std::string_view::npos)
            throw_error("CA file holds an unterminated certificate");
        certificates.push_back(base64_decode(text.substr(begin, end - begin)));
        begin = end + END.size();
    }
    return certificates;
}


namespace der
{

constexpr uint8_t INTEGER = 0x02;
constexpr uint8_t OBJECT_IDENTIFIER = 0x06;
constexpr uint8_t SEQUENCE = 0x30;
constexpr uint8_t SET = 0x31;
constexpr uint8_t CONTEXT_0 = 0xA0;

/// One DER element whose content spans [content, end) of the enclosing buffer
struct Element
{
    uint8_t tag = 0;
    size_t content = 0;
    size_t end = 0;
};

}


// Reads the element at offset, which must end within limit. Only single-byte tags occur in PKCS#7.
static bool read_der(const uint8_t *data, size_t limit, size_t offset, uint8_t tag, der::Element &element)
{
    if(offset >= limit || limit - offset < 2 || data[offset] != tag)
        return false;
    size_t length = data[offset + 1];
    size_t position = offset + 2;
    if((length & 0x80U) != 0)
    {
        const size_t bytes = length & 0x7FU;
        if(bytes == 0 || bytes > sizeof(size_t) || limit - position < bytes)
            return false;
        length = 0;
        for(size_t index = 0; index < bytes; ++index)
        {
            if(length > (std::numeric_limits<size_t>::max() >> 8))
                return false;
            length = (length << 8) | data[position + index];
        }
        position += bytes;
    }
    if(limit - position < length)
        return false;
    element = der::Element{ tag, position, position + length };
    return true;
}


std::vector<uint8_t> last_pkcs7_certificate(const uint8_t *data, size_t size)
{
    // ContentInfo { contentType, [0] EXPLICIT SignedData { version, digestAlgorithms, contentInfo, [0] IMPLICIT certificates } }
    der::Element content_info;
    der::Element element;
    der::Element signed_data;
    if(data == nullptr || !read_der(data, size, 0, der::SEQUENCE, content_info) || !read_der(data, content_info.end, content_info.content, der::OBJECT_IDENTIFIER, element)
        || !read_der(data, content_info.end, element.end, der::CONTEXT_0, element) || !read_der(data, element.end, element.content, der::SEQUENCE, signed_data))
        return {};
    size_t offset = signed_data.content;
    for(const uint8_t tag : std::array<uint8_t, 4>{ der::INTEGER, der::SET, der::SEQUENCE, der::CONTEXT_0 })
    {
        if(!read_der(data, signed_data.end, offset, tag, element))
            return {};
        offset = element.end;
    }
    const der::Element certificates = element;
    size_t last = certificates.end;
    for(offset = certificates.content; offset < certificates.end; offset = element.end)
    {
        if(!read_der(data, certificates.end, offset, der::SEQUENCE, element))
            return {};
        last = offset;
    }
    if(last == certificates.end)
        return {};
    return std::vector<uint8_t>(data + last, data + element.end);
}


static std::vector<std::vector<uint8_t>> read_trust_anchors(const std::string &path)
{
    if(path.empty())
        return {};
    std::ifstream file(path, std::ios::binary);
    if(!file)
        throw_error("cannot open QUIC CA file '{}'", path);
    const std::string text{ std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>() };
    if(file.bad())
        throw_error("cannot read QUIC CA file '{}'", path);
    std::vector<std::vector<uint8_t>> anchors = pem_certificates(text);
    if(anchors.empty())
        throw_error("QUIC CA file '{}' holds no PEM certificate", path);
    return anchors;
}


QuicEndpoint parse_quic_endpoint(const network::Uri &uri)
{
    if(uri.scheme != "quic")
        throw_error("QUIC endpoint URI scheme must be quic");

    QuicEndpoint result{
        network::Role::CONNECT, network::Endpoint{ uri.host, uri.port },
         QuicTlsConfig{}
    };
    std::vector<std::string_view> seen;
    for(const std::string_view option : network::split_query(uri.query))
    {
        if(option.empty())
            throw_error("QUIC URI query contains an empty option");

        const size_t separator = option.find('=');
        const std::string_view key = option.substr(0, separator);
        if(std::find(seen.begin(), seen.end(), key) != seen.end())
            throw_error("invalid QUIC URI option '{}': specified more than once", key);
        seen.push_back(key);

        if(key == "listen")
        {
            if(separator != std::string_view::npos)
                throw_error("invalid QUIC URI option 'listen': takes no value");
            result.role = network::Role::LISTEN;
            continue;
        }
        if(separator == std::string_view::npos)
            throw_error("invalid QUIC URI option '{}': requires a value", key);
        const std::string_view raw = option.substr(separator + 1);
        if(key == "ca")
            result.tls.ca_path = network::percent_decode(key, raw);
        else if(key == "cert")
            result.tls.certificate_path = network::percent_decode(key, raw);
        else if(key == "key")
            result.tls.private_key_path = network::percent_decode(key, raw);
        else if(key == "server_name")
            result.tls.server_name = network::percent_decode(key, raw);
        else if(key == "mode" && (raw == "stream" || raw == "datagram"))
            result.stream = raw == "stream";
        else if(key == "mode")
            throw_error("invalid QUIC URI option 'mode': expected stream or datagram");
        else
            throw_error("invalid QUIC URI option '{}'", key);
    }
    if(result.role == network::Role::CONNECT && result.endpoint.host.empty())
        throw_error("quic endpoint URI requires a host; add listen to accept connections on all interfaces");
    return result;
}


NetworkTransportQUIC::NetworkTransportQUIC(QuicEndpoint endpoint, NetworkHandlers handlers)
    : _endpoint(std::move(endpoint))
    , _handlers(std::move(handlers))
    , _description(network::format_endpoint(_endpoint.endpoint.host, _endpoint.endpoint.port))
    , _tls(_endpoint.tls)
{
    std::copy(QUIC_ALPN.begin(), QUIC_ALPN.end(), _alpn.begin());
}


NetworkTransportQUIC::~NetworkTransportQUIC()
{
    NetworkTransportQUIC::Stop();
    NetworkTransportQUIC::Join();
    CleanupApi();
}


void NetworkTransportQUIC::SetTls(QuicTlsConfig tls)
{
    ValidateTls(tls);
    std::scoped_lock lock(_mutex);
    if(_started)
        throw_error("QUIC TLS cannot be changed after the transport has started");
    _tls = std::move(tls);
}


void NetworkTransportQUIC::ValidateTls(const QuicTlsConfig &tls) const
{
    if(tls.certificate_path.empty() != tls.private_key_path.empty())
        throw_error("QUIC certificate and private key must both be set or both be empty");
    if(_endpoint.role == network::Role::LISTEN && tls.certificate_path.empty())
        throw_error("QUIC listen endpoint requires a certificate and private key");
}


uint64_t NetworkTransportQUIC::LimitLocked() const
{
    if(_endpoint.stream)
        return _packetSizeSet ? _packetSize : DEFAULT_PACKET_SIZE;
    uint64_t negotiated = 0;
    for(const auto &entry : _connections)
    {
        const Connection &connection = *entry.second;
        if(!connection.connected || !connection.datagram_enabled || connection.shutdown_complete)
            continue;
        negotiated = negotiated == 0 ? connection.max_send_length : std::min(negotiated, connection.max_send_length);
    }

    const uint64_t requested = _packetSizeSet ? _packetSize : DEFAULT_PACKET_SIZE;
    if(negotiated == 0)
        return _packetSizeSet ? _packetSize : DEFAULT_PACKET_SIZE;
    return std::min(requested, negotiated);
}


uint64_t NetworkTransportQUIC::ConfiguredPacketSize() const
{
    std::scoped_lock lock(_mutex);
    return _packetSizeSet ? _packetSize : 0;
}


bool NetworkTransportQUIC::Listening() const
{
    return _endpoint.role == network::Role::LISTEN;
}


uint64_t NetworkTransportQUIC::GetPacketSize() const
{
    std::scoped_lock lock(_mutex);
    return LimitLocked();
}


void NetworkTransportQUIC::SetPacketSize(uint64_t packet_size)
{
    // A stream has no datagram limit; its connection's send queue bounds what one dispatch may hold
    if(_endpoint.stream && packet_size != 0)
    {
        std::scoped_lock lock(_mutex);
        _packetSize = packet_size;
        _packetSizeSet = true;
        return;
    }
    if(packet_size == 0 || packet_size > MAX_PACKET_SIZE)
        throw_error("packet size {} is outside the QUIC datagram range 1..{}", packet_size, MAX_PACKET_SIZE);

    std::scoped_lock lock(_mutex);
    uint64_t negotiated = 0;
    for(const auto &entry : _connections)
    {
        const Connection &connection = *entry.second;
        if(connection.connected && connection.datagram_enabled && connection.max_send_length != 0)
            negotiated = negotiated == 0 ? connection.max_send_length : std::min(negotiated, connection.max_send_length);
    }
    if(negotiated != 0 && packet_size > negotiated)
        throw_error("packet size {} exceeds QUIC MaxSendLength {}", packet_size, negotiated);
    _packetSize = packet_size;
    _packetSizeSet = true;
}


void NetworkTransportQUIC::ValidateSend(uint64_t size) const
{
    if(size > LimitLocked())
        throw_error("packet too large: (size: {}, expected: {})", size, LimitLocked());
}


bool NetworkTransportQUIC::ReadyLocked(const Connection &connection) const
{
    if(!connection.connected || connection.shutdown_complete || connection.close_when_idle)
        return false;
    return _endpoint.stream ? connection.stream_ready : connection.datagram_enabled;
}


// The first time a connection becomes ready it is announced, and the reconnect backoff restarts
bool NetworkTransportQUIC::AnnounceLocked(Connection &connection, std::string &log)
{
    if(connection.announced || !ReadyLocked(connection))
        return false;
    connection.announced = true;
    _backoff = INITIAL_RECONNECT_DELAY;
    log = "QUIC " + _description + (_endpoint.stream ? " is ready with stream mode" : " is ready with MaxSendLength " + std::to_string(connection.max_send_length));
    return true;
}


NetworkTransportQUIC::Connection *NetworkTransportQUIC::FindStreamLocked(HQUIC stream)
{
    for(const auto &entry : _connections)
    {
        if(entry.second->stream == stream)
            return entry.second.get();
    }
    return nullptr;
}


// Claims queue space and pins the connection handle for one send; false when the peer cannot take it now
bool NetworkTransportQUIC::Reserve(HQUIC connection, uint64_t connection_id, SendContext &send, HQUIC &stream)
{
    bool full = false;
    {
        std::scoped_lock lock(_mutex);
        const auto found = _connections.find(connection);
        if(found == _connections.end() || found->second->id != connection_id)
            return false;
        Connection &state = *found->second;
        if(!ReadyLocked(state) || (!_endpoint.stream && send.size > state.max_send_length))
            return false;
        full = send.size > MAXIMUM_QUEUED_BYTES - state.queued;
        if(!full)
        {
            state.queued += send.size;
            state.sends += 1;
            stream = state.stream;
            send.connection = connection;
            send.connection_id = connection_id;
        }
    }
    if(full)
        Log("QUIC " + _description + " dropped a send because the QUIC send queue reached 4 MiB");
    return !full;
}


bool NetworkTransportQUIC::SendDatagram(HQUIC connection, uint64_t connection_id, const uint8_t *data, uint64_t size)
{
    if(size > std::numeric_limits<uint32_t>::max())
        return false;

    SendContext::Pointer send = SendContext::Create(data, static_cast<uint32_t>(size));
    send->size = size;
    HQUIC stream = nullptr;
    if(!Reserve(connection, connection_id, *send, stream))
        return false;

    // The callback may run before this call returns, so the context is released first.
    SendContext *pending = send.release();
    const QUIC_STATUS status = _api->DatagramSend(connection, &pending->buffer, 1, QUIC_SEND_FLAG_CANCEL_ON_BLOCKED, pending);
    EndSend(connection);
    if(QUIC_FAILED(status))
    {
        DeleteSend(pending);
        return false;
    }
    return true;
}


// Every stream began with its container header, so only the payload records follow.
bool NetworkTransportQUIC::SendOnStream(HQUIC connection, uint64_t connection_id, const uint8_t *data, uint64_t size)
{
    const uint64_t records = size - sizeof(ContainerHeader);
    if(records > std::numeric_limits<uint32_t>::max())
        return false;

    SendContext::Pointer send = SendContext::Create(data + sizeof(ContainerHeader), static_cast<uint32_t>(records));
    send->size = records;
    HQUIC stream = nullptr;
    if(!Reserve(connection, connection_id, *send, stream))
        return false;

    // Without send buffering MsQuic keeps referring to the buffer until SEND_COMPLETE frees the context.
    SendContext *pending = send.release();
    const QUIC_STATUS status = _api->StreamSend(stream, &pending->buffer, 1, QUIC_SEND_FLAG_NONE, pending);
    if(QUIC_FAILED(status))
    {
        Log("QUIC " + _description + " stream send failed with " + status_text(status));
        Abandon(connection);
    }
    EndSend(connection);
    if(QUIC_FAILED(status))
    {
        DeleteSend(pending);
        return false;
    }
    return true;
}


bool NetworkTransportQUIC::SendContainer(const NetworkPeer *peer, const uint8_t *data, uint64_t size)
{
    struct Target
    {
        HQUIC connection = nullptr;
        uint64_t id = 0;
    };
    const auto send = [this, data, size](const Target &target)
    { return _endpoint.stream ? SendOnStream(target.connection, target.id, data, size) : SendDatagram(target.connection, target.id, data, size); };

    if(peer != nullptr)
    {
        Target target;
        {
            std::scoped_lock lock(_mutex);
            if(size > LimitLocked())
                return false;
            for(const auto &entry : _connections)
            {
                if(entry.second->id == peer->connection)
                    target = Target{ entry.first, entry.second->id };
            }
        }
        if(target.connection == nullptr)
            return false;
        return send(target);
    }

    std::vector<Target> targets;
    {
        std::scoped_lock lock(_mutex);
        ValidateSend(size);
        for(const auto &entry : _connections)
        {
            if(ReadyLocked(*entry.second))
                targets.push_back(Target{ entry.first, entry.second->id });
        }
    }
    if(targets.empty())
        throw std::system_error(ENOTCONN, std::generic_category(), "QUIC " + _description + " has no connected peer");

    size_t delivered = 0;
    for(const Target &target : targets)
        delivered += send(target) ? 1 : 0;
    if(delivered == 0)
        throw std::system_error(EIO, std::generic_category(), "QUIC " + _description + " send failed");
    return true;
}


void NetworkTransportQUIC::EndSend(HQUIC connection)
{
    HQUIC stream = nullptr;
    {
        std::scoped_lock lock(_mutex);
        const auto found = _connections.find(connection);
        if(found == _connections.end())
            return;
        Connection &state = *found->second;
        if(state.sends > 0)
            state.sends -= 1;
        if(!state.close_when_idle || state.sends != 0)
            return;
        stream = state.stream;
        _connections.erase(found);
    }
    if(_api != nullptr)
    {
        if(stream != nullptr)
            _api->StreamClose(stream);
        _api->ConnectionClose(connection);
    }
    WakeWaiters();
}


void NetworkTransportQUIC::DeleteSend(SendContext *send)
{
    if(send == nullptr)
        return;
    bool release = false;
    {
        std::scoped_lock lock(_mutex);
        release = !send->released;
        send->released = true;
        const auto found = _connections.find(send->connection);
        if(release && found != _connections.end() && found->second->id == send->connection_id)
            found->second->queued -= send->size;
    }
    if(release)
        SendContext::Destroy(send);
}


void NetworkTransportQUIC::Forget(HQUIC connection)
{
    std::scoped_lock lock(_mutex);
    _connections.erase(connection);
    WakeWaiters();
}


void NetworkTransportQUIC::Retire(HQUIC connection)
{
    HQUIC stream = nullptr;
    bool closed = false;
    {
        std::scoped_lock lock(_mutex);
        const auto found = _connections.find(connection);
        if(found == _connections.end())
            return;
        Connection &state = *found->second;
        state.connected = false;
        state.datagram_enabled = false;
        state.stream_ready = false;
        state.shutdown_complete = true;
        state.close_when_idle = true;
        // A send still holds the handle; EndSend closes it. The connect thread waits for the shutdown itself.
        closed = state.sends == 0;
        if(closed)
        {
            stream = state.stream;
            _connections.erase(found);
        }
    }
    if(closed && _api != nullptr)
    {
        if(stream != nullptr)
            _api->StreamClose(stream);
        _api->ConnectionClose(connection);
    }
    WakeWaiters();
}


// Ends a connection whose stream broke. Callers run in its callbacks or hold a send on it, so the handle is valid.
void NetworkTransportQUIC::Abandon(HQUIC connection)
{
    bool shutdown = false;
    {
        std::scoped_lock lock(_mutex);
        const auto found = _connections.find(connection);
        if(found == _connections.end())
            return;
        Connection &state = *found->second;
        state.stream_ready = false;
        if(_endpoint.role == network::Role::CONNECT)
            state.reconnect = true; // RunConnect shuts the connection down and starts a new one
        else if(!state.stop_sent && !state.shutdown_complete)
        {
            state.stop_sent = true;
            shutdown = true;
        }
    }
    WakeWaiters();
    if(shutdown)
        _api->ConnectionShutdown(connection, QUIC_CONNECTION_SHUTDOWN_FLAG_NONE, 0);
}


void NetworkTransportQUIC::WakeWaiters()
{
    _wakeups.fetch_add(1);
    _condition.notify_all();
}


void NetworkTransportQUIC::Log(const std::string &message) const
{
    if(_handlers.log)
        _handlers.log(message);
}


void NetworkTransportQUIC::InitializeApi()
{
    const QUIC_API_TABLE *api = nullptr;
    check_status(MsQuicOpen2(&api), "MsQuicOpen2");
    {
        std::scoped_lock lock(_mutex);
        _api = api;
    }

    HQUIC registration = nullptr;
    const QUIC_REGISTRATION_CONFIG registration_config{ "libnst", QUIC_EXECUTION_PROFILE_LOW_LATENCY };
    check_status(api->RegistrationOpen(&registration_config, &registration), "MsQuic RegistrationOpen");
    {
        std::scoped_lock lock(_mutex);
        _registration = registration;
    }

    HQUIC configuration = OpenConfiguration();
    {
        std::scoped_lock lock(_mutex);
        _configuration = configuration;
    }
    LoadCredentials(configuration, _tls);
    std::vector<std::vector<uint8_t>> anchors = read_trust_anchors(_tls.ca_path);
    std::scoped_lock lock(_mutex);
    _trustAnchors = std::move(anchors);
}


HQUIC NetworkTransportQUIC::OpenConfiguration()
{
    QUIC_SETTINGS settings{};
    settings.DatagramReceiveEnabled = _endpoint.stream ? FALSE : TRUE;
    settings.IsSet.DatagramReceiveEnabled = TRUE;
    if(_endpoint.stream)
    {
        // Retain sent buffers until acknowledged so the queue limit also bounds data waiting on flow control
        settings.SendBufferingEnabled = FALSE;
        settings.IsSet.SendBufferingEnabled = TRUE;
        if(_endpoint.role == network::Role::LISTEN)
        {
            settings.PeerBidiStreamCount = 1;
            settings.IsSet.PeerBidiStreamCount = TRUE;
        }
    }
    QUIC_BUFFER alpn{ static_cast<uint32_t>(_alpn.size()), _alpn.data() };
    HQUIC configuration = nullptr;
    check_status(_api->ConfigurationOpen(_registration, &alpn, 1, &settings, sizeof(settings), nullptr, &configuration), "MsQuic ConfigurationOpen");
    return configuration;
}


void NetworkTransportQUIC::LoadCredentials(HQUIC configuration, const QuicTlsConfig &tls)
{
    QUIC_CREDENTIAL_CONFIG credentials{};
    QUIC_CERTIFICATE_FILE certificate{};
    uint32_t flags = QUIC_CREDENTIAL_FLAG_USE_TLS_BUILTIN_CERTIFICATE_VALIDATION;
    if(_endpoint.role == network::Role::CONNECT)
        flags |= QUIC_CREDENTIAL_FLAG_CLIENT;
    // MsQuic adds the CA file to the system roots; TrustedChain then requires the verified chain to end at that CA
    if(!tls.ca_path.empty())
        flags |= QUIC_CREDENTIAL_FLAG_SET_CA_CERTIFICATE_FILE | QUIC_CREDENTIAL_FLAG_INDICATE_CERTIFICATE_RECEIVED | QUIC_CREDENTIAL_FLAG_USE_PORTABLE_CERTIFICATES;
    if(_endpoint.role == network::Role::LISTEN && !tls.ca_path.empty())
        flags |= QUIC_CREDENTIAL_FLAG_REQUIRE_CLIENT_AUTHENTICATION;
    credentials.Flags = static_cast<QUIC_CREDENTIAL_FLAGS>(flags);
    if(!tls.ca_path.empty())
        credentials.CaCertificateFile = tls.ca_path.c_str();
    if(tls.certificate_path.empty())
        credentials.Type = QUIC_CREDENTIAL_TYPE_NONE;
    else
    {
        certificate.PrivateKeyFile = tls.private_key_path.c_str();
        certificate.CertificateFile = tls.certificate_path.c_str();
        credentials.Type = QUIC_CREDENTIAL_TYPE_CERTIFICATE_FILE;
        credentials.CertificateFile = &certificate;
    }
    check_status(_api->ConfigurationLoadCredential(configuration, &credentials), "MsQuic ConfigurationLoadCredential");
}


// With portable certificates, chain is the DER PKCS#7 of the chain MsQuic already verified, ending at its trust anchor
bool NetworkTransportQUIC::TrustedChain(HQUIC connection, const QUIC_BUFFER *chain) const
{
    if(chain == nullptr || chain->Buffer == nullptr)
        return false;
    const std::vector<uint8_t> anchor = last_pkcs7_certificate(chain->Buffer, chain->Length);
    if(anchor.empty())
        return false;
    std::scoped_lock lock(_mutex);
    const auto found = _connections.find(connection);
    if(found == _connections.end())
        return false;
    const auto &anchors = found->second->trustAnchors;
    return std::find(anchors.begin(), anchors.end(), anchor) != anchors.end();
}


HQUIC NetworkTransportQUIC::AcquireConfiguration(HQUIC connection)
{
    std::scoped_lock lock(_mutex);
    _connections.at(connection)->trustAnchors = _trustAnchors;
    ++_configurationUsers;
    return _configuration;
}


void NetworkTransportQUIC::ReleaseConfiguration()
{
    std::scoped_lock lock(_mutex);
    --_configurationUsers;
    WakeWaiters();
}


void NetworkTransportQUIC::ReplaceTls(QuicTlsConfig tls)
{
    ValidateTls(tls);
    {
        std::scoped_lock lock(_mutex);
        if(!_started || _endpoint.role != network::Role::LISTEN || _api == nullptr || _registration == nullptr || _configuration == nullptr)
            throw_error("QUIC TLS cannot be changed after the transport has started");
    }

    // MsQuic overwrites SecurityConfig without freeing the previous one.
    HQUIC opened = OpenConfiguration();
    struct CloseConfiguration
    {
        const QUIC_API_TABLE *api;
        HQUIC configuration;
        CloseConfiguration(const CloseConfiguration &) = delete;
        CloseConfiguration &operator=(const CloseConfiguration &) = delete;
        ~CloseConfiguration()
        {
            if(configuration != nullptr)
                api->ConfigurationClose(configuration);
        }
    };
    CloseConfiguration opened_guard{ _api, opened };
    LoadCredentials(opened, tls);
    std::vector<std::vector<uint8_t>> anchors = read_trust_anchors(tls.ca_path);

    HQUIC previous = nullptr;
    {
        std::unique_lock lock(_mutex);
        _condition.wait(lock, [this] { return _configurationUsers == 0; });
        previous = _configuration;
        _configuration = opened;
        _trustAnchors = std::move(anchors);
        _tls = std::move(tls);
    }
    opened_guard.configuration = nullptr;
    _api->ConfigurationClose(previous);
}


void NetworkTransportQUIC::CleanupApi() noexcept
{
    if(_api == nullptr)
        return;
    if(_listener != nullptr)
    {
        _api->ListenerClose(_listener);
        _listener = nullptr;
    }
    if(_configuration != nullptr)
    {
        _api->ConfigurationClose(_configuration);
        _configuration = nullptr;
    }
    if(_registration != nullptr)
    {
        _api->RegistrationClose(_registration);
        _registration = nullptr;
    }
    MsQuicClose(_api);
    _api = nullptr;
}


void NetworkTransportQUIC::Start()
{
    {
        std::scoped_lock lock(_mutex);
        if(_started)
            throw std::system_error(EALREADY, std::generic_category(), "QUIC transport has already been started");
        if(_stopRequested)
            return;
        ValidateTls(_tls);
        _started = true;
    }

    try
    {
        InitializeApi();
        if(StopRequested())
        {
            Stop();
            Join();
            return;
        }
        if(_endpoint.role != network::Role::LISTEN)
        {
            _thread = std::thread([this] { Run(); });
            if(StopRequested())
            {
                Stop();
                Join();
            }
            return;
        }

        QUIC_BUFFER alpn{ static_cast<uint32_t>(_alpn.size()), _alpn.data() };
        HQUIC listener = nullptr;
        check_status(_api->ListenerOpen(_registration, &ListenerCallback, this, &listener), "MsQuic ListenerOpen");
        {
            std::scoped_lock lock(_mutex);
            _listener = listener;
        }

        QUIC_ADDR wildcard{};
        wildcard.Ip.sa_family = QUIC_ADDRESS_FAMILY_UNSPEC;
        wildcard.Ipv4.sin_port = htons(_endpoint.endpoint.port);
        const QUIC_ADDR *local_address = &wildcard;
        ResolvedPeer resolved;
        if(!_endpoint.endpoint.host.empty())
        {
            std::string error;
            const std::vector<ResolvedPeer> peers = resolve_peers(_endpoint.endpoint, true, error);
            if(peers.empty())
                throw_error("{}", error);
            resolved = peers.front();
            local_address = &resolved.address;
        }
        check_status(_api->ListenerStart(_listener, &alpn, 1, local_address), "MsQuic ListenerStart");

        QUIC_ADDR bound{};
        uint32_t bound_size = sizeof(bound);
        check_status(_api->GetParam(_listener, QUIC_PARAM_LISTENER_LOCAL_ADDRESS, &bound_size, &bound), "MsQuic listener address query");
        const socklen_t length = bound.Ip.sa_family == AF_INET6 ? sizeof(bound.Ipv6) : sizeof(bound.Ipv4);
        // A wildcard listener keeps the unspecified family, which getnameinfo cannot format; it serves every interface
        const network::BoundAddress bound_address = bound.Ip.sa_family == QUIC_ADDRESS_FAMILY_UNSPEC
            ? network::BoundAddress{ network::Endpoint{ "", ntohs(bound.Ipv4.sin_port) }, AF_UNSPEC }
            : network::BoundAddress{ network::numeric_endpoint(&bound.Ip, length), bound.Ip.sa_family };
        {
            std::scoped_lock lock(_mutex);
            _bound.push_back(bound_address);
        }
        if(StopRequested())
        {
            Stop();
            Join();
        }
    }
    catch(...)
    {
        Stop();
        Join();
        CleanupApi();
        std::scoped_lock lock(_mutex);
        _started = false;
        _stopRequested = false;
        _listenerStopped = false;
        throw;
    }
}


// Resumes after previous; connections added once stop is requested are shut down by the code that adds them.
HQUIC NetworkTransportQUIC::RequestStop(HQUIC &listener, HQUIC previous)
{
    std::scoped_lock lock(_mutex);
    _stopRequested = true;
    if(_api == nullptr)
        return nullptr;
    if(!_listenerStopped && _listener != nullptr)
    {
        listener = _listener;
        _listenerStopped = true;
    }
    for(auto entry = previous == nullptr ? _connections.begin() : _connections.upper_bound(previous); entry != _connections.end(); ++entry)
    {
        Connection &state = *entry->second;
        if(!state.accepted || state.stop_sent || state.close_when_idle || state.shutdown_complete)
            continue;
        state.stop_sent = true;
        state.sends += 1;
        return entry->first;
    }
    return nullptr;
}


// Runs from the destructor, so it takes one connection per pass instead of allocating a list.
void NetworkTransportQUIC::Stop()
{
    HQUIC listener = nullptr;
    HQUIC connection = RequestStop(listener, nullptr);
    WakeWaiters();
    if(listener != nullptr)
        _api->ListenerStop(listener);
    for(; connection != nullptr; connection = RequestStop(listener, connection))
    {
        _api->ConnectionShutdown(connection, QUIC_CONNECTION_SHUTDOWN_FLAG_SILENT, 0);
        EndSend(connection);
    }
}


bool NetworkTransportQUIC::StopRequested() const
{
    std::scoped_lock lock(_mutex);
    return _stopRequested;
}


void NetworkTransportQUIC::Join()
{
    if(_thread.joinable())
        _thread.join();

    std::unique_lock lock(_mutex);
    if(!_stopRequested)
        return;
    _condition.wait(lock, [this] { return _connections.empty() && _callbacks == 0; });
}


NetworkTransportQUIC::CallbackPin::CallbackPin(NetworkTransportQUIC &transport)
    : _transport(transport)
{
    std::scoped_lock lock(_transport._mutex);
    ++_transport._callbacks;
}


// Only Join() waits for the callbacks to end, and only once a stop was requested. A state change
// that another waiter is after wakes it where it is made.
NetworkTransportQUIC::CallbackPin::~CallbackPin()
{
    std::scoped_lock lock(_transport._mutex);
    --_transport._callbacks;
    if(_transport._stopRequested)
        _transport.WakeWaiters();
}


std::vector<network::BoundAddress> NetworkTransportQUIC::Bound() const
{
    std::scoped_lock lock(_mutex);
    return _bound;
}


bool NetworkTransportQUIC::Wait(std::chrono::milliseconds delay)
{
    std::unique_lock lock(_mutex);
    return _condition.wait_for(lock, delay, [this] { return _stopRequested; });
}


void NetworkTransportQUIC::Run()
{
    try
    {
        RunConnect();
    }
    catch(...) // NOSONAR cpp:S2738: handlers may throw any type; exceptions must not escape the worker.
    {
        const std::exception_ptr failure = std::current_exception();
        try
        {
            if(_handlers.failure)
                _handlers.failure(failure);
        }
        catch(...) // NOSONAR cpp:S2738, cpp:S2486: a failed terminal notification cannot escape the worker.
        {
            // The original connection failure has already been passed to the handler.
        }
    }
}


void NetworkTransportQUIC::RunConnect()
{
    while(!Wait(std::chrono::milliseconds(0)))
    {
        std::string error;
        const std::vector<ResolvedPeer> peers = resolve_peers(_endpoint.endpoint, false, error);
        if(peers.empty())
        {
            Log(error + "; retrying");
            std::chrono::milliseconds delay;
            {
                std::scoped_lock lock(_mutex);
                delay = _backoff;
            }
            if(Wait(delay))
                return;
            {
                std::scoped_lock lock(_mutex);
                _backoff = std::min(_backoff * 2, MAXIMUM_RECONNECT_DELAY);
            }
            continue;
        }

        for(const ResolvedPeer &peer : peers)
        {
            if(Wait(std::chrono::milliseconds(0)))
                return;

#ifdef NST_ENABLE_STATISTICS
            AddStatisticsCounter(NST_STATISTICS_CONNECTION_ATTEMPTS);
#endif
            HQUIC connection = nullptr;
            if(QUIC_FAILED(_api->ConnectionOpen(_registration, &ConnectionCallback, this, &connection)))
            {
#ifdef NST_ENABLE_STATISTICS
                AddStatisticsCounter(NST_STATISTICS_CONNECTION_FAILURES);
#endif
                Log("MsQuic ConnectionOpen failed; retrying");
                continue;
            }

            auto state = std::make_unique<Connection>();
            state->handle = connection;
            state->accepted = true;
            {
                std::scoped_lock lock(_mutex);
                state->trustAnchors = _trustAnchors;
                state->id = _nextConnectionId++;
                // Keep the handle alive until ConnectionStart returns. Stop closes only when sends is zero.
                state->sends = 1;
                _connections.emplace(connection, std::move(state));
            }

            const std::string server_name = _tls.server_name.empty() ? _endpoint.endpoint.host : _tls.server_name;
            QUIC_STATUS status = _api->SetParam(connection, QUIC_PARAM_CONN_REMOTE_ADDRESS, sizeof(peer.address), &peer.address);
            if(QUIC_SUCCEEDED(status))
                status = _api->ConnectionStart(connection, _configuration, peer.family, server_name.c_str(), _endpoint.endpoint.port);
            EndSend(connection);
            if(QUIC_FAILED(status))
            {
#ifdef NST_ENABLE_STATISTICS
                AddStatisticsCounter(NST_STATISTICS_CONNECTION_FAILURES);
#endif
                Log("failed to start QUIC connection with " + status_text(status) + "; retrying");
                Retire(connection);
                continue;
            }
            Log("QUIC " + _description + " connecting to " + peer.description);

            bool stop = false;
            bool reconnect = false;
            {
                std::unique_lock lock(_mutex);
                _condition.wait(lock,
                    [this, connection]
                    {
                        const auto found = _connections.find(connection);
                        if(found == _connections.end())
                            return true;
                        return _stopRequested || found->second->reconnect || found->second->shutdown_complete;
                    });
                stop = _stopRequested;
                const auto found = _connections.find(connection);
                if(found != _connections.end())
                    reconnect = found->second->reconnect;
            }
            bool shutdown = false;
            {
                std::scoped_lock lock(_mutex);
                const auto found = _connections.find(connection);
                if((stop || reconnect) && found != _connections.end() && !found->second->stop_sent && !found->second->shutdown_complete)
                {
                    found->second->stop_sent = true;
                    found->second->sends += 1;
                    shutdown = true;
                }
            }
            if(shutdown)
            {
                _api->ConnectionShutdown(connection, QUIC_CONNECTION_SHUTDOWN_FLAG_SILENT, 0);
                EndSend(connection);
            }

            {
                std::unique_lock lock(_mutex);
                _condition.wait(lock, [this, connection] { return _connections.find(connection) == _connections.end(); });
                stop = _stopRequested;
            }
            if(stop)
                return;
        }

        std::chrono::milliseconds delay;
        {
            std::scoped_lock lock(_mutex);
            delay = _backoff;
        }
        if(Wait(delay))
            return;
        {
            std::scoped_lock lock(_mutex);
            _backoff = std::min(_backoff * 2, MAXIMUM_RECONNECT_DELAY);
        }
    }
}


QUIC_STATUS QUIC_API NetworkTransportQUIC::ConnectionCallback(HQUIC connection, void *context, QUIC_CONNECTION_EVENT *event) // NOSONAR cpp:S5008
{
    return static_cast<NetworkTransportQUIC *>(context)->OnConnection(connection, *event);
}


QUIC_STATUS QUIC_API NetworkTransportQUIC::ListenerCallback(HQUIC, void *context, QUIC_LISTENER_EVENT *event) // NOSONAR cpp:S5008
{
    return static_cast<NetworkTransportQUIC *>(context)->OnListener(*event);
}


QUIC_STATUS QUIC_API NetworkTransportQUIC::StreamCallback(HQUIC stream, void *context, QUIC_STREAM_EVENT *event) // NOSONAR cpp:S5008
{
    return static_cast<NetworkTransportQUIC *>(context)->OnStream(stream, *event);
}


QUIC_STATUS NetworkTransportQUIC::OnListener(QUIC_LISTENER_EVENT &event) noexcept
{
    const CallbackPin pin(*this);
    if(event.Type != QUIC_LISTENER_EVENT_NEW_CONNECTION || _api == nullptr)
        return QUIC_STATUS_SUCCESS;

    HQUIC connection = event.NEW_CONNECTION.Connection;
    bool shutdown = false;
    try
    {
        auto state = std::make_unique<Connection>();
        state->handle = connection;
        {
            std::scoped_lock lock(_mutex);
            if(_stopRequested)
                return QUIC_STATUS_CONNECTION_REFUSED;
            state->id = _nextConnectionId++;
            _connections.emplace(connection, std::move(state));
        }
        // cpp:S3630: MsQuic stores the callback as an opaque pointer.
        _api->SetCallbackHandler(connection, reinterpret_cast<void *>(ConnectionCallback), this); // NOSONAR
        // Hold the configuration until MsQuic addrefs it. A reload closes the previous handle.
        const HQUIC configuration = AcquireConfiguration(connection);
        struct Release
        {
            NetworkTransportQUIC &transport;
            Release(const Release &) = delete;
            Release &operator=(const Release &) = delete;
            ~Release()
            {
                transport.ReleaseConfiguration();
            }
        };
        const Release release{ *this };
        const QUIC_STATUS status = _api->ConnectionSetConfiguration(connection, configuration);
        if(QUIC_FAILED(status))
        {
            // Returning an error releases the connection; do not close it again.
            Forget(connection);
            return status;
        }
        {
            std::scoped_lock lock(_mutex);
            const auto found = _connections.find(connection);
            if(found == _connections.end())
                return QUIC_STATUS_SUCCESS;
            if(_stopRequested)
            {
                found->second->stop_sent = true;
                found->second->sends += 1;
                shutdown = true;
            }
            else
                found->second->accepted = true;
        }
    }
    catch(...) // NOSONAR cpp:S2738: a listener callback must not throw into MsQuic.
    {
        Forget(connection);
        if(_handlers.failure)
        {
            try
            {
                _handlers.failure(std::current_exception());
            }
            catch(...) // NOSONAR cpp:S2738, cpp:S2486: a failed terminal notification cannot escape the callback.
            {
                // The original failure has already been passed to the handler.
            }
        }
        return QUIC_STATUS_INTERNAL_ERROR;
    }
    if(shutdown)
    {
        _api->ConnectionShutdown(connection, QUIC_CONNECTION_SHUTDOWN_FLAG_SILENT, 0);
        EndSend(connection);
    }
    return QUIC_STATUS_SUCCESS;
}


QUIC_STATUS NetworkTransportQUIC::OnConnection(HQUIC connection, QUIC_CONNECTION_EVENT &event) noexcept
{
    const CallbackPin pin(*this);
    try
    {
        if(event.Type == QUIC_CONNECTION_EVENT_PEER_CERTIFICATE_RECEIVED)
        {
            if(TrustedChain(connection, static_cast<const QUIC_BUFFER *>(event.PEER_CERTIFICATE_RECEIVED.Chain)))
                return QUIC_STATUS_SUCCESS;
            Log("QUIC peer certificate does not chain to the configured CA on " + _description);
            return QUIC_STATUS_BAD_CERTIFICATE;
        }

        NetworkPeer peer;
        bool announce_up = false;
        bool announce_down = false;
        bool retire = false;
        bool got_datagram = false;
        bool open_stream = false;
        HQUIC accepted_stream = nullptr;
        HQUIC refused_stream = nullptr;
        std::vector<uint8_t> received;
        std::string log;
        SendContext *finished_send = nullptr;

        {
            std::scoped_lock lock(_mutex);
            const auto found = _connections.find(connection);
            if(found == _connections.end())
                return QUIC_STATUS_SUCCESS;
            Connection &state = *found->second;
            peer.connection = state.id;

            switch(event.Type)
            {
            case QUIC_CONNECTION_EVENT_CONNECTED:
                state.connected = true;
#ifdef NST_ENABLE_STATISTICS
                if(_endpoint.role == network::Role::CONNECT && !state.established)
                    AddStatisticsCounter(NST_STATISTICS_CONNECTIONS_ESTABLISHED);
#endif
                state.established = true;
                if(_endpoint.stream)
                    open_stream = _endpoint.role == network::Role::CONNECT;
                else if(state.datagram_known && !state.datagram_enabled)
                {
                    state.reconnect = true;
                    log = "QUIC peer did not negotiate DATAGRAM support on " + _description + "; reconnecting";
                }
                break;
            case QUIC_CONNECTION_EVENT_DATAGRAM_STATE_CHANGED:
                state.datagram_known = true;
                state.datagram_enabled = event.DATAGRAM_STATE_CHANGED.SendEnabled != FALSE;
                state.max_send_length = state.datagram_enabled ? event.DATAGRAM_STATE_CHANGED.MaxSendLength : 0;
                if(!_endpoint.stream && state.connected && !state.datagram_enabled)
                {
                    state.reconnect = true;
                    log = "QUIC peer did not negotiate DATAGRAM support on " + _description + "; reconnecting";
                }
                break;
            case QUIC_CONNECTION_EVENT_DATAGRAM_RECEIVED:
            {
                const QUIC_BUFFER &buffer = *event.DATAGRAM_RECEIVED.Buffer;
                if(buffer.Length != 0)
                    received.assign(buffer.Buffer, buffer.Buffer + buffer.Length);
                got_datagram = true;
                break;
            }
            case QUIC_CONNECTION_EVENT_DATAGRAM_SEND_STATE_CHANGED:
                if(terminal_send_state(event.DATAGRAM_SEND_STATE_CHANGED.State))
                    finished_send = static_cast<SendContext *>(event.DATAGRAM_SEND_STATE_CHANGED.ClientContext);
#ifdef NST_ENABLE_STATISTICS
                if(event.DATAGRAM_SEND_STATE_CHANGED.State == QUIC_DATAGRAM_SEND_LOST_DISCARDED || event.DATAGRAM_SEND_STATE_CHANGED.State == QUIC_DATAGRAM_SEND_CANCELED)
                    AddStatisticsCounter(NST_STATISTICS_ASYNC_SEND_FAILURES);
#endif
                break;
            case QUIC_CONNECTION_EVENT_PEER_STREAM_STARTED:
                // The peer's stream count limit admits one stream; a later one arrives only after the first broke
                if(_endpoint.stream && state.stream == nullptr)
                {
                    state.stream = event.PEER_STREAM_STARTED.Stream;
                    state.received = std::make_unique<StreamRecordParser>();
                    accepted_stream = state.stream;
                }
                else
                    refused_stream = event.PEER_STREAM_STARTED.Stream;
                break;
            case QUIC_CONNECTION_EVENT_SHUTDOWN_INITIATED_BY_TRANSPORT:
                state.connected = false;
                state.datagram_enabled = false;
                state.stream_ready = false;
                log = "QUIC transport shutdown with " + status_text(event.SHUTDOWN_INITIATED_BY_TRANSPORT.Status) + " on " + _description;
                break;
            case QUIC_CONNECTION_EVENT_SHUTDOWN_INITIATED_BY_PEER:
                state.connected = false;
                state.datagram_enabled = false;
                state.stream_ready = false;
                log = "QUIC peer requested shutdown on " + _description;
                break;
            case QUIC_CONNECTION_EVENT_SHUTDOWN_COMPLETE:
                retire = true;
#ifdef NST_ENABLE_STATISTICS
                if(_endpoint.role == network::Role::CONNECT && state.established)
                    AddStatisticsCounter(NST_STATISTICS_CONNECTIONS_CLOSED);
                else if(_endpoint.role == network::Role::CONNECT && !_stopRequested)
                    AddStatisticsCounter(NST_STATISTICS_CONNECTION_FAILURES);
#endif
                if(state.announced)
                {
                    state.announced = false;
                    announce_down = true;
                }
                break;
            default:
                break;
            }

            announce_up = AnnounceLocked(state, log);
        }

        if(finished_send != nullptr)
            DeleteSend(finished_send);
        // The events of single datagrams change nothing a waiter is after
        if(retire)
            Retire(connection);
        else if(event.Type != QUIC_CONNECTION_EVENT_DATAGRAM_SEND_STATE_CHANGED && event.Type != QUIC_CONNECTION_EVENT_DATAGRAM_RECEIVED)
            WakeWaiters();
        if(!log.empty())
            Log(log);
        if(announce_up && _handlers.connection)
            _handlers.connection(peer, true);
        if(announce_down && _handlers.connection)
            _handlers.connection(peer, false);
        if(open_stream)
            StartStream(connection);
        if(accepted_stream != nullptr || refused_stream != nullptr)
        {
            const HQUIC stream = accepted_stream != nullptr ? accepted_stream : refused_stream;
            // cpp:S3630: MsQuic stores the callback as an opaque pointer.
            _api->SetCallbackHandler(stream, reinterpret_cast<void *>(StreamCallback), this); // NOSONAR
            if(accepted_stream != nullptr)
                StreamStarted(stream);
            else
                _api->StreamShutdown(stream, QUIC_STREAM_SHUTDOWN_FLAG_ABORT, 0);
        }
        if(got_datagram)
        {
            // Count every received QUIC datagram, including empty and rejected containers.
#ifdef NST_ENABLE_STATISTICS
            AddStatisticsCounter(NST_STATISTICS_TOTAL_DATAGRAMS);
#endif
            if(IsContainer(received.data(), received.size()))
            {
                if(_handlers.receive)
                {
                    for(size_t cursor = sizeof(ContainerHeader); cursor < received.size();)
                    {
                        PayloadHeader header{};
                        std::memcpy(&header, received.data() + cursor, sizeof(header));
                        cursor += sizeof(header);
                        _handlers.receive(peer, header.iana_id, header.payload_type_id, received.data() + cursor, header.payload_size);
                        cursor += header.payload_size;
                    }
                }
            }
            else
            {
#ifdef NST_ENABLE_STATISTICS
                AddStatisticsCounter(NST_STATISTICS_INVALID_DATAGRAMS);
#endif
                if(!received.empty())
                    Log("QUIC " + _description + " dropped a datagram that is not a NST container");
            }
        }
    }
    catch(...) // NOSONAR cpp:S2738: a connection callback must not throw into MsQuic.
    {
        Fail();
    }
    return QUIC_STATUS_SUCCESS;
}


// The connect role opens the connection's one stream once TLS is up
void NetworkTransportQUIC::StartStream(HQUIC connection)
{
    HQUIC stream = nullptr;
    QUIC_STATUS status = _api->StreamOpen(connection, QUIC_STREAM_OPEN_FLAG_NONE, &StreamCallback, this, &stream);
    if(QUIC_SUCCEEDED(status))
    {
        {
            std::scoped_lock lock(_mutex);
            const auto found = _connections.find(connection);
            if(found != _connections.end())
            {
                found->second->stream = stream;
                found->second->received = std::make_unique<StreamRecordParser>();
            }
        }
        // START_COMPLETE may run inline, so no lock is held here
        status = _api->StreamStart(stream, QUIC_STREAM_START_FLAG_FAIL_BLOCKED);
    }
    if(QUIC_FAILED(status))
    {
        Log("QUIC stream start failed with " + status_text(status) + " on " + _description);
        Abandon(connection);
    }
}


// Sends this direction's container header, after which the connection is ready for payload records
void NetworkTransportQUIC::StreamStarted(HQUIC stream)
{
    ContainerHeader container{};
    std::memcpy(container.identifier, NST_CONTAINER_ID.data(), NST_CONTAINER_ID.size());
    container.container_version = CONTAINER_VERSION;
    SendContext::Pointer header = SendContext::Create(reinterpret_cast<const uint8_t *>(&container), sizeof(container));
    HQUIC connection = nullptr;
    {
        std::scoped_lock lock(_mutex);
        const Connection *state = FindStreamLocked(stream);
        if(state == nullptr)
            return;
        connection = state->handle;
    }

    SendContext *pending = header.release();
    const QUIC_STATUS status = _api->StreamSend(stream, &pending->buffer, 1, QUIC_SEND_FLAG_NONE, pending);
    if(QUIC_FAILED(status))
    {
        DeleteSend(pending);
        Log("QUIC stream start failed with " + status_text(status) + " on " + _description);
        Abandon(connection);
        return;
    }

    NetworkPeer peer;
    std::string log;
    bool announce = false;
    {
        std::scoped_lock lock(_mutex);
        Connection *state = FindStreamLocked(stream);
        if(state == nullptr)
            return;
        state->stream_ready = true;
        peer.connection = state->id;
        announce = AnnounceLocked(*state, log);
    }
    WakeWaiters();
    if(!log.empty())
        Log(log);
    if(announce && _handlers.connection)
        _handlers.connection(peer, true);
}


// A stream that breaks while its connection is in use takes the connection down with it
void NetworkTransportQUIC::StreamBroken(HQUIC stream, const std::string &message)
{
    HQUIC connection = nullptr;
    {
        std::scoped_lock lock(_mutex);
        Connection *state = FindStreamLocked(stream);
        if(state == nullptr)
            return;
        state->stream_ready = false;
        if(!state->connected || state->reconnect || state->stop_sent || _stopRequested)
            return;
        connection = state->handle;
    }
    Log(message + " on " + _description);
    Abandon(connection);
}


// The peer's direction is one container, as on TCP. Events of one stream are serialized and the
// connection outlives them, so its parser is used without the lock.
void NetworkTransportQUIC::Receive(HQUIC stream, const QUIC_BUFFER *buffers, uint32_t count)
{
    StreamRecordParser *parser = nullptr;
    NetworkPeer peer;
    {
        std::scoped_lock lock(_mutex);
        const Connection *state = FindStreamLocked(stream);
        if(state == nullptr || !state->received)
            return;
        parser = state->received.get();
        peer.connection = state->id;
    }
    for(uint32_t index = 0; index < count; ++index)
    {
        const char *error = parser->Append(
            buffers[index].Buffer, buffers[index].Length,
            [this]
            {
        // Each accepted stream header starts one container, including reconnects.
#ifdef NST_ENABLE_STATISTICS
                AddStatisticsCounter(NST_STATISTICS_TOTAL_DATAGRAMS);
#endif
            },
            [this, &peer](uint32_t iana_id, uint32_t payload_type_id, const uint8_t *data, uint16_t size)
            {
                if(_handlers.receive)
                    _handlers.receive(peer, iana_id, payload_type_id, data, size);
            });
        if(error != nullptr)
        {
            StreamBroken(stream, std::string("QUIC ") + error);
            return;
        }
    }
}



// The peer ended its direction: fine between records, which keeps this direction open, but not inside one
void NetworkTransportQUIC::PeerFinished(HQUIC stream)
{
    const char *error = nullptr;
    {
        std::scoped_lock lock(_mutex);
        const Connection *state = FindStreamLocked(stream);
        if(state == nullptr || !state->received)
            return;
        error = state->received->Finish();
    }
    if(error != nullptr)
        StreamBroken(stream, std::string("QUIC ") + error);
}

QUIC_STATUS NetworkTransportQUIC::OnStream(HQUIC stream, QUIC_STREAM_EVENT &event) noexcept
{
    const CallbackPin pin(*this);
    try
    {
        switch(event.Type)
        {
        case QUIC_STREAM_EVENT_START_COMPLETE:
            if(QUIC_SUCCEEDED(event.START_COMPLETE.Status))
                StreamStarted(stream);
            else
                StreamBroken(stream, "QUIC stream start failed with " + status_text(event.START_COMPLETE.Status));
            break;
        case QUIC_STREAM_EVENT_SEND_COMPLETE:
            if(event.SEND_COMPLETE.Canceled)
            {
#ifdef NST_ENABLE_STATISTICS
                AddStatisticsCounter(NST_STATISTICS_ASYNC_SEND_FAILURES);
#endif
                StreamBroken(stream, "QUIC stream send was canceled");
            }
            DeleteSend(static_cast<SendContext *>(event.SEND_COMPLETE.ClientContext));
            break;
        case QUIC_STREAM_EVENT_RECEIVE:
            Receive(stream, event.RECEIVE.Buffers, event.RECEIVE.BufferCount);
            break;
        case QUIC_STREAM_EVENT_PEER_SEND_SHUTDOWN:
            PeerFinished(stream);
            break;
        case QUIC_STREAM_EVENT_PEER_SEND_ABORTED:
        case QUIC_STREAM_EVENT_PEER_RECEIVE_ABORTED:
            StreamBroken(stream, "QUIC stream was closed");
            break;
        case QUIC_STREAM_EVENT_SHUTDOWN_COMPLETE:
        {
            // A stream that never started completes inside the StreamClose that retires its connection
            if(event.SHUTDOWN_COMPLETE.AppCloseInProgress)
                break;
            bool tracked = false;
            {
                std::scoped_lock lock(_mutex);
                tracked = FindStreamLocked(stream) != nullptr;
            }
            // A tracked stream is closed with its connection; a refused one has no owner but this event
            if(tracked)
                StreamBroken(stream, "QUIC stream was closed");
            else
                _api->StreamClose(stream);
            break;
        }
        default:
            break;
        }
    }
    catch(...) // NOSONAR cpp:S2738: a stream callback must not throw into MsQuic.
    {
        Fail();
    }
    return QUIC_STATUS_SUCCESS;
}


void NetworkTransportQUIC::Fail() noexcept
{
    if(!_handlers.failure)
        return;
    try
    {
        _handlers.failure(std::current_exception());
    }
    catch(...) // NOSONAR cpp:S2738, cpp:S2486: a failed terminal notification cannot escape the callback.
    {
        // The original failure has already been passed to the handler.
    }
}

}
