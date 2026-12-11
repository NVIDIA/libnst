// SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include <algorithm>
#include <catch2/catch_test_macros.hpp>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstring>
#include <future>
#include <limits>
#include <memory>
#include <mutex>
#include <string>
#include <tuple>
#include <v1/actuation_generated.h>
#include <vector>
#include "actuation_router.h"
#include "network/network_transport_tcp.h"
#include "nst_api.h"
#include "nst_defs.h"
#include "private/device_urn.h"
#include "support/callback_gate.h"
#include "support/tcp_peer.h"
#include "support/tcp_port.h"

using nst::ActuationStatus;
using nst::ConfigKey;
using nst::DeviceLocator;
using nst::DeviceURN;
using nst::KnobType;
using nst::gateway::ActuationRouter;
using nst::test::Bytes;
using nst::test::TcpPeer;
namespace wire = nst::actuation::v1;

constexpr uint32_t IANA_ID = 32473;
constexpr uint64_t PACKET_SIZE = sizeof(nst::ContainerHeader) + sizeof(nst::PayloadHeader) + UINT16_MAX;

namespace router_test
{

struct Knob
{
    wire::KnobType type;
    DeviceURN urn;
    DeviceLocator device;
};

struct Payload
{
    uint32_t payload_type_id;
    Bytes body;
};

using Call = std::tuple<KnobType, DeviceLocator>;

// Collects what the router and the gateway input send upstream, one payload per container.
class Upstream
{
public:
    void Push(uint32_t payload_type_id, const uint8_t *data, uint16_t size)
    {
        std::scoped_lock lock(_mutex);
        _payloads.push_back(Payload{ payload_type_id, Bytes(data, data + size) });
        _condition.notify_all();
    }

    Payload Wait(size_t index)
    {
        std::unique_lock lock(_mutex);
        REQUIRE(_condition.wait_for(lock, nst::test::EVENT_TIMEOUT, [this, index] { return _payloads.size() > index; }));
        return _payloads[index];
    }

    size_t Count()
    {
        std::scoped_lock lock(_mutex);
        return _payloads.size();
    }

private:
    std::mutex _mutex;
    std::condition_variable _condition;
    std::vector<Payload> _payloads;
};

// A gateway TCP input wired to a router the way the gateway runtime wires it.
class GatewayInput
{
public:
    explicit GatewayInput(uint16_t port)
        : _router(
              [this](uint64_t, uint32_t payload_type_id, const uint8_t *data, uint16_t size)
              {
                  _upstream.Push(payload_type_id, data, size);
    },
              {})
        , _transport(nst::TcpEndpoint{ nst::network::Role::LISTEN, nst::network::Endpoint{ "127.0.0.1", port }, nst::TcpOptions() }, Handlers())
    {
        _transport.SetPacketSize(PACKET_SIZE);
        _transport.Start();
    }

    ActuationRouter &Router()
    {
        return _router;
    }

    Upstream &Up()
    {
        return _upstream;
    }

    // The QUIC output hands the router aligned, mutable requests.
    void Forward(Bytes request, uint32_t payload_type_id = nst::PAYLOAD_TYPE_ACTUATION_REQUEST_V1)
    {
        _router.Forward(payload_type_id, request.data(), static_cast<uint16_t>(request.size()));
    }

private:
    nst::NetworkHandlers Handlers()
    {
        nst::NetworkHandlers handlers;
        handlers.receive = [this](const nst::NetworkPeer &peer, uint32_t, uint32_t payload_type_id, const uint8_t *data, uint16_t size)
        {
            const Bytes body(data, data + size);
            const ActuationRouter::HostKey host{ 0, peer.connection };
            if(payload_type_id == nst::PAYLOAD_TYPE_ACTUATION_ANNOUNCEMENT_V1)
                _router.Announce(host, _transport, peer, body.data(), size);
            else if(payload_type_id == nst::PAYLOAD_TYPE_ACTUATION_RESPONSE_V1 || payload_type_id == nst::PAYLOAD_TYPE_QUERY_RESPONSE_V1)
            {
                _router.Completed(host, payload_type_id, body.data(), size);
                return;
            }
            _upstream.Push(payload_type_id, body.data(), size);
        };
        handlers.connection = [this](const nst::NetworkPeer &peer, bool connected)
        {
            if(!connected)
                _router.RemoveHost({ 0, peer.connection });
        };
        return handlers;
    }

    Upstream _upstream;
    ActuationRouter _router;
    nst::NetworkTransportTCP _transport;
};

// Records the locators libnst's knob callbacks receive.
class Recorder
{
public:
    nst::PowerKnobCallback Callback(KnobType type)
    {
        return [this, type](const DeviceLocator &device, float)
        {
            std::scoped_lock lock(_mutex);
            _calls.emplace_back(type, device);
            return ActuationStatus::OK;
        };
    }

    // Answers every query of this type with watts
    nst::PowerKnobQueryCallback Query(KnobType type, float watts)
    {
        return [this, type, watts](const DeviceLocator &device, float &value)
        {
            std::scoped_lock lock(_mutex);
            _queries.emplace_back(type, device);
            value = watts;
            return ActuationStatus::OK;
        };
    }

    std::vector<Call> Calls()
    {
        std::scoped_lock lock(_mutex);
        return _calls;
    }

    std::vector<Call> Queries()
    {
        std::scoped_lock lock(_mutex);
        return _queries;
    }

private:
    std::mutex _mutex;
    std::vector<Call> _calls;
    std::vector<Call> _queries;
};

// A host that speaks the wire protocol directly, so a test chooses its responses.
class RawHost
{
public:
    explicit RawHost(uint16_t port)
        : _transport(
              nst::TcpEndpoint{
                  nst::network::Role::CONNECT, nst::network::Endpoint{ "127.0.0.1", port },
                   nst::TcpOptions()
    },
              _peer.Handlers())
    {
        _transport.Start();
        REQUIRE(_peer.WaitConnected(1));
    }

    void Send(uint32_t payload_type_id, const Bytes &body)
    {
        REQUIRE(_transport.AddPayload(nst::IANA_NVIDIA_ID, payload_type_id, body.data(), static_cast<uint16_t>(body.size())));
        REQUIRE(_transport.DispatchPayloads());
    }

    // The index-th request the gateway sent this host.
    Bytes Request(size_t index, uint32_t payload_type_id = nst::PAYLOAD_TYPE_ACTUATION_REQUEST_V1)
    {
        const auto payload = _peer.WaitPayload(index);
        REQUIRE(payload);
        REQUIRE(payload->payload_type_id == payload_type_id);
        return payload->data;
    }

    size_t RequestCount()
    {
        return _peer.PayloadCount();
    }

private:
    TcpPeer _peer;
    nst::NetworkTransportTCP _transport;
};

}

using router_test::Call;
using router_test::GatewayInput;
using router_test::Knob;
using router_test::RawHost;
using router_test::Recorder;


static DeviceLocator MakeLocator(uint8_t fill, uint32_t index)
{
    DeviceLocator device{ {}, index };
    device.uuid.fill(fill);
    return device;
}


static const DeviceURN DEVICE_A = nst::make_device_urn(IANA_ID, 1, 1);
static const DeviceURN DEVICE_B = nst::make_device_urn(IANA_ID, 1, 2);
static const DeviceURN DEVICE_C = nst::make_device_urn(IANA_ID, 1, 3);
static const DeviceLocator CPU_0 = MakeLocator(0xC0, 0);
static const DeviceLocator GPU_0 = MakeLocator(0xA0, 0);
static const DeviceLocator GPU_1 = MakeLocator(0xA1, 1);
static const DeviceLocator GPU_2 = MakeLocator(0xA2, 2);
static const DeviceLocator NO_UUID_INDEX_0 = DeviceLocator{ {}, 0 };
static constexpr uint32_t NO_INDEX = std::numeric_limits<uint32_t>::max(); // Index not set


