// SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include "runtime.h"
#include <algorithm>
#include <cstring>
#include <limits>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <utility>
#include "aggregation.h"
#include "network_transport_tcp.h"
#include "network_transport_udp.h"
#include "output.h"
#include "uri.h"

namespace nst::gateway
{
namespace
{

constexpr size_t MAXIMUM_PAYLOAD_SIZE = std::numeric_limits<uint16_t>::max();
constexpr size_t FRAMING_SIZE = sizeof(ContainerHeader) + sizeof(PayloadHeader);
// The most payload records one received container can hold: each has its header and at least one byte
constexpr size_t MAXIMUM_CONTAINER_RECORDS = (std::numeric_limits<uint16_t>::max() - sizeof(ContainerHeader)) / (sizeof(PayloadHeader) + 1);

class ManifestDispatchError : public std::runtime_error
{
public:
    using std::runtime_error::runtime_error;
};

}

// One transport per configured input, with one aggregator per bound socket
// because each socket delivers on its own thread.
struct Runtime::Input
{
    size_t index = 0;
    std::string description;
    std::vector<std::unique_ptr<Aggregator>> aggregators;
    std::vector<std::vector<uint64_t>> payloads;       ///< per bound socket: the received payload, aligned for FlatBuffers
    std::vector<std::vector<Output::Payload>> batches; ///< per bound socket: payloads of the datagram at hand that are only forwarded
    std::unique_ptr<NetworkTransport> transport;
};

Runtime::Runtime(Config runtime_config)
    : _config(std::move(runtime_config))
    , _actuation([this](uint64_t generation, uint32_t payload_type_id, const uint8_t *data, uint16_t size) { _output->Send(IANA_NVIDIA_ID, payload_type_id, data, size, "actuation", generation); },
          _config.log ? [this](const std::string &message) { Debug(message); } : ActuationRouter::DebugCallback())
{
    CreateOutput();
    CreateInputs();
}

Runtime::~Runtime()
{
    Stop();
    try
    {
        JoinWorkers();
    }
    catch(...)
    {
    }
}

#ifdef NST_ENABLE_STATISTICS
void Runtime::SetStatistics(Statistics &statistics)
{
    _statistics = &statistics;
    _output->SetStatistics(statistics);
}

void Runtime::AddStatisticsCounter(StatisticsCounter counter, uint64_t value)
{
    if(_statistics != nullptr)
        _statistics->Add(counter, value);
}
#endif

void Runtime::Debug(const std::string &message) noexcept
{
    if(!_config.log)
        return;

    try
    {
        std::scoped_lock lock(_debugMutex);
        _config.log(message);
    }
    catch(...)
    {
    }
}

void Runtime::CreateOutput()
{
    OutputDebugCallback debug;
    if(_config.log)
        debug = [this](const std::string &message) { Debug(message); };
    _output = nst::gateway::create_output(
        _config.output, std::move(debug),
        [this](std::exception_ptr failure)
        {
            RecordFailure(std::move(failure));
            Stop();
        },
        [this](uint32_t payload_type_id, uint8_t *data, uint16_t size) { _actuation.Forward(payload_type_id, data, size); },
        [this](uint64_t generation, bool ready) { OutputReady(generation, ready); });
}

// Producers send their manifest when they start streaming and then only periodically, so a peer that connects
// later would read values it cannot name until the next one; the cache stands in for it on every (re)connect,
// and whenever a listening output's upstream changes.
void Runtime::OutputReady(uint64_t generation, bool ready)
{
    if(ready)
    {
        if(const char *reason = SendCachedManifest(); reason != nullptr && _config.log)
            Debug(std::string("cached manifest not sent on connect: ") + reason);
    }
    _actuation.ReplayAnnouncements(generation, ready);
}

void Runtime::CreateInputs()
{
    for(size_t config_index = 0; config_index < _config.inputs.size(); ++config_index)
    {
        const InputConfig &configuration = _config.inputs[config_index];
        const bool tcp = configuration.transport == InputTransport::TCP;
        auto input = std::make_unique<Input>();
        input->index = config_index;
        input->description = network::format_endpoint(configuration.endpoint.host, configuration.endpoint.port);
        if(tcp)
        {
            TcpEndpoint endpoint{ configuration.role, configuration.endpoint, configuration.tcp };
            input->transport = std::make_unique<NetworkTransportTCP>(std::move(endpoint), InputHandlers(*input));
            // Forwarded actuation requests may use a whole payload
            input->transport->SetPacketSize(FRAMING_SIZE + MAXIMUM_PAYLOAD_SIZE);
        }
        else
        {
            UdpOptions options = configuration.udp;
            if(options.receive_buffer_size == 0)
                options.receive_buffer_size = _config.udp_receive_buffer_size;
            input->transport = std::make_unique<NetworkTransportUDP>(UdpEndpoint{ configuration.role, configuration.endpoint, options }, InputHandlers(*input));
        }

        const std::vector<network::BoundAddress> bound_addresses = input->transport->Bound();
        for(const network::BoundAddress &bound : bound_addresses)
        {
            if(_config.log)
                Debug(std::string(tcp ? "TCP" : "UDP") + " input " + input->description + " bound to " + network::format_endpoint(bound.endpoint.host, bound.endpoint.port));
            _boundInputs.push_back(BoundInputInfo{ bound.endpoint, config_index, bound.address_family, configuration.transport });
        }
        if(configuration.role == network::Role::CONNECT && _config.log)
            Debug("TCP input " + input->description + " connects to its peer");
        // A connect-role input binds nothing, yet its I/O thread still delivers on socket index 0
        for(size_t slot = 0; slot < std::max<size_t>(bound_addresses.size(), 1); ++slot)
        {
            input->aggregators.push_back(_config.system_uuid ? std::make_unique<Aggregator>(*_config.system_uuid) : nullptr);
            input->payloads.emplace_back((MAXIMUM_PAYLOAD_SIZE + sizeof(uint64_t) - 1) / sizeof(uint64_t));
            // Reserved here so that forwarding a received container never allocates
            input->batches.emplace_back().reserve(MAXIMUM_CONTAINER_RECORDS);
        }
        _inputs.push_back(std::move(input));
    }
}


NetworkHandlers Runtime::InputHandlers(Input &input)
{
    NetworkHandlers handlers;
    handlers.receive = [this, &input](const NetworkPeer &peer, uint32_t iana_id, uint32_t payload_type_id, const uint8_t *data, uint16_t size)
    { ReceivePayload(input, peer, iana_id, payload_type_id, data, size); };
    handlers.container = [this, &input](const NetworkPeer &peer, const uint8_t *records, size_t size) { ReceiveContainer(input, peer, records, size); };
    handlers.connection = [this, &input](const NetworkPeer &peer, bool connected)
    {
        if(!connected)
            _actuation.RemoveHost({ input.index, peer.connection });
    };
    handlers.failure = [this](std::exception_ptr failure)
    {
        RecordFailure(failure);
        Stop();
    };
    if(_config.log)
        handlers.log = [this](const std::string &message) { Debug(message); };
    return handlers;
}


// A datagram's payloads that are only forwarded go to the output together, which keeps their order and may
// send them in one dispatch. A manifest, or any payload when the gateway aggregates, takes the path of a single
// payload, after the ones before it.
void Runtime::ReceiveContainer(Input &input, const NetworkPeer &peer, const uint8_t *records, size_t size)
{
    const bool aggregates = input.aggregators[peer.socket_index] != nullptr;
    std::vector<Output::Payload> &batch = input.batches[peer.socket_index];
    batch.clear();
    for(size_t cursor = 0; cursor < size;)
    {
        PayloadHeader header{};
        std::memcpy(&header, records + cursor, sizeof(header));
        cursor += sizeof(header);
        const uint8_t *data = records + cursor;
        cursor += header.payload_size;
        if(!aggregates && !(header.iana_id == IANA_OCP_ID && header.payload_type_id == PAYLOAD_TYPE_SENSOR_MANIFEST_V1))
        {
            batch.push_back(Output::Payload{ header.iana_id, header.payload_type_id, data, header.payload_size });
            continue;
        }
        ForwardBatch(input, peer.socket_index);
        ReceivePayload(input, peer, header.iana_id, header.payload_type_id, data, header.payload_size);
    }
    ForwardBatch(input, peer.socket_index);
}


void Runtime::ForwardBatch(Input &input, size_t socket_index)
{
    std::vector<Output::Payload> &batch = input.batches[socket_index];
    if(batch.empty())
        return;
#ifdef NST_ENABLE_STATISTICS
    uint64_t bytes = 0;
    for(const Output::Payload &payload : batch)
        bytes += FRAMING_SIZE + payload.size;
    AddStatisticsCounter(NST_STATISTICS_PACKETS_RECEIVED, batch.size());
    AddStatisticsCounter(NST_STATISTICS_BYTES_RECEIVED, bytes);
#endif
    const size_t sent = _output->SendBatch(batch.data(), batch.size(), input.description);
    batch.clear();
#ifdef NST_ENABLE_STATISTICS
    if(sent != 0)
        AddStatisticsCounter(NST_STATISTICS_PACKETS_FORWARDED, sent);
#else
    static_cast<void>(sent);
#endif
}


// Each received payload leaves as its own container; the copy aligns it for FlatBuffers.
void Runtime::ReceivePayload(Input &input, const NetworkPeer &peer, uint32_t iana_id, uint32_t payload_type_id, const uint8_t *data, uint16_t size)
{
    auto *payload = reinterpret_cast<uint8_t *>(input.payloads[peer.socket_index].data());
    std::memcpy(payload, data, size);
    // Actuation hosts use TCP inputs in either role, whose connection ids start at 1
    if(iana_id == IANA_NVIDIA_ID && peer.connection != 0)
    {
        if(payload_type_id == PAYLOAD_TYPE_ACTUATION_ANNOUNCEMENT_V1)
            _actuation.Announce({ input.index, peer.connection }, *input.transport, peer, payload, size);
        else if((payload_type_id == PAYLOAD_TYPE_ACTUATION_RESPONSE_V1 || payload_type_id == PAYLOAD_TYPE_QUERY_RESPONSE_V1) && _config.output.transport == OutputTransport::QUIC
                && _config.output.quic_mode == QuicMode::STREAM)
        {
            _actuation.Completed({ input.index, peer.connection }, payload_type_id, payload, size);
            return;
        }
    }
    ProcessPayload(iana_id, payload_type_id, payload, size, input.description, input.aggregators[peer.socket_index].get());
}


void Runtime::ProcessPayload(uint32_t iana_id, uint32_t payload_type_id, const uint8_t *data, uint16_t size, const std::string &input_description, Aggregator *aggregator)
{
#ifdef NST_ENABLE_STATISTICS
    AddStatisticsCounter(NST_STATISTICS_PACKETS_RECEIVED);
    AddStatisticsCounter(NST_STATISTICS_BYTES_RECEIVED, FRAMING_SIZE + size);
#endif
    // A manifest is cached and forwarded under the dispatch lock, so a replay that took its snapshot earlier cannot
    // send the older description after this one.
    std::unique_lock<std::mutex> manifest_lock;
    if(iana_id == IANA_OCP_ID && payload_type_id == PAYLOAD_TYPE_SENSOR_MANIFEST_V1)
        manifest_lock = std::unique_lock(_dispatchMutex);
    if(const char *reason = _manifestCache.Observe(iana_id, payload_type_id, data, size); reason != nullptr && _config.log)
        Debug("input " + input_description + " did not cache manifest: " + reason);
    AggregationResult result{ iana_id, payload_type_id, data, size, nullptr };
    if(aggregator != nullptr)
        result = aggregator->Aggregate(iana_id, payload_type_id, data, size);
    if(result.reason != nullptr && _config.log)
        Debug("input " + input_description + (result.data == nullptr ? " dropped payload: " : " forwarded payload unchanged: ") + result.reason);
    if(result.data == nullptr)
        return;
    if(_output->Send(result.iana_id, result.payload_type_id, result.data, result.size, input_description) != Output::SendResult::SENT)
        return;
#ifdef NST_ENABLE_STATISTICS
    AddStatisticsCounter(NST_STATISTICS_PACKETS_FORWARDED);
#endif
}


void Runtime::Start()
{
    if(_started)
        throw std::logic_error("gateway runtime has already been started");

    _started = true;

    try
    {
        _output->Start();
        for(const auto &input : _inputs)
            input->transport->Start();
    }
    catch(...)
    {
        const std::exception_ptr failure = std::current_exception();
        Stop();
        JoinWorkers();
        std::rethrow_exception(failure);
    }
}

void Runtime::Stop() noexcept
{
    if(_stopRequested.exchange(true))
        return;

    _output->Stop();
    for(const auto &input : _inputs)
        input->transport->Stop();
}

void Runtime::JoinWorkers()
{
    if(_joined)
        return;

    for(const auto &input : _inputs)
        input->transport->Join();
    _output->Wait();
    _joined = true;
}

void Runtime::Wait()
{
    if(!_started)
        throw std::logic_error("gateway runtime has not been started");

    JoinWorkers();

    std::exception_ptr failure;
    {
        std::scoped_lock lock(_failureMutex);
        failure = _failure;
    }
    if(failure)
        std::rethrow_exception(failure);
}

void Runtime::DispatchCachedManifest()
{
    if(const char *reason = SendCachedManifest(); reason != nullptr)
        throw ManifestDispatchError(reason);
}

const char *Runtime::SendCachedManifest()
{
    std::scoped_lock dispatch_lock(_dispatchMutex);
    const auto snapshot = _manifestCache.TakeSnapshot();
    size_t begin = 0;
    size_t fallback_limit = std::numeric_limits<size_t>::max();
    size_t previous_count = 1;
    while(begin < snapshot.sensors.size())
    {
        if(_stopRequested.load())
            return "gateway has stopped";
        const size_t maximum_size = std::min(_output->MaxPayloadSize(), fallback_limit);
        if(maximum_size == 0)
            return "gateway output is unavailable for cached manifest dispatch";

        // The largest batch from begin that fits: fits sensors do, exceeds sensors do not
        const size_t remaining = snapshot.sensors.size() - begin;
        size_t fits = 0;
        size_t exceeds = remaining + 1;
        std::optional<std::vector<uint8_t>> best_payload;
        const auto probe = [&snapshot, &fits, &exceeds, &best_payload, begin, maximum_size](size_t count)
        {
            if(auto payload = ManifestCache::BuildPayload(snapshot, begin, begin + count, maximum_size); payload)
            {
                fits = count;
                best_payload = std::move(payload);
            }
            else
                exceeds = count;
            return fits == count;
        };
        // A batch holds about as many sensors as the one before it, so the search starts there and
        // widens in doubling steps to whichever side the limit is on
        size_t step = 1;
        if(probe(std::min(previous_count, remaining)))
        {
            while(fits < remaining && exceeds > remaining)
            {
                probe(std::min(fits + step, remaining));
                step *= 2;
            }
        }
        else
        {
            while(fits == 0 && exceeds > 1)
            {
                probe(exceeds > step ? exceeds - step : 1);
                step *= 2;
            }
        }
        while(exceeds - fits > 1)
            probe(fits + (exceeds - fits) / 2);
        if(fits == 0)
            return "single cached sensor manifest exceeds output payload size";
        const auto result = _output->Send(IANA_OCP_ID, PAYLOAD_TYPE_SENSOR_MANIFEST_V1, best_payload->data(), static_cast<uint16_t>(best_payload->size()), "cached manifest");
        if(result == Output::SendResult::TOO_LARGE)
        {
            fallback_limit = std::min(_output->MaxPayloadSize(), best_payload->size() - 1);
            continue;
        }
        if(result != Output::SendResult::SENT)
            return "failed to send cached manifest batch";
        begin += fits;
        previous_count = fits;
    }
    return nullptr;
}

void Runtime::RecordFailure(std::exception_ptr failure) noexcept
{
    try
    {
        std::scoped_lock lock(_failureMutex);
        if(!_failure)
            _failure = std::move(failure);
    }
    catch(...)
    {
    }
}

size_t Runtime::BoundInputCount() const
{
    return _boundInputs.size();
}

const BoundInputInfo &Runtime::BoundInput(size_t index) const
{
    return _boundInputs.at(index);
}


void Runtime::ForwardOne(size_t index)
{
    const size_t config_index = _boundInputs.at(index).config_index;
    const auto socket_index = static_cast<size_t>(
        std::count_if(_boundInputs.begin(), _boundInputs.begin() + static_cast<ptrdiff_t>(index), [config_index](const BoundInputInfo &bound) { return bound.config_index == config_index; }));
    auto *udp = dynamic_cast<NetworkTransportUDP *>(_inputs.at(config_index)->transport.get());
    if(udp == nullptr)
        throw std::invalid_argument("ForwardOne supports only UDP inputs");
    udp->ReceiveOne(socket_index);
}

}
