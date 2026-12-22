// SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <map>
#include <memory>
#include <msquic.h>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <vector>
#include "network_transport.h"
#include "uri.h"



class QuicTestProbe;


namespace nst
{

/// TLS material for a QUIC endpoint. Empty strings select the defaults.
struct QuicTlsConfig
{
    std::string ca_path;          ///< peer trust anchor; empty uses the system store on a client
    std::string certificate_path; ///< local certificate; required for listen, optional for connect
    std::string private_key_path; ///< local private key; paired with certificate_path
    std::string server_name;      ///< name a client verifies; empty uses the URI host
};

struct QuicEndpoint
{
    network::Role role = network::Role::CONNECT;
    network::Endpoint endpoint;
    QuicTlsConfig tls;
    bool stream = false; ///< one bidirectional stream per connection instead of datagrams
};

/**
 * @brief Builds a QUIC endpoint from a parsed quic:// URI
 * @details quic://host:port connects to a remote. quic://[host]:port?listen binds
 *          the local address (an empty host means all interfaces). TLS material is
 *          carried in the query as percent-encoded ca, cert, key, and server_name
 *          values; server_name applies to the connect role and is ignored on a listener.
 *          mode=stream selects stream mode; mode=datagram, the default, selects datagrams.
 */
QuicEndpoint parse_quic_endpoint(const network::Uri &uri);

/// DER bytes of every PEM CERTIFICATE block in text, in file order; throws on invalid base64
std::vector<std::vector<uint8_t>> pem_certificates(std::string_view text);

/// DER bytes of the last certificate in a DER PKCS#7 SignedData, or empty when the input is malformed
std::vector<uint8_t> last_pkcs7_certificate(const uint8_t *data, size_t size);

/**
 * @class NetworkTransportQUIC
 * @brief Sends and receives NST containers over QUIC datagrams or streams
 * @details The connect role keeps one connection alive and reconnects with exponential
 *          backoff; while no peer is ready, a dispatch throws and the dispatch failure
 *          policy applies. The listen role accepts peers and sends to each ready peer.
 *          Datagram mode sends one container per datagram and requires datagram support.
 *          Stream mode carries one bidirectional stream per connection, which the connect
 *          role opens. Each direction is one container, as on TCP: the container header
 *          goes out when the stream starts, then only payload records. A broken stream
 *          ends its connection. Each connection queues at most 4 MiB of unacknowledged
 *          sends. Call SetTls before Start.
 */
class NetworkTransportQUIC : public NetworkTransport
{
public:
    NetworkTransportQUIC(QuicEndpoint endpoint, NetworkHandlers handlers);
    ~NetworkTransportQUIC() override;

    NetworkTransportQUIC(const NetworkTransportQUIC &) = delete;
    NetworkTransportQUIC &operator=(const NetworkTransportQUIC &) = delete;
    NetworkTransportQUIC(NetworkTransportQUIC &&) = delete;
    NetworkTransportQUIC &operator=(NetworkTransportQUIC &&) = delete;

    /// Must be called before Start. Certificate and key are both set or both empty.
    void SetTls(QuicTlsConfig tls);

    /// Replaces credentials on a running listener. Clients reconnect through a new transport.
    void ReplaceTls(QuicTlsConfig tls);

    /// Explicit TRANSPORT_PACKET_SIZE, or 0 when the caller has not set one.
    uint64_t ConfiguredPacketSize() const;

    bool Listening() const;

    uint64_t GetPacketSize() const override;
    void SetPacketSize(uint64_t packet_size) override;
    void Start() override;
    void Stop() override;
    void Join() override;
    std::vector<network::BoundAddress> Bound() const override;

protected:
    bool SendContainer(const NetworkPeer *peer, const uint8_t *data, uint64_t size) override;

private:
    friend class ::QuicTestProbe;

    struct Connection;
    struct SendContext;

    class CallbackPin
    {
    public:
        explicit CallbackPin(NetworkTransportQUIC &transport);
        ~CallbackPin();
        CallbackPin(const CallbackPin &) = delete;
        CallbackPin &operator=(const CallbackPin &) = delete;

    private:
        NetworkTransportQUIC &_transport;
    };