static wire::DeviceLocator WireDevice(const DeviceURN &urn, const DeviceLocator &device)
{
    wire::UUID wire_urn;
    wire::UUID uuid;
    memcpy(static_cast<void *>(&wire_urn), &urn, sizeof(wire_urn));
    memcpy(static_cast<void *>(&uuid), device.uuid.data(), sizeof(uuid));
    return wire::DeviceLocator(wire_urn, uuid, device.index);
}


static Bytes RequestBody(uint64_t request_id, const std::vector<Knob> &requests, const char *knobs_version = nullptr)
{
    flatbuffers::FlatBufferBuilder builder;
    std::vector<flatbuffers::Offset<wire::Knob>> knobs;
    for(const Knob &knob : requests)
    {
        const wire::DeviceLocator device = WireDevice(knob.urn, knob.device);
        const auto table = knob.type == wire::KnobType_CPUPower ? wire::CreateCPUPowerKnob(builder, &device, 1.0F).Union() : wire::CreateGPUBasePowerWatts(builder, &device, 1.0F).Union();
        knobs.push_back(wire::CreateKnob(builder, static_cast<wire::UKnob>(knob.type), table));
    }
    builder.Finish(wire::CreateActuationRequestDirect(builder, request_id, &knobs, knobs_version));
    return Bytes(builder.GetBufferPointer(), builder.GetBufferPointer() + builder.GetSize());
}


static Bytes AnnouncementBody(const std::vector<Knob> &knobs)
{
    flatbuffers::FlatBufferBuilder builder;
    std::vector<flatbuffers::Offset<wire::KnobDescriptor>> descriptors;
    for(const Knob &knob : knobs)
    {
        const wire::DeviceLocator device = WireDevice(knob.urn, knob.device);
        descriptors.push_back(wire::CreateKnobDescriptor(builder, knob.type, &device));
    }
    builder.Finish(wire::CreateActuationAnnouncementDirect(builder, &descriptors));
    return Bytes(builder.GetBufferPointer(), builder.GetBufferPointer() + builder.GetSize());
}


static Bytes ResponseBody(uint64_t request_id, const std::vector<uint8_t> &statuses = { wire::StatusCode_Ok })
{
    flatbuffers::FlatBufferBuilder builder;
    builder.Finish(wire::CreateActuationResponseDirect(builder, request_id, wire::StatusCode_Ok, &statuses));
    return Bytes(builder.GetBufferPointer(), builder.GetBufferPointer() + builder.GetSize());
}


// Request id, overall status, and knob statuses of an upstream response
using Response = std::tuple<uint64_t, wire::StatusCode, std::vector<wire::StatusCode>>;


static Response ResponseOf(const router_test::Payload &payload)
{
    REQUIRE(payload.payload_type_id == nst::PAYLOAD_TYPE_ACTUATION_RESPONSE_V1);
    flatbuffers::Verifier verifier(payload.body.data(), payload.body.size());
    REQUIRE(verifier.VerifyBuffer<wire::ActuationResponse>(nullptr));
    const auto *response = flatbuffers::GetRoot<wire::ActuationResponse>(payload.body.data());
    std::vector<wire::StatusCode> statuses;
    for(const uint8_t status : *response->knob_statuses())
        statuses.push_back(static_cast<wire::StatusCode>(status));
    return { response->request_id(), response->status(), statuses };
}


static Bytes QueryBody(uint64_t request_id, const std::vector<Knob> &queries, const char *knobs_version = nullptr)
{
    flatbuffers::FlatBufferBuilder builder;
    std::vector<flatbuffers::Offset<wire::KnobDescriptor>> requests;
    for(const Knob &query : queries)
    {
        const wire::DeviceLocator device = WireDevice(query.urn, query.device);
        requests.push_back(wire::CreateKnobDescriptor(builder, query.type, &device));
    }
    builder.Finish(wire::CreateQueryRequestDirect(builder, request_id, &requests, knobs_version));
    return Bytes(builder.GetBufferPointer(), builder.GetBufferPointer() + builder.GetSize());
}


// A host's QueryResponse; a NaN value omits the knob's union table
static Bytes QueryResponseBody(uint64_t request_id, const std::vector<std::tuple<uint8_t, Knob, float>> &results)
{
    flatbuffers::FlatBufferBuilder builder;
    std::vector<flatbuffers::Offset<wire::Knob>> knobs;
    std::vector<uint8_t> statuses;
    for(const auto &[status, knob, watts] : results)
    {
        statuses.push_back(status);
        if(watts != watts)
        {
            knobs.push_back(wire::CreateKnob(builder, static_cast<wire::UKnob>(knob.type)));
            continue;
        }
        const wire::DeviceLocator device = WireDevice(knob.urn, knob.device);
        const auto table = knob.type == wire::KnobType_CPUPower ? wire::CreateCPUPowerKnob(builder, &device, watts).Union() : wire::CreateGPUBasePowerWatts(builder, &device, watts).Union();
        knobs.push_back(wire::CreateKnob(builder, static_cast<wire::UKnob>(knob.type), table));
    }
    const auto responses = builder.CreateVector(knobs);
    const auto knob_statuses = builder.CreateVector(statuses);
    wire::QueryResponseBuilder response(builder);
    response.add_request_id(request_id);
    response.add_responses(responses);
    response.add_status(wire::StatusCode_Ok);
    response.add_knob_statuses(knob_statuses);
    builder.Finish(response.Finish());
    return Bytes(builder.GetBufferPointer(), builder.GetBufferPointer() + builder.GetSize());
}


// Status, returned knob type, locator index and uuid fill byte, and value of one queried knob
using Reading = std::tuple<wire::StatusCode, wire::UKnob, uint32_t, uint8_t, float>;
// Request id, overall status, and readings of an upstream query response
using QueryResult = std::tuple<uint64_t, wire::StatusCode, std::vector<Reading>>;


static Reading Read(wire::StatusCode status, wire::UKnob type = wire::UKnob_NONE, const DeviceLocator &device = {}, float watts = 0)
{
    return { status, type, type == wire::UKnob_NONE ? 0 : device.index, type == wire::UKnob_NONE ? uint8_t{ 0 } : device.uuid[0], watts };
}


static QueryResult QueryResultOf(const router_test::Payload &payload)
{
    REQUIRE(payload.payload_type_id == nst::PAYLOAD_TYPE_QUERY_RESPONSE_V1);
    flatbuffers::Verifier verifier(payload.body.data(), payload.body.size());
    REQUIRE(verifier.VerifyBuffer<wire::QueryResponse>(nullptr));
    const auto *response = flatbuffers::GetRoot<wire::QueryResponse>(payload.body.data());
    REQUIRE(response->responses());
    REQUIRE(response->knob_statuses());
    REQUIRE(response->responses()->size() == response->knob_statuses()->size());
    std::vector<Reading> readings;
    for(flatbuffers::uoffset_t index = 0; index < response->responses()->size(); ++index)
    {
        const wire::Knob *knob = response->responses()->Get(index);
        const auto status = static_cast<wire::StatusCode>(response->knob_statuses()->Get(index));
        if(const auto *cpu = knob->knob_as_CPUPowerKnob())
            readings.emplace_back(status, knob->knob_type(), cpu->device()->index(), static_cast<uint8_t>(cpu->device()->uuid().high()), cpu->value());
        else if(const auto *gpu = knob->knob_as_GPUBasePowerWatts())
            readings.emplace_back(status, knob->knob_type(), gpu->device()->index(), static_cast<uint8_t>(gpu->device()->uuid().high()), gpu->value());
        else
            readings.push_back(Read(status, knob->knob_type()));
    }
    return { response->request_id(), response->status(), readings };
}


static std::string ActuationURL(uint16_t port)
{
    return "tcp://127.0.0.1:" + std::to_string(port) + "?reconnect_min_ms=10&reconnect_max_ms=20";
}


