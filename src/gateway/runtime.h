// SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <vector>
#include "actuation_router.h"
#include "manifest_cache.h"
#include "network_transport.h"
#include "network_transport_tcp.h"
#include "network_transport_udp.h"
#ifdef NST_ENABLE_STATISTICS
#include "statistics.h"
#endif

namespace nst::gateway
{

class Aggregator;
class Output;

using Endpoint = network::Endpoint;

enum class OutputTransport
{
    UDP,
    QUIC,
};

enum class InputTransport
{
    UDP,
    TCP,
};

struct InputConfig
{
    Endpoint endpoint;
    InputTransport transport = InputTransport::UDP;
    TcpOptions tcp;                             ///< TCP inputs only; not part of input identity
    network::Role role = network::Role::LISTEN; ///< only TCP inputs connect
    UdpOptions udp;                             ///< UDP inputs only; a zero buffer size uses Config::udp_receive_buffer_size

    friend bool operator==(const InputConfig &lhs, const InputConfig &rhs)
    {
        return lhs.transport == rhs.transport && lhs.role == rhs.role && lhs.endpoint == rhs.endpoint;
    }
};

enum class QuicMode
{
    STREAM,
    DATAGRAM,
};

struct QuicTlsConfig
{
    std::string ca_path;
    std::string client_certificate_path;
    std::string client_key_path;
    std::string server_name;
};

struct OutputConfig
{
    OutputTransport transport = OutputTransport::UDP;
    network::Role role = network::Role::CONNECT; ///< only a QUIC output listens
    Endpoint endpoint;
    QuicTlsConfig quic_tls;
    QuicMode quic_mode = QuicMode::STREAM;
};

using LogCallback = std::function<void(const std::string &)>;

struct Config
{
    OutputConfig output;
    std::vector<InputConfig> inputs;
    uint32_t udp_receive_buffer_size = 0;
    std::optional<std::array<uint8_t, 16>> system_uuid;
    LogCallback log;
};

struct BoundInputInfo
{
    Endpoint endpoint;
    size_t config_index = 0;
    int address_family = 0;
    InputTransport transport = InputTransport::UDP;
};

class Runtime
{
public:
    explicit Runtime(Config config);
    ~Runtime();

    Runtime(const Runtime &) = delete;
    Runtime &operator=(const Runtime &) = delete;
    Runtime(Runtime &&) = delete;
    Runtime &operator=(Runtime &&) = delete;

    void Start();
    void Stop() noexcept;
    void Wait();
    void DispatchCachedManifest();

#ifdef NST_ENABLE_STATISTICS
    // Bind before starting workers; the owner must outlive this runtime.
    void SetStatistics(Statistics &statistics);
#endif

    // Test-only inspection and single-datagram forwarding hooks. This header is
    // private and is never installed with the C API.
    size_t BoundInputCount() const;
    const BoundInputInfo &BoundInput(size_t index) const;
    void ForwardOne(size_t index);

private:
    struct Input;
    void Debug(const std::string &message) noexcept;
    void CreateOutput();
    void CreateInputs();
    void OutputReady(uint64_t generation, bool ready);
    const char *SendCachedManifest(); ///< null once sent, otherwise why it was not
    NetworkHandlers InputHandlers(Input &input);
    void ReceiveContainer(Input &input, const NetworkPeer &peer, const uint8_t *records, size_t size);
    void ForwardBatch(Input &input, size_t socket_index);
    void ReceivePayload(Input &input, const NetworkPeer &peer, uint32_t iana_id, uint32_t payload_type_id, const uint8_t *data, uint16_t size);
    void ProcessPayload(uint32_t iana_id, uint32_t payload_type_id, const uint8_t *data, uint16_t size, const std::string &input_description, Aggregator *aggregator);
    void RecordFailure(std::exception_ptr failure) noexcept;
    void JoinWorkers();

#ifdef NST_ENABLE_STATISTICS
    void AddStatisticsCounter(StatisticsCounter counter, uint64_t value = 1);
#endif

    const Config _config;
#ifdef NST_ENABLE_STATISTICS
    Statistics *_statistics = nullptr;
#endif
    ActuationRouter _actuation;                  ///< before the output and inputs, whose threads call into it
    std::unique_ptr<Output> _output;
    std::vector<std::unique_ptr<Input>> _inputs; ///< one per configured input
    std::vector<BoundInputInfo> _boundInputs;    ///< every bound socket in configuration order
    std::atomic<bool> _stopRequested{ false };
    std::mutex _debugMutex;
    std::mutex _failureMutex;
    std::mutex _dispatchMutex; ///< one cached dispatch at a time; a live manifest is cached and sent under it too
    ManifestCache _manifestCache;
    std::exception_ptr _failure;
    bool _started = false;
    bool _joined = false;
};

}