    void Run();
    void RunConnect();
    void InitializeApi();
    void CleanupApi() noexcept;
    void ValidateTls(const QuicTlsConfig &tls) const;
    HQUIC OpenConfiguration();
    void LoadCredentials(HQUIC configuration, const QuicTlsConfig &tls);
    bool TrustedChain(HQUIC connection, const QUIC_BUFFER *chain) const;
    HQUIC AcquireConfiguration(HQUIC connection);
    void ReleaseConfiguration();
    bool Wait(std::chrono::milliseconds delay);
    uint64_t LimitLocked() const;
    void ValidateSend(uint64_t size) const;
    bool ReadyLocked(const Connection &connection) const;
    bool AnnounceLocked(Connection &connection, std::string &log);
    Connection *FindStreamLocked(HQUIC stream);
    bool Reserve(HQUIC connection, uint64_t connection_id, SendContext &send, HQUIC &stream);
    bool SendDatagram(HQUIC connection, uint64_t connection_id, const uint8_t *data, uint64_t size);
    bool SendOnStream(HQUIC connection, uint64_t connection_id, const uint8_t *data, uint64_t size);
    void StartStream(HQUIC connection);
    void StreamStarted(HQUIC stream);
    void StreamBroken(HQUIC stream, const std::string &message);
    void Receive(HQUIC stream, const QUIC_BUFFER *buffers, uint32_t count);
    void PeerFinished(HQUIC stream);
    void Abandon(HQUIC connection);
    void EndSend(HQUIC connection);
    void DeleteSend(SendContext *send);
    void Retire(HQUIC connection);
    void Forget(HQUIC connection);
    void WakeWaiters(); ///< wakes the connect thread, Join() and ReplaceTls() to look at the state again
    void Log(const std::string &message) const;
    HQUIC RequestStop(HQUIC &listener, HQUIC previous);
    bool StopRequested() const;

    // cpp:S5008: MsQuic callbacks require an opaque context pointer.
    static QUIC_STATUS QUIC_API ConnectionCallback(HQUIC connection, void *context, QUIC_CONNECTION_EVENT *event); // NOSONAR
    static QUIC_STATUS QUIC_API ListenerCallback(HQUIC listener, void *context, QUIC_LISTENER_EVENT *event);       // NOSONAR
    static QUIC_STATUS QUIC_API StreamCallback(HQUIC stream, void *context, QUIC_STREAM_EVENT *event);             // NOSONAR
    QUIC_STATUS OnConnection(HQUIC connection, QUIC_CONNECTION_EVENT &event) noexcept;
    QUIC_STATUS OnListener(QUIC_LISTENER_EVENT &event) noexcept;
    QUIC_STATUS OnStream(HQUIC stream, QUIC_STREAM_EVENT &event) noexcept;
    void Fail() noexcept;

    static constexpr uint64_t DEFAULT_PACKET_SIZE = 1472;
    static constexpr uint64_t MAX_PACKET_SIZE = 65535;
    static constexpr uint64_t MAXIMUM_QUEUED_BYTES = 4U * 1024U * 1024U;

    const QuicEndpoint _endpoint;
    const NetworkHandlers _handlers;
    const std::string _description;
    QuicTlsConfig _tls;
    uint64_t _packetSize = DEFAULT_PACKET_SIZE;
    bool _packetSizeSet = false;
    bool _started = false;
    bool _stopRequested = false;
    bool _listenerStopped = false;
    std::chrono::milliseconds _backoff = std::chrono::milliseconds(100);

    const QUIC_API_TABLE *_api = nullptr;
    HQUIC _registration = nullptr;
    HQUIC _configuration = nullptr;
    std::vector<std::vector<uint8_t>> _trustAnchors; ///< DER certificates of the configured CA file; a peer chain must end at one
    int _configurationUsers = 0;
    HQUIC _listener = nullptr;
    std::array<uint8_t, 11> _alpn{};

    mutable std::mutex _mutex;
    std::condition_variable _condition;
    std::atomic<uint64_t> _wakeups{ 0 }; ///< times the waiters were woken, for the tests
    std::map<HQUIC, std::unique_ptr<Connection>> _connections;
    int _callbacks = 0;
    uint64_t _nextConnectionId = 1;
    std::vector<network::BoundAddress> _bound;
    std::thread _thread;
};

}