TEST_CASE("Actuation router - completes locators and routes requests to the announcing host", "[actuation][gateway][tcp]")
{
    const auto reservation = nst::test::ReserveLoopbackPort();
    GatewayInput input(reservation.port);
    Recorder recorder;
    // Host 1: DEVICE_A has a CPU and a GPU knob at index 0; host 2: DEVICE_B has two GPU knobs
    auto host_1 = nst::Nst::Create();
    nst::Device *device_a = host_1->AddDevice(IANA_ID, 1, 1);
    device_a->SetPowerKnobs(KnobType::CPU_POWER, { CPU_0 }, recorder.Callback(KnobType::CPU_POWER));
    device_a->SetPowerKnobs(KnobType::GPU_POWER, { GPU_0 }, recorder.Callback(KnobType::GPU_POWER));
    host_1->SetConfig(ConfigKey::ACTUATION_ENDPOINT_URL, ActuationURL(reservation.port));
    auto host_2 = nst::Nst::Create();
    host_2->AddDevice(IANA_ID, 1, 2)->SetPowerKnobs(KnobType::GPU_POWER, { GPU_1, GPU_2 }, recorder.Callback(KnobType::GPU_POWER));
    host_2->SetConfig(ConfigKey::ACTUATION_ENDPOINT_URL, ActuationURL(reservation.port));
    // Announcements pass through upstream after the router cached them
    CHECK(input.Up().Wait(0).payload_type_id == nst::PAYLOAD_TYPE_ACTUATION_ANNOUNCEMENT_V1);
    CHECK(input.Up().Wait(1).payload_type_id == nst::PAYLOAD_TYPE_ACTUATION_ANNOUNCEMENT_V1);

    // A zero uuid selects by index within the knob type; a uuid with no index set selects by uuid
    input.Forward(RequestBody(1, {
                                     { wire::KnobType_GPUBasePower, DEVICE_A, NO_UUID_INDEX_0 },
                                     { wire::KnobType_CPUPower,     DEVICE_A, NO_UUID_INDEX_0 }
    }));
    CHECK(ResponseOf(input.Up().Wait(2))
          == Response{
              1, wire::StatusCode_Ok, { wire::StatusCode_Ok, wire::StatusCode_Ok }
    });
    input.Forward(RequestBody(2, {
                                     { wire::KnobType_GPUBasePower, DEVICE_B, DeviceLocator{ GPU_2.uuid, NO_INDEX } }
    }));
    CHECK(ResponseOf(input.Up().Wait(3)) == Response{ 2, wire::StatusCode_Ok, { wire::StatusCode_Ok } });
    CHECK(recorder.Calls()
          == std::vector<Call>{
              { KnobType::GPU_POWER, GPU_0 },
              { KnobType::CPU_POWER, CPU_0 },
              { KnobType::GPU_POWER, GPU_2 }
    });

    // A supplied index is never replaced: a uuid with an index it does not have reaches the host unchanged
    input.Forward(RequestBody(3, {
                                     { wire::KnobType_GPUBasePower, DEVICE_B, DeviceLocator{ GPU_2.uuid, 7 } }
    }));
    CHECK(ResponseOf(input.Up().Wait(4)) == Response{ 3, wire::StatusCode_Failed, { wire::StatusCode_InvalidKnob } });

    // Knobs on two hosts are split between them and answered together
    input.Forward(RequestBody(4, {
                                     { wire::KnobType_CPUPower,     DEVICE_A, CPU_0 },
                                     { wire::KnobType_GPUBasePower, DEVICE_B, GPU_1 }
    }));
    CHECK(ResponseOf(input.Up().Wait(5))
          == Response{
              4, wire::StatusCode_Ok, { wire::StatusCode_Ok, wire::StatusCode_Ok }
    });
    CHECK(recorder.Calls().size() == 5);

    // Answered by the gateway: devices no host announced
    input.Forward(RequestBody(5, {
                                     { wire::KnobType_CPUPower, DEVICE_C, CPU_0 }
    }));
    CHECK(ResponseOf(input.Up().Wait(6)) == Response{ 5, wire::StatusCode_Failed, { wire::StatusCode_InvalidKnob } });

    // A request that fails verification gets no response
    input.Forward({ 'n', 'o', 'p', 'e' });
    input.Forward(RequestBody(6, {
                                     { wire::KnobType_CPUPower, DEVICE_A, CPU_0 }
    }));
    CHECK(std::get<0>(ResponseOf(input.Up().Wait(7))) == 6);
    CHECK(recorder.Calls().size() == 6);

    // A re-announcement replaces the host's devices
    host_1->RemoveDevice(device_a);
    CHECK(input.Up().Wait(8).payload_type_id == nst::PAYLOAD_TYPE_ACTUATION_ANNOUNCEMENT_V1);
    input.Forward(RequestBody(7, {
                                     { wire::KnobType_CPUPower, DEVICE_A, CPU_0 }
    }));
    CHECK(ResponseOf(input.Up().Wait(9)) == Response{ 7, wire::StatusCode_Failed, { wire::StatusCode_InvalidKnob } });
    CHECK(recorder.Calls().size() == 6);
}


TEST_CASE("Actuation router - answers pending requests of a disconnected host and replays announcements", "[actuation][gateway][tcp]")
{
    const auto reservation = nst::test::ReserveLoopbackPort();
    GatewayInput input(reservation.port);
    TcpPeer peer;
    auto host = std::make_unique<nst::NetworkTransportTCP>(
        nst::TcpEndpoint{
            nst::network::Role::CONNECT, nst::network::Endpoint{ "127.0.0.1", reservation.port },
             nst::TcpOptions()
    },
        peer.Handlers());
    host->SetPacketSize(PACKET_SIZE);
    host->Start();
    REQUIRE(peer.WaitConnected(1));
    const Bytes announcement = AnnouncementBody({
        { wire::KnobType_CPUPower, DEVICE_A, CPU_0 }
    });
    REQUIRE(host->AddPayload(nst::IANA_NVIDIA_ID, nst::PAYLOAD_TYPE_ACTUATION_ANNOUNCEMENT_V1, announcement.data(), static_cast<uint16_t>(announcement.size())));
    REQUIRE(host->DispatchPayloads());
    REQUIRE(input.Up().Wait(0).body == announcement);

    input.Router().ReplayAnnouncements(1, true);
    CHECK(input.Up().Wait(1).body == announcement);

    // The host answers request 1 only
    input.Forward(RequestBody(1, {
                                     { wire::KnobType_CPUPower, DEVICE_A, NO_UUID_INDEX_0 }
    }));
    input.Forward(RequestBody(2, {
                                     { wire::KnobType_CPUPower, DEVICE_A, CPU_0 },
                                     { wire::KnobType_CPUPower, DEVICE_A, CPU_0 }
    }));
    REQUIRE(peer.WaitPayload(1));
    const Bytes response = ResponseBody(1);
    REQUIRE(host->AddPayload(nst::IANA_NVIDIA_ID, nst::PAYLOAD_TYPE_ACTUATION_RESPONSE_V1, response.data(), static_cast<uint16_t>(response.size())));
    REQUIRE(host->DispatchPayloads());
    CHECK(std::get<0>(ResponseOf(input.Up().Wait(2))) == 1);

    host.reset();
    CHECK(ResponseOf(input.Up().Wait(3))
          == Response{
              2, wire::StatusCode_Failed, { wire::StatusCode_NetworkError, wire::StatusCode_NetworkError }
    });
    input.Router().ReplayAnnouncements(2, true);
    input.Forward(RequestBody(3, {
                                     { wire::KnobType_CPUPower, DEVICE_A, CPU_0 }
    }));
    CHECK(ResponseOf(input.Up().Wait(4)) == Response{ 3, wire::StatusCode_Failed, { wire::StatusCode_InvalidKnob } });
    CHECK(input.Up().Count() == 5);
}


TEST_CASE("Actuation router - endpoint closure settles active and unread requests before cleanup", "[actuation][gateway][tcp]")
{
    const auto reservation = nst::test::ReserveLoopbackPort();
    GatewayInput input(reservation.port);
    nst::test::CallbackGate gate;
    size_t calls = 0;
    auto host = nst::Nst::Create();
    std::future<void> setter;
    nst::test::CallbackRelease release(gate);
    host->AddDevice(IANA_ID, 1, 1)
        ->SetPowerKnobs(KnobType::CPU_POWER, { CPU_0 },
            [&](const DeviceLocator &, float)
            {
                if(++calls == 2)
                    gate.Block();
                return ActuationStatus::OK;
            });
    host->SetConfig(ConfigKey::ACTUATION_ENDPOINT_URL, ActuationURL(reservation.port));
    REQUIRE(input.Up().Wait(0).payload_type_id == nst::PAYLOAD_TYPE_ACTUATION_ANNOUNCEMENT_V1);
    input.Forward(RequestBody(101, {
                                       { wire::KnobType_CPUPower, DEVICE_A, CPU_0 },
                                       { wire::KnobType_CPUPower, DEVICE_A, CPU_0 }
    }));
    REQUIRE(gate.WaitEntered());
    input.Forward(RequestBody(102, {
                                       { wire::KnobType_CPUPower, DEVICE_A, CPU_0 }
    }));
    setter = std::async(std::launch::async, [&] { host->SetConfig(ConfigKey::ACTUATION_ENDPOINT_URL, std::string()); });
    CHECK(ResponseOf(input.Up().Wait(1))
          == Response{
              101, wire::StatusCode_Failed, { wire::StatusCode_Ok, wire::StatusCode_NetworkError }
    });
    CHECK(ResponseOf(input.Up().Wait(2)) == Response{ 102, wire::StatusCode_Failed, { wire::StatusCode_NetworkError } });
    CHECK(setter.wait_for(std::chrono::milliseconds(0)) == std::future_status::timeout);
    gate.Release();
    REQUIRE(setter.wait_for(nst::test::EVENT_TIMEOUT) == std::future_status::ready);
    setter.get();
    CHECK(calls == 2);
    CHECK(input.Up().Count() == 3);
}


TEST_CASE("Actuation router - preserves shared UUID indices and refuses ambiguous completion", "[actuation][gateway][tcp]")
{
    const auto reservation = nst::test::ReserveLoopbackPort();
    GatewayInput input(reservation.port);
    Recorder recorder;
    auto host = nst::Nst::Create();
    const DeviceLocator shared_1{ GPU_0.uuid, 1 };
    host->AddDevice(IANA_ID, 1, 1)->SetPowerKnobs(KnobType::GPU_POWER, { GPU_0, shared_1 }, recorder.Callback(KnobType::GPU_POWER));
    host->SetConfig(ConfigKey::ACTUATION_ENDPOINT_URL, ActuationURL(reservation.port));
    REQUIRE(input.Up().Wait(0).payload_type_id == nst::PAYLOAD_TYPE_ACTUATION_ANNOUNCEMENT_V1);

    input.Forward(RequestBody(1, {
                                     { wire::KnobType_GPUBasePower, DEVICE_A, shared_1 }
    }));
    CHECK(std::get<1>(ResponseOf(input.Up().Wait(1))) == wire::StatusCode_Ok);
    CHECK(recorder.Calls()
          == std::vector<Call>{
              { KnobType::GPU_POWER, shared_1 }
    });

    input.Forward(RequestBody(2, {
                                     { wire::KnobType_GPUBasePower, DEVICE_A, DeviceLocator{ GPU_0.uuid, 7 } }
    }));
    CHECK(ResponseOf(input.Up().Wait(2)) == Response{ 2, wire::StatusCode_Failed, { wire::StatusCode_InvalidKnob } });
    CHECK(recorder.Calls().size() == 1);
}


TEST_CASE("Actuation router - bounds pending requests and isolates upstream sessions", "[actuation][gateway][tcp]")
{
    const auto reservation = nst::test::ReserveLoopbackPort();
    GatewayInput input(reservation.port);
    TcpPeer peer;
    nst::NetworkTransportTCP host(
        nst::TcpEndpoint{
            nst::network::Role::CONNECT, nst::network::Endpoint{ "127.0.0.1", reservation.port },
             nst::TcpOptions()
    },
        peer.Handlers());
    host.Start();
    REQUIRE(peer.WaitConnected(1));
    const Bytes announcement = AnnouncementBody({
        { wire::KnobType_CPUPower, DEVICE_A, CPU_0 }
    });
    REQUIRE(host.AddPayload(nst::IANA_NVIDIA_ID, nst::PAYLOAD_TYPE_ACTUATION_ANNOUNCEMENT_V1, announcement.data(), static_cast<uint16_t>(announcement.size())));
    REQUIRE(host.DispatchPayloads());
    REQUIRE(input.Up().Wait(0).body == announcement);
    const ActuationRouter::HostKey host_key{ 0, 1 }; // First connection on this input.

    SECTION("capacity recovers after a response")
    {
        for(uint64_t id = 1; id <= 1024; ++id)
            input.Forward(RequestBody(id, {
                                              { wire::KnobType_CPUPower, DEVICE_A, CPU_0 }
            }));
        input.Forward(RequestBody(1025, {
                                            { wire::KnobType_CPUPower, DEVICE_A, CPU_0 }
        }));
        CHECK(ResponseOf(input.Up().Wait(1)) == Response{ 1025, wire::StatusCode_Failed, { wire::StatusCode_NetworkError } });
        const Bytes response = ResponseBody(1);
        CHECK(input.Router().Completed(host_key, nst::PAYLOAD_TYPE_ACTUATION_RESPONSE_V1, response.data(), static_cast<uint16_t>(response.size())));
        input.Forward(RequestBody(1025, {
                                            { wire::KnobType_CPUPower, DEVICE_A, CPU_0 }
        }));
        REQUIRE(peer.WaitPayload(1024));
        CHECK(input.Up().Count() == 3); // Announcement, rejection, response.
    }
    SECTION("late responses cannot complete a reused id")
    {
        input.Forward(RequestBody(1, {
                                         { wire::KnobType_CPUPower, DEVICE_A, CPU_0 }
        }));
        REQUIRE(peer.WaitPayload(0));
        input.Router().ReplayAnnouncements(1, false);
        input.Router().ReplayAnnouncements(2, true);
        input.Forward(RequestBody(1, {
                                         { wire::KnobType_CPUPower, DEVICE_A, CPU_0 }
        }));
        CHECK(ResponseOf(input.Up().Wait(2)) == Response{ 1, wire::StatusCode_Failed, { wire::StatusCode_NetworkError } });
        const Bytes response = ResponseBody(1);
        CHECK_FALSE(input.Router().Completed(host_key, nst::PAYLOAD_TYPE_ACTUATION_RESPONSE_V1, response.data(), static_cast<uint16_t>(response.size())));
        CHECK(input.Up().Count() == 3);
        input.Forward(RequestBody(1, {
                                         { wire::KnobType_CPUPower, DEVICE_A, CPU_0 }
        }));
        REQUIRE(peer.WaitPayload(1));
        CHECK(input.Router().Completed(host_key, nst::PAYLOAD_TYPE_ACTUATION_RESPONSE_V1, response.data(), static_cast<uint16_t>(response.size())));
        CHECK(std::get<1>(ResponseOf(input.Up().Wait(3))) == wire::StatusCode_Ok);
        CHECK_FALSE(input.Router().Completed(host_key, nst::PAYLOAD_TYPE_ACTUATION_RESPONSE_V1, response.data(), static_cast<uint16_t>(response.size())));
        CHECK(input.Up().Count() == 4);
    }
    SECTION("host disconnect does not fail requests from a retired session")
    {
        input.Forward(RequestBody(1, {
                                         { wire::KnobType_CPUPower, DEVICE_A, CPU_0 }
        }));
        input.Router().ReplayAnnouncements(1, false);
        input.Router().RemoveHost(host_key);
        CHECK(input.Up().Count() == 1);
    }
}


TEST_CASE("Actuation router - replay filters devices taken over by another host", "[actuation][gateway]")
{
    router_test::Upstream upstream;
    ActuationRouter router([&](uint64_t, uint32_t payload_type_id, const uint8_t *data, uint16_t size) { upstream.Push(payload_type_id, data, size); }, {});
    nst::NetworkTransportTCP transport(
        nst::TcpEndpoint{
            nst::network::Role::LISTEN, nst::network::Endpoint{ "127.0.0.1", 0 },
             nst::TcpOptions()
    },
        {});
    flatbuffers::FlatBufferBuilder builder;
    const wire::DeviceLocator retained = WireDevice(DEVICE_B, CPU_0);
    const wire::DeviceLocator superseded = WireDevice(DEVICE_A, GPU_0);
    const auto descriptor = wire::CreateKnobDescriptor(builder, wire::KnobType_CPUPower, &retained);
    std::vector<flatbuffers::Offset<wire::KnobDescriptor>> descriptors(10000, descriptor);
    descriptors.push_back(wire::CreateKnobDescriptor(builder, wire::KnobType_GPUBasePower, &superseded));
    builder.Finish(wire::CreateActuationAnnouncementDirect(builder, &descriptors));
    const Bytes old(builder.GetBufferPointer(), builder.GetBufferPointer() + builder.GetSize());
    const Bytes current = AnnouncementBody({
        { wire::KnobType_GPUBasePower, DEVICE_A, GPU_1 }
    });
    const Bytes taken = AnnouncementBody({
        { wire::KnobType_GPUBasePower, DEVICE_A, GPU_0 }
    });
    router.Announce({ 0, 1 }, transport, nst::NetworkPeer(), old.data(), static_cast<uint16_t>(old.size()));
    router.Announce({ 0, 3 }, transport, nst::NetworkPeer(), taken.data(), static_cast<uint16_t>(taken.size()));
    router.Announce({ 0, 2 }, transport, nst::NetworkPeer(), current.data(), static_cast<uint16_t>(current.size()));
    router.ReplayAnnouncements(1, true);
    size_t devices = 0;
    for(size_t index = 0; index < 2; ++index)
    {
        const auto payload = upstream.Wait(index);
        const auto *announcement = flatbuffers::GetRoot<wire::ActuationAnnouncement>(payload.body.data());
        REQUIRE((announcement->knobs()->size() == 1 || announcement->knobs()->size() == 10000));
        CHECK(payload.body.size() <= old.size());
        const wire::DeviceLocator &device = *announcement->knobs()->Get(0)->device();
        const wire::DeviceLocator expected = device.device_urn().low() == WireDevice(DEVICE_A, GPU_1).device_urn().low() ? WireDevice(DEVICE_A, GPU_1) : WireDevice(DEVICE_B, CPU_0);
        CHECK(device.uuid().high() == expected.uuid().high());
        CHECK(device.index() == expected.index());
        devices += announcement->knobs()->size();
    }
    CHECK(devices == 10001);
    CHECK(upstream.Count() == 2); // Host 3 lost its only device and is not replayed as empty.
}


TEST_CASE("Actuation router - splits requests across hosts and merges responses in request order", "[actuation][gateway][tcp]")
{
    const auto reservation = nst::test::ReserveLoopbackPort();
    GatewayInput input(reservation.port);
    Recorder recorder;
    auto host_1 = nst::Nst::Create();
    nst::Device *device_a = host_1->AddDevice(IANA_ID, 1, 1);
    device_a->SetPowerKnobs(KnobType::CPU_POWER, { CPU_0 }, recorder.Callback(KnobType::CPU_POWER));
    device_a->SetPowerKnobs(KnobType::GPU_POWER, { GPU_0 }, recorder.Callback(KnobType::GPU_POWER));
    host_1->SetConfig(ConfigKey::ACTUATION_ENDPOINT_URL, ActuationURL(reservation.port));
    REQUIRE(input.Up().Wait(0).payload_type_id == nst::PAYLOAD_TYPE_ACTUATION_ANNOUNCEMENT_V1);
    auto host_2 = nst::Nst::Create();
    host_2->AddDevice(IANA_ID, 1, 2)->SetPowerKnobs(KnobType::GPU_POWER, { GPU_1 }, recorder.Callback(KnobType::GPU_POWER));
    host_2->SetConfig(ConfigKey::ACTUATION_ENDPOINT_URL, ActuationURL(reservation.port));
    REQUIRE(input.Up().Wait(1).payload_type_id == nst::PAYLOAD_TYPE_ACTUATION_ANNOUNCEMENT_V1);

    // Each host answers its own knobs; the gateway answers the unannounced device
    input.Forward(RequestBody(1, {
                                     { wire::KnobType_CPUPower, DEVICE_A, CPU_0 },
                                     { wire::KnobType_GPUBasePower, DEVICE_B, MakeLocator(0xEE, 7) },
                                     { wire::KnobType_GPUBasePower, DEVICE_A, NO_UUID_INDEX_0 },
                                     { wire::KnobType_CPUPower, DEVICE_C, CPU_0 },
                                     { wire::KnobType_GPUBasePower, DEVICE_B, GPU_1 }
    }));
    CHECK(ResponseOf(input.Up().Wait(2))
          == Response{
              1, wire::StatusCode_Failed, { wire::StatusCode_Ok, wire::StatusCode_InvalidKnob, wire::StatusCode_Ok, wire::StatusCode_InvalidKnob, wire::StatusCode_Ok }
    });
    CHECK(input.Up().Count() == 3); // The hosts' own responses are not relayed
    const std::vector<Call> calls = recorder.Calls();
    REQUIRE(calls.size() == 3);
    for(const Call &call : std::vector<Call>{
            { KnobType::CPU_POWER, CPU_0 },
            { KnobType::GPU_POWER, GPU_0 },
            { KnobType::GPU_POWER, GPU_1 }
    })
        CHECK(std::find(calls.begin(), calls.end(), call) != calls.end());
}


TEST_CASE("Actuation router - settles split requests as their hosts answer or leave", "[actuation][gateway][tcp]")
{
    const auto reservation = nst::test::ReserveLoopbackPort();
    GatewayInput input(reservation.port);
    auto host_a = std::make_unique<RawHost>(reservation.port);
    host_a->Send(nst::PAYLOAD_TYPE_ACTUATION_ANNOUNCEMENT_V1, AnnouncementBody({
                                                                  { wire::KnobType_CPUPower, DEVICE_A, CPU_0 }
    }));
    REQUIRE(input.Up().Wait(0).payload_type_id == nst::PAYLOAD_TYPE_ACTUATION_ANNOUNCEMENT_V1);
    auto host_b = std::make_unique<RawHost>(reservation.port);
    host_b->Send(nst::PAYLOAD_TYPE_ACTUATION_ANNOUNCEMENT_V1, AnnouncementBody({
                                                                  { wire::KnobType_GPUBasePower, DEVICE_B, GPU_1 },
                                                                  { wire::KnobType_GPUWPS,       DEVICE_B, GPU_1 }
    }));
    REQUIRE(input.Up().Wait(1).payload_type_id == nst::PAYLOAD_TYPE_ACTUATION_ANNOUNCEMENT_V1);
    const ActuationRouter::HostKey key_a{ 0, 1 }; // Connections are numbered in accept order
    const ActuationRouter::HostKey key_b{ 0, 2 };
    const Bytes split = RequestBody(1,
        {
            { wire::KnobType_CPUPower,     DEVICE_A, CPU_0 },
            { wire::KnobType_GPUBasePower, DEVICE_B, GPU_1 }
    },
        "manifest-7");
    const auto ok = static_cast<uint8_t>(wire::StatusCode_Ok);

    SECTION("each host receives only its knobs with the manifest version, and a departed host's fail with NetworkError")
    {
        input.Forward(split);
        const Bytes part = host_a->Request(0);
        const auto *request = flatbuffers::GetRoot<wire::ActuationRequest>(part.data());
        CHECK(request->request_id() == 1);
        REQUIRE(request->knobs()->size() == 1);
        CHECK(request->knobs()->Get(0)->knob_type() == wire::UKnob_CPUPowerKnob);
        REQUIRE(request->knobs_version());
        CHECK(request->knobs_version()->str() == "manifest-7");
        CHECK(flatbuffers::GetRoot<wire::ActuationRequest>(host_b->Request(0).data())->knobs()->size() == 1);
        host_a->Send(nst::PAYLOAD_TYPE_ACTUATION_RESPONSE_V1, ResponseBody(1));
        host_b.reset();
        CHECK(ResponseOf(input.Up().Wait(2))
              == Response{
                  1, wire::StatusCode_Failed, { wire::StatusCode_Ok, wire::StatusCode_NetworkError }
        });
        CHECK(input.Up().Count() == 3);
    }
    SECTION("a part answered with the wrong status count fails with InternalError")
    {
        input.Forward(split);
        host_a->Request(0);
        host_b->Request(0);
        const Bytes miscounted = ResponseBody(1, { ok, ok });
        const Bytes response = ResponseBody(1);
        CHECK(input.Router().Completed(key_a, nst::PAYLOAD_TYPE_ACTUATION_RESPONSE_V1, miscounted.data(), static_cast<uint16_t>(miscounted.size())));
        CHECK(input.Up().Count() == 2);
        CHECK(input.Router().Completed(key_b, nst::PAYLOAD_TYPE_ACTUATION_RESPONSE_V1, response.data(), static_cast<uint16_t>(response.size())));
        CHECK(ResponseOf(input.Up().Wait(2))
              == Response{
                  1, wire::StatusCode_Failed, { wire::StatusCode_InternalError, wire::StatusCode_Ok }
        });
    }
    SECTION("an id in flight is refused, and a merge from a retired session is not answered")
    {
        input.Forward(split);
        host_a->Request(0);
        host_b->Request(0);
        input.Forward(RequestBody(1, {
                                         { wire::KnobType_CPUPower, DEVICE_A, CPU_0 }
        }));
        CHECK(ResponseOf(input.Up().Wait(2)) == Response{ 1, wire::StatusCode_Failed, { wire::StatusCode_NetworkError } });
        CHECK(host_a->RequestCount() == 1);
        input.Router().ReplayAnnouncements(1, false);
        const Bytes response = ResponseBody(1);
        CHECK_FALSE(input.Router().Completed(key_a, nst::PAYLOAD_TYPE_ACTUATION_RESPONSE_V1, response.data(), static_cast<uint16_t>(response.size())));
        CHECK_FALSE(input.Router().Completed(key_b, nst::PAYLOAD_TYPE_ACTUATION_RESPONSE_V1, response.data(), static_cast<uint16_t>(response.size())));
        CHECK(input.Up().Count() == 3);
        // Settled, so the id is free again
        input.Forward(split);
        host_a->Request(1);
        host_b->Request(1);
    }
    SECTION("a full host refuses the whole split before any part is sent")
    {
        for(uint64_t id = 100; id < 100 + 1024; ++id)
            input.Forward(RequestBody(id, {
                                              { wire::KnobType_CPUPower, DEVICE_A, CPU_0 }
            }));
        input.Forward(split);
        CHECK(ResponseOf(input.Up().Wait(2))
              == Response{
                  1, wire::StatusCode_Failed, { wire::StatusCode_NetworkError, wire::StatusCode_NetworkError }
        });
        CHECK(host_b->RequestCount() == 0);
    }
    SECTION("split requests preserve shared knob tables and profile vectors")
    {
        flatbuffers::FlatBufferBuilder builder;
        const wire::DeviceLocator cpu = WireDevice(DEVICE_A, CPU_0);
        const wire::DeviceLocator gpu = WireDevice(DEVICE_B, GPU_1);
        const std::vector<uint16_t> profiles(20000, 7);
        const auto shared_profiles = builder.CreateVector(profiles);
        const auto shared_table = wire::CreateGPUWPSKnob(builder, &gpu, shared_profiles);
        const auto power = wire::CreateKnob(builder, wire::UKnob_CPUPowerKnob, wire::CreateCPUPowerKnob(builder, &cpu, 5.0F).Union());
        const auto first = wire::CreateKnob(builder, wire::UKnob_GPUWPSKnob, shared_table.Union());
        const auto second = wire::CreateKnob(builder, wire::UKnob_GPUWPSKnob, shared_table.Union());
        const auto third = wire::CreateKnob(builder, wire::UKnob_GPUWPSKnob, wire::CreateGPUWPSKnob(builder, &gpu, shared_profiles).Union());
        const std::vector<flatbuffers::Offset<wire::Knob>> knobs{ power, first, second, third, first };
        builder.Finish(wire::CreateActuationRequestDirect(builder, 1, &knobs));
        REQUIRE(builder.GetSize() <= UINT16_MAX);
        input.Forward(Bytes(builder.GetBufferPointer(), builder.GetBufferPointer() + builder.GetSize()));
        REQUIRE(input.Up().Count() == 2); // Neither part failed locally.

        host_a->Request(0);
        const Bytes part = host_b->Request(0);
        flatbuffers::Verifier verifier(part.data(), part.size());
        REQUIRE(verifier.VerifyBuffer<wire::ActuationRequest>(nullptr));
        CHECK(part.size() <= builder.GetSize());
        const auto *copied = flatbuffers::GetRoot<wire::ActuationRequest>(part.data())->knobs();
        REQUIRE(copied->size() == 4);
        CHECK(copied->Get(0) == copied->Get(3));
        CHECK(copied->Get(0)->knob_as_GPUWPSKnob() == copied->Get(1)->knob_as_GPUWPSKnob());
        const auto *copied_profiles = copied->Get(0)->knob_as_GPUWPSKnob()->profiles();
        REQUIRE(copied_profiles != nullptr);
        CHECK(copied_profiles == copied->Get(2)->knob_as_GPUWPSKnob()->profiles());
        CHECK(std::vector<uint16_t>(copied_profiles->begin(), copied_profiles->end()) == profiles);

        host_a->Send(nst::PAYLOAD_TYPE_ACTUATION_RESPONSE_V1, ResponseBody(1));
        host_b->Send(nst::PAYLOAD_TYPE_ACTUATION_RESPONSE_V1, ResponseBody(1, { ok, ok, ok, ok }));
        CHECK(ResponseOf(input.Up().Wait(2)) == Response{ 1, wire::StatusCode_Ok, std::vector<wire::StatusCode>(5, wire::StatusCode_Ok) });
    }
    SECTION("the gateway answers knobs without a device locator and copies the others whole")
    {
        flatbuffers::FlatBufferBuilder builder;
        const wire::DeviceLocator cpu = WireDevice(DEVICE_A, CPU_0);
        const wire::DeviceLocator gpu = WireDevice(DEVICE_B, GPU_1);
        const std::vector<uint16_t> profiles{ 3, 7 };
        const auto firmware = wire::CreateKnob(builder, wire::UKnob_FirmwareVersionKnob, wire::CreateFirmwareVersionKnobDirect(builder, "1.0").Union());
        const auto power = wire::CreateKnob(builder, wire::UKnob_CPUPowerKnob, wire::CreateCPUPowerKnob(builder, &cpu, 5.0F).Union());
        const auto wps = wire::CreateKnob(builder, wire::UKnob_GPUWPSKnob, wire::CreateGPUWPSKnobDirect(builder, &gpu, &profiles).Union());
        const std::vector<flatbuffers::Offset<wire::Knob>> knobs{ firmware, power, wps };
        builder.Finish(wire::CreateActuationRequestDirect(builder, 1, &knobs));
        input.Forward(Bytes(builder.GetBufferPointer(), builder.GetBufferPointer() + builder.GetSize()));

        const Bytes part_a = host_a->Request(0);
        const auto *knob_a = flatbuffers::GetRoot<wire::ActuationRequest>(part_a.data())->knobs();
        REQUIRE(knob_a->size() == 1);
        REQUIRE(knob_a->Get(0)->knob_as_CPUPowerKnob() != nullptr);
        CHECK(knob_a->Get(0)->knob_as_CPUPowerKnob()->value() == 5.0F);
        CHECK(knob_a->Get(0)->knob_as_CPUPowerKnob()->device()->index() == CPU_0.index);
        const Bytes part_b = host_b->Request(0);
        const auto *knob_b = flatbuffers::GetRoot<wire::ActuationRequest>(part_b.data())->knobs();
        REQUIRE(knob_b->size() == 1);
        REQUIRE(knob_b->Get(0)->knob_as_GPUWPSKnob() != nullptr);
        const auto *copied = knob_b->Get(0)->knob_as_GPUWPSKnob()->profiles();
        CHECK(std::vector<uint16_t>(copied->begin(), copied->end()) == profiles);

        host_a->Send(nst::PAYLOAD_TYPE_ACTUATION_RESPONSE_V1, ResponseBody(1));
        host_b->Send(nst::PAYLOAD_TYPE_ACTUATION_RESPONSE_V1, ResponseBody(1));
        CHECK(ResponseOf(input.Up().Wait(2))
              == Response{
                  1, wire::StatusCode_Failed, { wire::StatusCode_InvalidKnob, wire::StatusCode_Ok, wire::StatusCode_Ok }
        });
    }
}


TEST_CASE("Actuation router - routes, splits, and merges queries with their values", "[actuation][query][gateway][tcp]")
{
    const auto reservation = nst::test::ReserveLoopbackPort();
    GatewayInput input(reservation.port);
    Recorder recorder;
    auto host_1 = nst::Nst::Create();
    nst::Device *device_a = host_1->AddDevice(IANA_ID, 1, 1);
    device_a->SetPowerKnobs(KnobType::CPU_POWER, { CPU_0 }, recorder.Callback(KnobType::CPU_POWER), recorder.Query(KnobType::CPU_POWER, 210.0F));
    device_a->SetPowerKnobs(KnobType::GPU_POWER, { GPU_0 }, recorder.Callback(KnobType::GPU_POWER), recorder.Query(KnobType::GPU_POWER, 450.0F));
    host_1->SetConfig(ConfigKey::ACTUATION_ENDPOINT_URL, ActuationURL(reservation.port));
    REQUIRE(input.Up().Wait(0).payload_type_id == nst::PAYLOAD_TYPE_ACTUATION_ANNOUNCEMENT_V1);
    auto host_2 = nst::Nst::Create();
    host_2->AddDevice(IANA_ID, 1, 2)->SetPowerKnobs(KnobType::GPU_POWER, { GPU_1 }, recorder.Callback(KnobType::GPU_POWER), recorder.Query(KnobType::GPU_POWER, 300.0F));
    host_2->SetConfig(ConfigKey::ACTUATION_ENDPOINT_URL, ActuationURL(reservation.port));
    REQUIRE(input.Up().Wait(1).payload_type_id == nst::PAYLOAD_TYPE_ACTUATION_ANNOUNCEMENT_V1);

    // Wholly for one host: the locator is completed by index and the host's response relayed
    input.Forward(QueryBody(1,
                      {
                          { wire::KnobType_GPUBasePower, DEVICE_A, NO_UUID_INDEX_0 }
    }),
        nst::PAYLOAD_TYPE_QUERY_REQUEST_V1);
    CHECK(QueryResultOf(input.Up().Wait(2)) == QueryResult{ 1, wire::StatusCode_Ok, { Read(wire::StatusCode_Ok, wire::UKnob_GPUBasePowerWatts, GPU_0, 450.0F) } });

    // Split across both hosts, with a device no host announced answered by the gateway
    input.Forward(QueryBody(2,
                      {
                          { wire::KnobType_GPUBasePower, DEVICE_B, GPU_1 },
                          { wire::KnobType_CPUPower,     DEVICE_C, CPU_0 },
                          { wire::KnobType_CPUPower,     DEVICE_A, CPU_0 },
                          { wire::KnobType_GPUBasePower, DEVICE_A, GPU_0 }
    }),
        nst::PAYLOAD_TYPE_QUERY_REQUEST_V1);
    CHECK(QueryResultOf(input.Up().Wait(3))
          == QueryResult{
              2, wire::StatusCode_Failed,
              { Read(wire::StatusCode_Ok, wire::UKnob_GPUBasePowerWatts, GPU_1, 300.0F), Read(wire::StatusCode_InvalidKnob), Read(wire::StatusCode_Ok, wire::UKnob_CPUPowerKnob, CPU_0, 210.0F),
                                         Read(wire::StatusCode_Ok, wire::UKnob_GPUBasePowerWatts, GPU_0, 450.0F) }
    });

    // Wholly unannounced: answered locally with a query response
    input.Forward(QueryBody(3,
                      {
                          { wire::KnobType_CPUPower, DEVICE_C, CPU_0 }
    }),
        nst::PAYLOAD_TYPE_QUERY_REQUEST_V1);
    CHECK(QueryResultOf(input.Up().Wait(4)) == QueryResult{ 3, wire::StatusCode_Failed, { Read(wire::StatusCode_InvalidKnob) } });

    // A query that fails verification gets no response, and other payload types are ignored
    input.Forward({ 'n', 'o', 'p', 'e' }, nst::PAYLOAD_TYPE_QUERY_REQUEST_V1);
    input.Forward(QueryBody(4, {}), nst::PAYLOAD_TYPE_ACTUATION_ANNOUNCEMENT_V1);
    input.Forward(QueryBody(5, {}), nst::PAYLOAD_TYPE_QUERY_REQUEST_V1);
    CHECK(QueryResultOf(input.Up().Wait(5)) == QueryResult{ 5, wire::StatusCode_Ok, {} });
    CHECK(recorder.Queries().size() == 4);
    CHECK(recorder.Calls().empty());
}


TEST_CASE("Actuation router - settles split queries as their hosts answer or leave", "[actuation][query][gateway][tcp]")
{
    const auto reservation = nst::test::ReserveLoopbackPort();
    GatewayInput input(reservation.port);
    auto host_a = std::make_unique<RawHost>(reservation.port);
    host_a->Send(nst::PAYLOAD_TYPE_ACTUATION_ANNOUNCEMENT_V1, AnnouncementBody({
                                                                  { wire::KnobType_CPUPower, DEVICE_A, CPU_0 }
    }));
    REQUIRE(input.Up().Wait(0).payload_type_id == nst::PAYLOAD_TYPE_ACTUATION_ANNOUNCEMENT_V1);
    auto host_b = std::make_unique<RawHost>(reservation.port);
    host_b->Send(nst::PAYLOAD_TYPE_ACTUATION_ANNOUNCEMENT_V1, AnnouncementBody({
                                                                  { wire::KnobType_GPUBasePower, DEVICE_B, GPU_1 }
    }));
    REQUIRE(input.Up().Wait(1).payload_type_id == nst::PAYLOAD_TYPE_ACTUATION_ANNOUNCEMENT_V1);
    const ActuationRouter::HostKey key_a{ 0, 1 };
    const ActuationRouter::HostKey key_b{ 0, 2 };
    const Knob cpu{ wire::KnobType_CPUPower, DEVICE_A, CPU_0 };
    const Knob gpu{ wire::KnobType_GPUBasePower, DEVICE_B, GPU_1 };
    const Bytes split = QueryBody(1, { cpu, gpu }, "manifest-7");
    const auto ok = static_cast<uint8_t>(wire::StatusCode_Ok);
    const float none = std::numeric_limits<float>::quiet_NaN();

    SECTION("a split query keeps shared tables and every position")
    {
        flatbuffers::FlatBufferBuilder builder;
        const wire::DeviceLocator device_a = WireDevice(DEVICE_A, CPU_0);
        const wire::DeviceLocator device_b = WireDevice(DEVICE_B, GPU_1);
        std::vector<flatbuffers::Offset<wire::KnobDescriptor>> queries(2000, wire::CreateKnobDescriptor(builder, cpu.type, &device_a));
        queries.push_back(wire::CreateKnobDescriptor(builder, gpu.type, &device_b));
        builder.Finish(wire::CreateQueryRequestDirect(builder, 1, &queries));
        REQUIRE(builder.GetSize() <= UINT16_MAX);
        input.Forward(Bytes(builder.GetBufferPointer(), builder.GetBufferPointer() + builder.GetSize()), nst::PAYLOAD_TYPE_QUERY_REQUEST_V1);
        const Bytes part = host_a->Request(0, nst::PAYLOAD_TYPE_QUERY_REQUEST_V1);
        const auto *requests = flatbuffers::GetRoot<wire::QueryRequest>(part.data())->requests();
        REQUIRE(requests->size() == 2000);
        CHECK(requests->Get(0) == requests->Get(1999));
    }
    SECTION("a local query whose per-knob results cannot fit returns an overall failure")
    {
        flatbuffers::FlatBufferBuilder builder;
        const std::vector<flatbuffers::Offset<wire::KnobDescriptor>> queries(14000, wire::CreateKnobDescriptor(builder));
        builder.Finish(wire::CreateQueryRequestDirect(builder, 1, &queries));
        REQUIRE(builder.GetSize() <= UINT16_MAX);
        input.Forward(Bytes(builder.GetBufferPointer(), builder.GetBufferPointer() + builder.GetSize()), nst::PAYLOAD_TYPE_QUERY_REQUEST_V1);
        const auto payload = input.Up().Wait(2);
        REQUIRE(payload.payload_type_id == nst::PAYLOAD_TYPE_QUERY_RESPONSE_V1);
        flatbuffers::Verifier verifier(payload.body.data(), payload.body.size());
        REQUIRE(verifier.VerifyBuffer<wire::QueryResponse>(nullptr));
        const auto *response = flatbuffers::GetRoot<wire::QueryResponse>(payload.body.data());
        CHECK(response->request_id() == 1);
        CHECK(response->status() == wire::StatusCode_Failed);
        CHECK(response->responses() == nullptr);
        CHECK(response->knob_statuses() == nullptr);
    }
    SECTION("each host receives only its queries with the manifest version, and a departed host's fail with NetworkError")
    {
        input.Forward(split, nst::PAYLOAD_TYPE_QUERY_REQUEST_V1);
        const Bytes part = host_a->Request(0, nst::PAYLOAD_TYPE_QUERY_REQUEST_V1);
        const auto *request = flatbuffers::GetRoot<wire::QueryRequest>(part.data());
        CHECK(request->request_id() == 1);
        REQUIRE(request->requests()->size() == 1);
        CHECK(request->requests()->Get(0)->type() == wire::KnobType_CPUPower);
        REQUIRE(request->knobs_version());
        CHECK(request->knobs_version()->str() == "manifest-7");
        CHECK(flatbuffers::GetRoot<wire::QueryRequest>(host_b->Request(0, nst::PAYLOAD_TYPE_QUERY_REQUEST_V1).data())->requests()->size() == 1);
        host_a->Send(nst::PAYLOAD_TYPE_QUERY_RESPONSE_V1, QueryResponseBody(1, {
                                                                                   { ok, cpu, 99.0F }
        }));
        host_b.reset();
        CHECK(QueryResultOf(input.Up().Wait(2))
              == QueryResult{
                  1, wire::StatusCode_Failed, { Read(wire::StatusCode_Ok, wire::UKnob_CPUPowerKnob, CPU_0, 99.0F), Read(wire::StatusCode_NetworkError) }
        });
        CHECK(input.Up().Count() == 3);
    }
    SECTION("a part with miscounted values fails with InternalError, and a failed knob loses its value")
    {
        input.Forward(split, nst::PAYLOAD_TYPE_QUERY_REQUEST_V1);
        host_a->Request(0, nst::PAYLOAD_TYPE_QUERY_REQUEST_V1);
        host_b->Request(0, nst::PAYLOAD_TYPE_QUERY_REQUEST_V1);
        const Bytes miscounted = QueryResponseBody(1, {
                                                          { ok, cpu, 1.0F },
                                                          { ok, cpu, 2.0F }
        });
        const Bytes failed = QueryResponseBody(1, {
                                                      { static_cast<uint8_t>(wire::StatusCode_Failed), gpu, 5.0F }
        });
        CHECK(input.Router().Completed(key_a, nst::PAYLOAD_TYPE_QUERY_RESPONSE_V1, miscounted.data(), static_cast<uint16_t>(miscounted.size())));
        // An actuation response does not complete a pending query
        const Bytes actuation = ResponseBody(1);
        CHECK_FALSE(input.Router().Completed(key_b, nst::PAYLOAD_TYPE_ACTUATION_RESPONSE_V1, actuation.data(), static_cast<uint16_t>(actuation.size())));
        CHECK(input.Router().Completed(key_b, nst::PAYLOAD_TYPE_QUERY_RESPONSE_V1, failed.data(), static_cast<uint16_t>(failed.size())));
        CHECK(QueryResultOf(input.Up().Wait(2))
              == QueryResult{
                  1, wire::StatusCode_Failed, { Read(wire::StatusCode_InternalError), Read(wire::StatusCode_Failed) }
        });
    }
    SECTION("actuation and query requests may share an id while both are in flight")
    {
        input.Forward(RequestBody(1, { cpu }));
        input.Forward(QueryBody(1, { cpu }), nst::PAYLOAD_TYPE_QUERY_REQUEST_V1);
        host_a->Request(0);
        host_a->Request(1, nst::PAYLOAD_TYPE_QUERY_REQUEST_V1);
        CHECK(input.Up().Count() == 2); // Neither was refused as a duplicate.
        host_a->Send(nst::PAYLOAD_TYPE_QUERY_RESPONSE_V1, QueryResponseBody(1, {
                                                                                   { ok, cpu, 42.0F }
        }));
        CHECK(QueryResultOf(input.Up().Wait(2)) == QueryResult{ 1, wire::StatusCode_Ok, { Read(wire::StatusCode_Ok, wire::UKnob_CPUPowerKnob, CPU_0, 42.0F) } });
        host_a->Send(nst::PAYLOAD_TYPE_ACTUATION_RESPONSE_V1, ResponseBody(1));
        CHECK(ResponseOf(input.Up().Wait(3)) == Response{ 1, wire::StatusCode_Ok, { wire::StatusCode_Ok } });
        // A query id in flight is still refused
        input.Forward(QueryBody(2, { cpu }), nst::PAYLOAD_TYPE_QUERY_REQUEST_V1);
        input.Forward(QueryBody(2, { cpu }), nst::PAYLOAD_TYPE_QUERY_REQUEST_V1);
        CHECK(QueryResultOf(input.Up().Wait(4)) == QueryResult{ 2, wire::StatusCode_Failed, { Read(wire::StatusCode_NetworkError) } });
    }
    SECTION("a whole query fails with NetworkError when its host leaves")
    {
        input.Forward(QueryBody(3, { gpu, gpu }), nst::PAYLOAD_TYPE_QUERY_REQUEST_V1);
        host_b->Request(0, nst::PAYLOAD_TYPE_QUERY_REQUEST_V1);
        host_b.reset();
        CHECK(QueryResultOf(input.Up().Wait(2))
              == QueryResult{
                  3, wire::StatusCode_Failed, { Read(wire::StatusCode_NetworkError), Read(wire::StatusCode_NetworkError) }
        });
    }
    SECTION("a typed knob with no union table fails with InternalError")
    {
        input.Forward(split, nst::PAYLOAD_TYPE_QUERY_REQUEST_V1);
        host_a->Request(0, nst::PAYLOAD_TYPE_QUERY_REQUEST_V1);
        host_b->Request(0, nst::PAYLOAD_TYPE_QUERY_REQUEST_V1);
        host_a->Send(nst::PAYLOAD_TYPE_QUERY_RESPONSE_V1, QueryResponseBody(1, {
                                                                                   { ok, cpu, none }
        }));
        host_b->Send(nst::PAYLOAD_TYPE_QUERY_RESPONSE_V1, QueryResponseBody(1, {
                                                                                   { ok, gpu, 7.0F }
        }));
        CHECK(QueryResultOf(input.Up().Wait(2))
              == QueryResult{
                  1, wire::StatusCode_Failed, { Read(wire::StatusCode_InternalError), Read(wire::StatusCode_Ok, wire::UKnob_GPUBasePowerWatts, GPU_1, 7.0F) }
        });
    }
}
