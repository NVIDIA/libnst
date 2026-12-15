// SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>
#include <cstdint>
#include <cstring>
#include <future>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <tuple>
#include <utility>
#include <v1/actuation_generated.h>
#include <vector>
#include "network/network_transport_tcp.h"
#include "nst_api.h"
#include "nst_c.h"
#include "nst_defs.h"
#include "private/actuation_protocol.h"
#include "private/device_urn.h"
#include "support/callback_gate.h"
#include "support/tcp_peer.h"
#include "support/tcp_port.h"

using nst::ActuationStatus;
using nst::ConfigKey;
using nst::DeviceLocator;
using nst::DeviceURN;
using nst::KnobType;
using nst::test::Bytes;
using nst::test::TcpPeer;
namespace wire = nst::actuation::v1;

namespace actuation_test
{

struct KnobRequest
{
    wire::KnobType type; ///< mirrors the UKnob discriminant
    DeviceURN urn;
    DeviceLocator device;
    float watts;
};

struct KnobQuery
{
    wire::KnobType type;
    DeviceURN urn;
    DeviceLocator device;
};

using Call = std::tuple<KnobType, DeviceLocator, float>;
using Descriptor = std::tuple<wire::KnobType, DeviceURN, DeviceLocator>;
/// Status, returned knob type, and value of one queried knob
using Reading = std::tuple<wire::StatusCode, wire::UKnob, float>;

// Records callback invocations from any thread and answers with a per-locator status.
class Recorder
{
public:
    nst::PowerKnobCallback Callback(KnobType type)
    {
        return [this, type](const DeviceLocator &device, float watts)
        {
            std::scoped_lock lock(_mutex);
            _calls.emplace_back(type, device, watts);
            const auto status = _statuses.find(device);
            return status == _statuses.end() ? ActuationStatus::OK : status->second;
        };
    }

    // Reads the value set by Value(), or the last one actuated; queries are recorded with a zero value.
    nst::PowerKnobQueryCallback Query(KnobType type)
    {
        return [this, type](const DeviceLocator &device, float &watts)
        {
            std::scoped_lock lock(_mutex);
            _queries.emplace_back(type, device, 0.0F);
            const auto value = _values.find(device);
            watts = value == _values.end() ? 0.0F : value->second;
            const auto status = _statuses.find(device);
            return status == _statuses.end() ? ActuationStatus::OK : status->second;
        };
    }

    void Answer(const DeviceLocator &device, ActuationStatus status)
    {
        std::scoped_lock lock(_mutex);
        _statuses[device] = status;
    }

    void Value(const DeviceLocator &device, float watts)
    {
        std::scoped_lock lock(_mutex);
        _values[device] = watts;
    }

    std::vector<Call> Queries()
    {
        std::scoped_lock lock(_mutex);
        return _queries;
    }

    std::vector<Call> Calls()
    {
        std::scoped_lock lock(_mutex);
        return _calls;
    }

private:
    std::mutex _mutex;
    std::vector<Call> _calls;
    std::vector<Call> _queries;
    std::map<DeviceLocator, ActuationStatus> _statuses;
    std::map<DeviceLocator, float> _values;
};

}

using actuation_test::Call;
using actuation_test::Descriptor;
using actuation_test::KnobQuery;
using actuation_test::KnobRequest;
using actuation_test::Reading;
using actuation_test::Recorder;

constexpr uint32_t IANA_ID = 32473;


static DeviceLocator MakeLocator(uint8_t fill, uint32_t index)
{
    DeviceLocator device{ {}, index };
    device.uuid.fill(fill);
    return device;
}


static const DeviceURN DEVICE_A = nst::make_device_urn(IANA_ID, 1, 1);
static const DeviceURN DEVICE_B = nst::make_device_urn(IANA_ID, 1, 2);
static const DeviceLocator CPU_0 = MakeLocator(0xC0, 0);
static const DeviceLocator GPU_0 = MakeLocator(0xA0, 0);
static const DeviceLocator GPU_1 = MakeLocator(0xA0, 1);


// Telemetry serializes DeviceURN as these 16 bytes; actuation must match them
static wire::UUID WireURN(const DeviceURN &urn)
{
    wire::UUID uuid;
    static_assert(sizeof(uuid) == sizeof(urn));
    memcpy(static_cast<void *>(&uuid), &urn, sizeof(uuid));
    return uuid;
}


static DeviceURN URNOf(const wire::UUID &uuid)
{
    DeviceURN urn{};
    memcpy(&urn, &uuid, sizeof(urn));
    return urn;
}


static wire::DeviceLocator WireDevice(const DeviceURN &urn, const DeviceLocator &device)
{
    wire::UUID uuid;
    memcpy(static_cast<void *>(&uuid), device.uuid.data(), sizeof(uuid));
    return wire::DeviceLocator(WireURN(urn), uuid, device.index);
}


static DeviceLocator DeviceOf(const wire::DeviceLocator &device)
{
    DeviceLocator result{ {}, device.index() };
    memcpy(result.uuid.data(), &device.uuid(), result.uuid.size());
    return result;
}


static flatbuffers::Offset<wire::Knob> CreateKnob(flatbuffers::FlatBufferBuilder &builder, const KnobRequest &knob)
{
    const wire::DeviceLocator device = WireDevice(knob.urn, knob.device);
    flatbuffers::Offset<void> table;
    switch(knob.type)
    {
    case wire::KnobType_None:
        break;
    case wire::KnobType_GPUBasePower:
        table = wire::CreateGPUBasePowerWatts(builder, &device, knob.watts).Union();
        break;
    case wire::KnobType_GPUWPS:
    {
        const std::vector<uint16_t> profiles{ 1 };
        table = wire::CreateGPUWPSKnobDirect(builder, &device, &profiles).Union();
        break;
    }
    case wire::KnobType_FirmwareVersion:
        table = wire::CreateFirmwareVersionKnobDirect(builder, "1.0").Union();
        break;
    default:
        // CPUPower, and the table of an unknown union type
        table = wire::CreateCPUPowerKnob(builder, &device, knob.watts).Union();
        break;
    }
    return wire::CreateKnob(builder, static_cast<wire::UKnob>(knob.type), table);
}


static Bytes BodyOf(flatbuffers::FlatBufferBuilder &builder, uint64_t request_id, const std::vector<flatbuffers::Offset<wire::Knob>> &knobs)
{
    builder.Finish(wire::CreateActuationRequestDirect(builder, request_id, &knobs));
    return Bytes(builder.GetBufferPointer(), builder.GetBufferPointer() + builder.GetSize());
}


static Bytes RequestBody(uint64_t request_id, const std::vector<KnobRequest> &requests)
{
    flatbuffers::FlatBufferBuilder builder;
    std::vector<flatbuffers::Offset<wire::Knob>> knobs;
    for(const KnobRequest &knob : requests)
        knobs.push_back(CreateKnob(builder, knob));
    return BodyOf(builder, request_id, knobs);
}


template<typename Root>
static const Root *Verified(const Bytes &body)
{
    flatbuffers::Verifier verifier(body.data(), body.size());
    REQUIRE(verifier.VerifyBuffer<Root>(nullptr));
    return flatbuffers::GetRoot<Root>(body.data());
}


// The response points into storage, which must outlive it.
static const wire::ActuationResponse *ResponseOf(const std::optional<Bytes> &reply, Bytes &storage)
{
    REQUIRE(reply);
    storage = *reply;
    return Verified<wire::ActuationResponse>(storage);
}


static std::vector<wire::StatusCode> StatusesOf(const wire::ActuationResponse &response)
{
    REQUIRE(response.knob_statuses());
    std::vector<wire::StatusCode> statuses;
    for(const uint8_t status : *response.knob_statuses())
        statuses.push_back(static_cast<wire::StatusCode>(status));
    return statuses;
}


static std::vector<Descriptor> DescriptorsOf(const wire::ActuationAnnouncement &announcement)
{
    std::vector<Descriptor> descriptors;
    REQUIRE(announcement.knobs());
    for(const wire::KnobDescriptor *knob : *announcement.knobs())
    {
        REQUIRE(knob->device());
        descriptors.emplace_back(knob->type(), URNOf(knob->device()->device_urn()), DeviceOf(*knob->device()));
    }
    return descriptors;
}


static Bytes QueryBody(uint64_t request_id, const std::vector<KnobQuery> &queries)
{
    flatbuffers::FlatBufferBuilder builder;
    std::vector<flatbuffers::Offset<wire::KnobDescriptor>> requests;
    for(const KnobQuery &query : queries)
    {
        const wire::DeviceLocator device = WireDevice(query.urn, query.device);
        requests.push_back(wire::CreateKnobDescriptor(builder, query.type, &device));
    }
    builder.Finish(wire::CreateQueryRequestDirect(builder, request_id, &requests));
    return Bytes(builder.GetBufferPointer(), builder.GetBufferPointer() + builder.GetSize());
}


static std::vector<Reading> ReadingsOf(const wire::QueryResponse &response)
{
    REQUIRE(response.responses());
    REQUIRE(response.knob_statuses());
    REQUIRE(response.responses()->size() == response.knob_statuses()->size());
    std::vector<Reading> readings;
    for(flatbuffers::uoffset_t index = 0; index < response.responses()->size(); ++index)
    {
        const wire::Knob *knob = response.responses()->Get(index);
        float watts = 0;
        if(const auto *cpu = knob->knob_as_CPUPowerKnob())
            watts = cpu->value();
        else if(const auto *gpu = knob->knob_as_GPUBasePowerWatts())
            watts = gpu->value();
        readings.emplace_back(static_cast<wire::StatusCode>(response.knob_statuses()->Get(index)), knob->knob_type(), watts);
    }
    return readings;
}


// DEVICE_A has one CPU knob that can also be read; DEVICE_B has two GPU knobs that cannot.
static std::shared_ptr<const nst::ActuationState> MakeState(Recorder &recorder)
{
    std::map<DeviceURN, nst::DeviceKnobs> devices;
    devices[DEVICE_A][KnobType::CPU_POWER] = nst::PowerKnobs{ { CPU_0 }, recorder.Callback(KnobType::CPU_POWER), recorder.Query(KnobType::CPU_POWER) };
    devices[DEVICE_B][KnobType::GPU_POWER] = nst::PowerKnobs{
        { GPU_0, GPU_1 },
        recorder.Callback(KnobType::GPU_POWER), {}
    };
    return nst::make_actuation_state(std::move(devices));
}


static std::optional<Bytes> Handle(const nst::ActuationState &state, const Bytes &body, uint32_t iana_id = nst::IANA_NVIDIA_ID, uint32_t payload_type_id = nst::PAYLOAD_TYPE_ACTUATION_REQUEST_V1)
{
    return nst::handle_actuation_payload(state, iana_id, payload_type_id, body.data(), body.size());
}


static std::optional<Bytes> HandleQuery(const nst::ActuationState &state, const Bytes &body, uint32_t payload_type_id = nst::PAYLOAD_TYPE_QUERY_REQUEST_V1)
{
    return nst::handle_query_payload(state, nst::IANA_NVIDIA_ID, payload_type_id, body.data(), body.size());
}


TEST_CASE("Actuation - announcement lists every knob with its device", "[actuation]")
{
    Recorder recorder;
    const auto state = MakeState(recorder);

    CHECK(DescriptorsOf(*Verified<wire::ActuationAnnouncement>(state->announcement))
          == std::vector<Descriptor>{
              { wire::KnobType_CPUPower,     DEVICE_A, CPU_0 },
              { wire::KnobType_GPUBasePower, DEVICE_B, GPU_0 },
              { wire::KnobType_GPUBasePower, DEVICE_B, GPU_1 }
    });
}


TEST_CASE("Actuation - request routes knobs by device and locator", "[actuation]")
{
    Recorder recorder;
    recorder.Answer(GPU_0, ActuationStatus::FAILED);
    recorder.Answer(GPU_1, ActuationStatus::INVALID_VALUE);
    recorder.Answer(CPU_0, ActuationStatus::NETWORK_ERROR);
    const auto state = MakeState(recorder);

    Bytes storage;
    const auto reply = Handle(*state,
        RequestBody(42, {
                            { wire::KnobType_GPUBasePower, DEVICE_B, GPU_1, -1.0F  },
                            { wire::KnobType_GPUBasePower, DEVICE_B, GPU_0, 300.0F },
                            { wire::KnobType_CPUPower,     DEVICE_A, CPU_0, 250.5F }
    }));

    CHECK(recorder.Calls()
          == std::vector<Call>{
              { KnobType::GPU_POWER, GPU_1, -1.0F  },
              { KnobType::GPU_POWER, GPU_0, 300.0F },
              { KnobType::CPU_POWER, CPU_0, 250.5F }
    });
    const auto *response = ResponseOf(reply, storage);
    CHECK(response->request_id() == 42);
    CHECK(response->status() == wire::StatusCode_Failed);
    CHECK(StatusesOf(*response) == std::vector<wire::StatusCode>{ wire::StatusCode_InvalidValue, wire::StatusCode_Failed, wire::StatusCode_NetworkError });
}


TEST_CASE("Actuation - unsupported types and invalid knobs are rejected without actuating", "[actuation]")
{
    Recorder recorder;
    const auto state = MakeState(recorder);
    const DeviceURN unknown_device = nst::make_device_urn(IANA_ID, 1, 3);

    flatbuffers::FlatBufferBuilder builder;
    std::vector<flatbuffers::Offset<wire::Knob>> knobs;
    for(const KnobRequest &knob : std::vector<KnobRequest>{
            { wire::KnobType_None, DEVICE_A, CPU_0, 1.0F },
            { static_cast<wire::KnobType>(9), DEVICE_A, CPU_0, 1.0F },
            { wire::KnobType_GPUWPS, DEVICE_B, GPU_0, 1.0F },
            { wire::KnobType_FirmwareVersion, DEVICE_A, CPU_0, 1.0F },
            { wire::KnobType_GPUBasePower, DEVICE_A, GPU_0, 1.0F },
            { wire::KnobType_CPUPower, unknown_device, CPU_0, 1.0F },
            { wire::KnobType_GPUBasePower, DEVICE_B, MakeLocator(0xA0, 2), 1.0F },
            { wire::KnobType_CPUPower, DEVICE_A, GPU_0, 1.0F }
    })
        knobs.push_back(CreateKnob(builder, knob));
    // A union type without its table, and a power knob without its device
    knobs.push_back(wire::CreateKnob(builder, wire::UKnob_CPUPowerKnob));
    knobs.push_back(wire::CreateKnob(builder, wire::UKnob_CPUPowerKnob, wire::CreateCPUPowerKnob(builder, nullptr, 1.0F).Union()));

    Bytes storage;
    const auto reply = Handle(*state, BodyOf(builder, 9, knobs));

    CHECK(recorder.Calls().empty());
    CHECK(StatusesOf(*ResponseOf(reply, storage))
          == std::vector<wire::StatusCode>{ wire::StatusCode_Unsupported, wire::StatusCode_Unsupported, wire::StatusCode_Unsupported, wire::StatusCode_Unsupported, wire::StatusCode_Unsupported,
              wire::StatusCode_InvalidKnob, wire::StatusCode_InvalidKnob, wire::StatusCode_InvalidKnob, wire::StatusCode_InvalidKnob, wire::StatusCode_InvalidKnob });
}


TEST_CASE("Actuation - payloads that are not valid requests get no reply and do not actuate", "[actuation]")
{
    Recorder recorder;
    const auto state = MakeState(recorder);
    const Bytes valid = RequestBody(1, {
                                           { wire::KnobType_CPUPower, DEVICE_A, CPU_0, 1.0F }
    });

    uint32_t iana_id = nst::IANA_NVIDIA_ID;
    uint32_t payload_type_id = nst::PAYLOAD_TYPE_ACTUATION_REQUEST_V1;
    Bytes body;
    SECTION("empty") {}
    SECTION("truncated")
    {
        body.assign(valid.begin(), valid.begin() + 6);
    }
    SECTION("unverifiable")
    {
        body = valid;
        body[0] = 0xff;
    }
    SECTION("another IANA ID")
    {
        body = valid;
        iana_id = nst::IANA_OCP_ID;
    }
    SECTION("another payload type")
    {
        body = valid;
        payload_type_id = nst::PAYLOAD_TYPE_ACTUATION_ANNOUNCEMENT_V1;
    }

    CHECK_FALSE(Handle(*state, body, iana_id, payload_type_id).has_value());
    CHECK(recorder.Calls().empty());
}


TEST_CASE("Query - reads registered knobs and echoes their locators in request order", "[actuation][query]")
{
    Recorder recorder;
    recorder.Value(CPU_0, 95.5F);
    const auto state = MakeState(recorder);
    const DeviceURN unknown_device = nst::make_device_urn(IANA_ID, 1, 3);

    Bytes storage;
    const auto reply = HandleQuery(*state, QueryBody(77, {
                                                             { wire::KnobType_CPUPower, DEVICE_A, CPU_0 },
                                                             { wire::KnobType_GPUBasePower, DEVICE_B, GPU_0 }, // registered without a query callback
                                                             { wire::KnobType_CPUPower, unknown_device, CPU_0 },
                                                             { wire::KnobType_GPUBasePower, DEVICE_B, MakeLocator(0xA0, 2) },
                                                             { wire::KnobType_GPUWPS, DEVICE_B, GPU_0 },
                                                             { wire::KnobType_None, DEVICE_A, CPU_0 },
                                                             { wire::KnobType_CPUPower, DEVICE_A, CPU_0 }
    }));
    REQUIRE(reply);
    storage = *reply;
    const auto *response = Verified<wire::QueryResponse>(storage);
    CHECK(response->request_id() == 77);
    CHECK(response->status() == wire::StatusCode_Failed);
    CHECK(ReadingsOf(*response)
          == std::vector<Reading>{
              { wire::StatusCode_Ok,          wire::UKnob_CPUPowerKnob, 95.5F },
              { wire::StatusCode_Unsupported, wire::UKnob_NONE,         0.0F  },
              { wire::StatusCode_InvalidKnob, wire::UKnob_NONE,         0.0F  },
              { wire::StatusCode_InvalidKnob, wire::UKnob_NONE,         0.0F  },
              { wire::StatusCode_Unsupported, wire::UKnob_NONE,         0.0F  },
              { wire::StatusCode_Unsupported, wire::UKnob_NONE,         0.0F  },
              { wire::StatusCode_Ok,          wire::UKnob_CPUPowerKnob, 95.5F }
    });
    // The value carries the full locator it was read from
    const wire::DeviceLocator &device = *response->responses()->Get(0)->knob_as_CPUPowerKnob()->device();
    CHECK(URNOf(device.device_urn()) == DEVICE_A);
    CHECK(DeviceOf(device) == CPU_0);
    CHECK(recorder.Calls().empty());
    CHECK(recorder.Queries()
          == std::vector<Call>{
              { KnobType::CPU_POWER, CPU_0, 0.0F },
              { KnobType::CPU_POWER, CPU_0, 0.0F }
    });

    SECTION("a callback's failure is reported without a value")
    {
        recorder.Answer(CPU_0, ActuationStatus::FAILED);
        const auto failed = HandleQuery(*state, QueryBody(78, {
                                                                  { wire::KnobType_CPUPower, DEVICE_A, CPU_0 }
        }));
        REQUIRE(failed);
        storage = *failed;
        response = Verified<wire::QueryResponse>(storage);
        CHECK(response->status() == wire::StatusCode_Failed);
        CHECK(ReadingsOf(*response)
              == std::vector<Reading>{
                  { wire::StatusCode_Failed, wire::UKnob_NONE, 0.0F }
        });
    }
    SECTION("an empty query succeeds with no values")
    {
        const auto empty = HandleQuery(*state, QueryBody(79, {}));
        REQUIRE(empty);
        storage = *empty;
        response = Verified<wire::QueryResponse>(storage);
        CHECK(response->status() == wire::StatusCode_Ok);
        CHECK(ReadingsOf(*response).empty());
    }
}


TEST_CASE("Query - oversized replies return a bounded failure", "[actuation][query]")
{
    const size_t count = GENERATE(2000, 14000);
    Recorder recorder;
    const auto state = MakeState(recorder);
    flatbuffers::FlatBufferBuilder builder;
    const wire::DeviceLocator device = WireDevice(DEVICE_A, CPU_0);
    const std::vector<flatbuffers::Offset<wire::KnobDescriptor>> requests(count, wire::CreateKnobDescriptor(builder, wire::KnobType_CPUPower, &device));
    builder.Finish(wire::CreateQueryRequestDirect(builder, 77, &requests));
    REQUIRE(builder.GetSize() <= nst::ACTUATION_MAX_PAYLOAD_SIZE);
    const auto reply = HandleQuery(*state, Bytes(builder.GetBufferPointer(), builder.GetBufferPointer() + builder.GetSize()));
    REQUIRE(reply);
    REQUIRE(reply->size() <= nst::ACTUATION_MAX_PAYLOAD_SIZE);
    const auto *response = Verified<wire::QueryResponse>(*reply);
    CHECK(response->request_id() == 77);
    CHECK(response->status() == wire::StatusCode_Failed);
    if(count == 2000)
        CHECK(ReadingsOf(*response) == std::vector<Reading>(count, { wire::StatusCode_InternalError, wire::UKnob_NONE, 0.0F }));
    else
    {
        CHECK(response->responses() == nullptr);
        CHECK(response->knob_statuses() == nullptr);
    }
}


TEST_CASE("Query - payloads that are not valid queries get no reply", "[actuation][query]")
{
    Recorder recorder;
    const auto state = MakeState(recorder);
    const Bytes valid = QueryBody(1, {
                                         { wire::KnobType_CPUPower, DEVICE_A, CPU_0 }
    });

    uint32_t payload_type_id = nst::PAYLOAD_TYPE_QUERY_REQUEST_V1;
    Bytes body;
    SECTION("empty") {}
    SECTION("truncated")
    {
        body.assign(valid.begin(), valid.begin() + 6);
    }
    SECTION("unverifiable")
    {
        body = valid;
        body[0] = 0xff;
    }
    SECTION("the actuation request type")
    {
        body = valid;
        payload_type_id = nst::PAYLOAD_TYPE_ACTUATION_REQUEST_V1;
    }

    CHECK_FALSE(HandleQuery(*state, body, payload_type_id).has_value());
    CHECK(recorder.Queries().empty());
    // Nor is a query mistaken for an actuation request
    CHECK_FALSE(Handle(*state, valid, nst::IANA_NVIDIA_ID, nst::PAYLOAD_TYPE_QUERY_REQUEST_V1).has_value());
}


TEST_CASE("Actuation - configuration is validated", "[actuation]")
{
    auto nst = nst::Nst::Create();
    nst::Device *device = nst->AddDevice(IANA_ID, 1, 1);
    const auto callback = [](const DeviceLocator &, float) { return ActuationStatus::OK; };

    REQUIRE_THROWS_WITH(device->SetPowerKnobs(KnobType::GPU_POWER, { GPU_0, GPU_1, GPU_0 }, callback), Catch::Matchers::ContainsSubstring("duplicate knob device"));
    REQUIRE_THROWS_WITH(device->SetPowerKnobs(KnobType::CPU_POWER, { CPU_0 }, nullptr), Catch::Matchers::ContainsSubstring("callback is required"));
    REQUIRE_THROWS_WITH(device->SetPowerKnobs(KnobType::CPU_POWER, { CPU_0 }, nullptr, nullptr), Catch::Matchers::ContainsSubstring("callback is required"));
    // A query callback alone registers a read-only knob
    device->SetPowerKnobs(KnobType::CPU_POWER, { CPU_0 }, nullptr, [](const DeviceLocator &, float &) { return ActuationStatus::OK; });
    REQUIRE_THROWS_WITH(device->SetPowerKnobs(static_cast<KnobType>(9), { CPU_0 }, callback), Catch::Matchers::ContainsSubstring("unsupported knob type"));
    std::vector<DeviceLocator> too_many;
    for(uint32_t index = 0; index < 3000; ++index)
        too_many.push_back(MakeLocator(0, index));
    REQUIRE_THROWS_WITH(device->SetPowerKnobs(KnobType::GPU_POWER, too_many, callback), Catch::Matchers::ContainsSubstring("exceeds"));
    device->SetPowerKnobs(KnobType::CPU_POWER, {}, nullptr);

    REQUIRE_THROWS_WITH(nst->SetConfig(ConfigKey::ACTUATION_ENDPOINT_URL, std::string("udp://127.0.0.1:1")), Catch::Matchers::ContainsSubstring("requires a tcp://"));
    REQUIRE_THROWS(nst->SetConfig(ConfigKey::ACTUATION_ENDPOINT_URL, std::string("not a url")));
    CHECK(std::get<std::string>(nst->GetConfig(ConfigKey::ACTUATION_ENDPOINT_URL)).empty());
}


namespace actuation_test
{

// A controller listening for libnst's actuation channel.
class Controller
{
public:
    explicit Controller(uint16_t port)
        : _transport(
              nst::TcpEndpoint{
                  nst::network::Role::LISTEN, nst::network::Endpoint{ "127.0.0.1", port },
                   nst::TcpOptions()
    },
              _peer.Handlers())
    {
        _transport.SetPacketSize(sizeof(nst::ContainerHeader) + sizeof(nst::PayloadHeader) + nst::ACTUATION_MAX_PAYLOAD_SIZE);
        _transport.Start();
    }

    TcpPeer &Peer()
    {
        return _peer;
    }

    const wire::ActuationAnnouncement *Announcement(size_t index, Bytes &storage)
    {
        storage = Payload(index, nst::PAYLOAD_TYPE_ACTUATION_ANNOUNCEMENT_V1);
        return Verified<wire::ActuationAnnouncement>(storage);
    }

    const wire::ActuationResponse *Response(size_t index, Bytes &storage)
    {
        storage = Payload(index, nst::PAYLOAD_TYPE_ACTUATION_RESPONSE_V1);
        return Verified<wire::ActuationResponse>(storage);
    }

    const wire::QueryResponse *QueryResponse(size_t index, Bytes &storage)
    {
        storage = Payload(index, nst::PAYLOAD_TYPE_QUERY_RESPONSE_V1);
        return Verified<wire::QueryResponse>(storage);
    }

    // Sends one ActuationRequest, or another request, payload body.
    void Send(const Bytes &request, uint32_t payload_type_id = nst::PAYLOAD_TYPE_ACTUATION_REQUEST_V1)
    {
        // libnst is the only peer of a controller
        REQUIRE(_peer.WaitConnected(1));
        nst::NetworkPeer peer;
        peer.connection = _peer.Connected(0);
        REQUIRE(_transport.AddPayload(nst::IANA_NVIDIA_ID, payload_type_id, request.data(), static_cast<uint16_t>(request.size())));
        REQUIRE(_transport.DispatchPayloads(&peer));
    }

private:
    Bytes Payload(size_t index, uint32_t payload_type_id)
    {
        const auto payload = _peer.WaitPayload(index);
        REQUIRE(payload);
        REQUIRE(payload->iana_id == nst::IANA_NVIDIA_ID);
        REQUIRE(payload->payload_type_id == payload_type_id);
        return payload->data;
    }

    TcpPeer _peer;
    nst::NetworkTransportTCP _transport;
};

}

using actuation_test::Controller;


static std::string ActuationURL(uint16_t port)
{
    return "tcp://127.0.0.1:" + std::to_string(port) + "?reconnect_min_ms=10&reconnect_max_ms=20";
}


TEST_CASE("Actuation - announces on connect whatever the configuration order", "[actuation][tcp]")
{
    const auto reservation = nst::test::ReserveLoopbackPort();
    Controller controller(reservation.port);
    Recorder recorder;
    auto nst = nst::Nst::Create();

    const bool endpoint_first = GENERATE(true, false);
    if(endpoint_first)
        nst->SetConfig(ConfigKey::ACTUATION_ENDPOINT_URL, ActuationURL(reservation.port));
    nst->AddDevice(IANA_ID, 1, 2)->SetPowerKnobs(KnobType::GPU_POWER, { GPU_1, GPU_0 }, recorder.Callback(KnobType::GPU_POWER));
    if(!endpoint_first)
        nst->SetConfig(ConfigKey::ACTUATION_ENDPOINT_URL, ActuationURL(reservation.port));

    Bytes storage;
    // A channel that connects before the knobs are registered announces nothing until they are
    CHECK(DescriptorsOf(*controller.Announcement(0, storage))
          == std::vector<Descriptor>{
              { wire::KnobType_GPUBasePower, DEVICE_B, GPU_0 },
              { wire::KnobType_GPUBasePower, DEVICE_B, GPU_1 }
    });
    CHECK(std::get<std::string>(nst->GetConfig(ConfigKey::ACTUATION_ENDPOINT_URL)) == ActuationURL(reservation.port));
}


TEST_CASE("Actuation - announces an empty set only to withdraw knobs", "[actuation][tcp]")
{
    const auto reservation = nst::test::ReserveLoopbackPort();
    Controller controller(reservation.port);
    Recorder recorder;
    auto nst = nst::Nst::Create();
    nst::Device *device = nst->AddDevice(IANA_ID, 1, 1);
    const std::string endpoint = ActuationURL(reservation.port);
    nst->SetConfig(ConfigKey::ACTUATION_ENDPOINT_URL, endpoint);
    const Bytes request = RequestBody(1, {
                                             { wire::KnobType_CPUPower, DEVICE_A, CPU_0, 100.0F }
    });
    const std::vector<wire::StatusCode> invalid{ wire::StatusCode_InvalidKnob };

    // Each response orders the payloads: an announcement sent before it would take its index
    Bytes storage;
    controller.Send(request);
    CHECK(StatusesOf(*controller.Response(0, storage)) == invalid);
    device->SetPowerKnobs(KnobType::CPU_POWER, {}, nullptr);
    nst->SetConfig(ConfigKey::ACTUATION_ENDPOINT_URL, endpoint);
    controller.Send(request);
    CHECK(StatusesOf(*controller.Response(1, storage)) == invalid);

    device->SetPowerKnobs(KnobType::CPU_POWER, { CPU_0 }, recorder.Callback(KnobType::CPU_POWER));
    CHECK(DescriptorsOf(*controller.Announcement(2, storage))
          == std::vector<Descriptor>{
              { wire::KnobType_CPUPower, DEVICE_A, CPU_0 }
    });
    device->SetPowerKnobs(KnobType::CPU_POWER, {}, nullptr);
    CHECK(DescriptorsOf(*controller.Announcement(3, storage)).empty());

    device->SetPowerKnobs(KnobType::CPU_POWER, {}, nullptr);
    controller.Send(request);
    CHECK(StatusesOf(*controller.Response(4, storage)) == invalid);
    CHECK(recorder.Calls().empty());
}


TEST_CASE("Actuation - request round trip, re-announcement, device removal, and reconnect over TCP", "[actuation][tcp]")
{
    const auto reservation = nst::test::ReserveLoopbackPort();
    auto controller = std::make_unique<Controller>(reservation.port);
    Recorder recorder;
    auto nst = nst::Nst::Create();
    nst->AddDevice(IANA_ID, 1, 1)->SetPowerKnobs(KnobType::CPU_POWER, { CPU_0 }, recorder.Callback(KnobType::CPU_POWER));
    nst->SetConfig(ConfigKey::ACTUATION_ENDPOINT_URL, ActuationURL(reservation.port));

    Bytes storage;
    REQUIRE(controller->Announcement(0, storage)->knobs()->size() == 1);

    // A malformed request is dropped and the connection keeps serving requests
    controller->Send({ 'n', 'o', 'p', 'e' });
    controller->Send(RequestBody(11, {
                                         { wire::KnobType_CPUPower, DEVICE_A, CPU_0, 120.0F }
    }));
    const auto *response = controller->Response(1, storage);
    CHECK(response->request_id() == 11);
    CHECK(response->status() == wire::StatusCode_Ok);
    CHECK(StatusesOf(*response) == std::vector<wire::StatusCode>{ wire::StatusCode_Ok });
    CHECK(recorder.Calls()
          == std::vector<Call>{
              { KnobType::CPU_POWER, CPU_0, 120.0F }
    });

    nst::Device *device_b = nst->AddDevice(IANA_ID, 1, 2);
    device_b->SetPowerKnobs(KnobType::GPU_POWER, { GPU_0 }, recorder.Callback(KnobType::GPU_POWER));
    CHECK(controller->Announcement(2, storage)->knobs()->size() == 2);
    nst->RemoveDevice(device_b);
    CHECK(DescriptorsOf(*controller->Announcement(3, storage))
          == std::vector<Descriptor>{
              { wire::KnobType_CPUPower, DEVICE_A, CPU_0 }
    });
    controller->Send(RequestBody(12, {
                                         { wire::KnobType_GPUBasePower, DEVICE_B, GPU_0, 1.0F }
    }));
    CHECK(StatusesOf(*controller->Response(4, storage)) == std::vector<wire::StatusCode>{ wire::StatusCode_InvalidKnob });

    controller.reset();
    controller = std::make_unique<Controller>(reservation.port);
    CHECK(DescriptorsOf(*controller->Announcement(0, storage))
          == std::vector<Descriptor>{
              { wire::KnobType_CPUPower, DEVICE_A, CPU_0 }
    });

    nst->SetConfig(ConfigKey::ACTUATION_ENDPOINT_URL, std::string());
    CHECK(controller->Peer().WaitDisconnected(1));
}


TEST_CASE("Query - round trip over TCP alongside actuation with the same request id", "[actuation][query][tcp]")
{
    const auto reservation = nst::test::ReserveLoopbackPort();
    Controller controller(reservation.port);
    Recorder recorder;
    auto nst = nst::Nst::Create();
    nst->AddDevice(IANA_ID, 1, 1)->SetPowerKnobs(KnobType::CPU_POWER, { CPU_0 }, recorder.Callback(KnobType::CPU_POWER), recorder.Query(KnobType::CPU_POWER));
    nst->AddDevice(IANA_ID, 1, 2)->SetPowerKnobs(KnobType::GPU_POWER, { GPU_0 }, recorder.Callback(KnobType::GPU_POWER));
    nst->SetConfig(ConfigKey::ACTUATION_ENDPOINT_URL, ActuationURL(reservation.port));

    Bytes storage;
    REQUIRE(controller.Announcement(0, storage)->knobs()->size() == 2);
    const size_t first = 1;

    controller.Send(RequestBody(5, {
                                       { wire::KnobType_CPUPower, DEVICE_A, CPU_0, 140.0F }
    }));
    CHECK(StatusesOf(*controller.Response(first, storage)) == std::vector<wire::StatusCode>{ wire::StatusCode_Ok });
    recorder.Value(CPU_0, 140.0F);
    controller.Send(QueryBody(5,
                        {
                            { wire::KnobType_CPUPower,     DEVICE_A, CPU_0 },
                            { wire::KnobType_GPUBasePower, DEVICE_B, GPU_0 }
    }),
        nst::PAYLOAD_TYPE_QUERY_REQUEST_V1);
    const auto *response = controller.QueryResponse(first + 1, storage);
    CHECK(response->request_id() == 5);
    CHECK(ReadingsOf(*response)
          == std::vector<Reading>{
              { wire::StatusCode_Ok,          wire::UKnob_CPUPowerKnob, 140.0F },
              { wire::StatusCode_Unsupported, wire::UKnob_NONE,         0.0F   }
    });
    CHECK(recorder.Queries().size() == 1);
}


TEST_CASE("Actuation - endpoint closure answers before callback cleanup", "[actuation][tcp]")
{
    const bool replace = GENERATE(false, true);
    const bool completed = GENERATE(false, true);
    const auto reservation = nst::test::ReserveLoopbackPort();
    const auto replacement_reservation = nst::test::ReserveLoopbackPort();
    Controller controller(reservation.port);
    Controller replacement(replacement_reservation.port);
    nst::test::CallbackGate gate;
    size_t calls = 0;
    auto nst = nst::Nst::Create();
    std::future<void> setter;
    nst::test::CallbackRelease release(gate);
    nst->AddDevice(IANA_ID, 1, 1)
        ->SetPowerKnobs(KnobType::GPU_POWER, { CPU_0, GPU_0, GPU_1 },
            [&](const DeviceLocator &device, float)
            {
                ++calls;
                if(device == GPU_0)
                    gate.Block();
                return ActuationStatus::OK;
            });
    nst->SetConfig(ConfigKey::ACTUATION_ENDPOINT_URL, ActuationURL(reservation.port));
    Bytes storage;
    REQUIRE(controller.Announcement(0, storage)->knobs()->size() == 3);
    controller.Send(RequestBody(101,
        {
            { wire::KnobType_GPUBasePower, DEVICE_A, CPU_0, 100.0F },
            { wire::KnobType_GPUBasePower, DEVICE_A, GPU_0, 200.0F },
            { wire::KnobType_GPUBasePower, DEVICE_A, GPU_1, 300.0F }
    }));
    REQUIRE(gate.WaitEntered());
    if(completed)
    {
        gate.Release();
        const auto *response = controller.Response(1, storage);
        CHECK(response->request_id() == 101);
        CHECK(response->status() == wire::StatusCode_Ok);
        CHECK(StatusesOf(*response) == std::vector<wire::StatusCode>{ wire::StatusCode_Ok, wire::StatusCode_Ok, wire::StatusCode_Ok });
    }
    setter = std::async(std::launch::async, [&] { nst->SetConfig(ConfigKey::ACTUATION_ENDPOINT_URL, replace ? ActuationURL(replacement_reservation.port) : std::string()); });
    if(!completed)
    {
        const auto *response = controller.Response(1, storage);
        CHECK(response->request_id() == 101);
        CHECK(response->status() == wire::StatusCode_Failed);
        CHECK(StatusesOf(*response) == std::vector<wire::StatusCode>{ wire::StatusCode_Ok, wire::StatusCode_NetworkError, wire::StatusCode_NetworkError });
    }
    REQUIRE(controller.Peer().WaitDisconnected(1));
    if(!completed)
        CHECK(setter.wait_for(std::chrono::milliseconds(0)) == std::future_status::timeout);
    gate.Release();
    REQUIRE(setter.wait_for(nst::test::EVENT_TIMEOUT) == std::future_status::ready);
    setter.get();
    CHECK(calls == (completed ? 3 : 2));
    CHECK(controller.Peer().PayloadCount() == 2);
    if(replace)
    {
        CHECK(replacement.Announcement(0, storage)->knobs()->size() == 3);
        replacement.Send(RequestBody(102, {
                                              { wire::KnobType_GPUBasePower, DEVICE_A, GPU_1, 100.0F }
        }));
        CHECK(replacement.Response(1, storage)->status() == wire::StatusCode_Ok);
    }
}


TEST_CASE("Actuation - same endpoint and rejected replacement preserve an active request", "[actuation][tcp]")
{
    const auto reservation = nst::test::ReserveLoopbackPort();
    Controller controller(reservation.port);
    nst::test::CallbackGate gate;
    auto nst = nst::Nst::Create();
    nst::test::CallbackRelease release(gate);
    nst->AddDevice(IANA_ID, 1, 1)
        ->SetPowerKnobs(KnobType::CPU_POWER, { CPU_0 },
            [&](const DeviceLocator &, float)
            {
                gate.Block();
                return ActuationStatus::OK;
            });
    const std::string endpoint = ActuationURL(reservation.port);
    nst->SetConfig(ConfigKey::ACTUATION_ENDPOINT_URL, endpoint);
    Bytes storage;
    REQUIRE(controller.Announcement(0, storage)->knobs()->size() == 1);
    controller.Send(RequestBody(103, {
                                         { wire::KnobType_CPUPower, DEVICE_A, CPU_0, 100.0F }
    }));
    REQUIRE(gate.WaitEntered());
    REQUIRE_THROWS(nst->SetConfig(ConfigKey::ACTUATION_ENDPOINT_URL, std::string("tcp://127.0.0.1:1?unknown=1")));
    CHECK(std::get<std::string>(nst->GetConfig(ConfigKey::ACTUATION_ENDPOINT_URL)) == endpoint);
    nst->SetConfig(ConfigKey::ACTUATION_ENDPOINT_URL, endpoint);
    CHECK(controller.Announcement(1, storage)->knobs()->size() == 1);
    gate.Release();
    const auto *response = controller.Response(2, storage);
    CHECK(response->request_id() == 103);
    CHECK(response->status() == wire::StatusCode_Ok);
    nst->SetConfig(ConfigKey::ACTUATION_ENDPOINT_URL, std::string());
    REQUIRE(controller.Peer().WaitDisconnected(1));
    CHECK(controller.Peer().PayloadCount() == 3);
}


namespace actuation_test
{

struct CCallbackData
{
    std::mutex mutex;
    std::vector<std::tuple<DeviceLocator, float>> calls;
};

}


static nst_actuation_status_t RecordCCall(void *user_data, nst_device_locator_t const *device, float watts)
{
    auto *data = static_cast<actuation_test::CCallbackData *>(user_data);
    DeviceLocator copy{ {}, device->index };
    memcpy(copy.uuid.data(), device->uuid, copy.uuid.size());
    std::scoped_lock lock(data->mutex);
    data->calls.emplace_back(copy, watts);
    return NST_ACTUATION_INVALID_VALUE;
}


TEST_CASE("Actuation - C API registers knobs and reports callback status", "[actuation][tcp][c_api]")
{
    const auto reservation = nst::test::ReserveLoopbackPort();
    Controller controller(reservation.port);
    actuation_test::CCallbackData data;
    nst_t *nst = nullptr;
    REQUIRE(nst_create(&nst) == NST_STATUS_OK);
    nst_device_t *device = nullptr;
    REQUIRE(nst_add_device(nst, IANA_ID, 1, 2, &device) == NST_STATUS_OK);
    const nst_device_locator_t locators[] = {
        { GPU_1.uuid.data(), GPU_1.index },
        { GPU_0.uuid.data(), GPU_0.index }
    };
    const nst_device_locator_t without_uuid[] = {
        { nullptr, 0 }
    };

    CHECK(nst_device_set_power_knobs(device, NST_KNOB_GPU_POWER, nullptr, 1, RecordCCall, &data) == NST_STATUS_INVALID_ARGUMENT);
    CHECK(nst_device_set_power_knobs(device, NST_KNOB_GPU_POWER, locators, 2, nullptr, &data) == NST_STATUS_INVALID_ARGUMENT);
    CHECK(nst_device_set_power_knobs(device, NST_KNOB_GPU_POWER, without_uuid, 1, RecordCCall, &data) == NST_STATUS_INVALID_ARGUMENT);
    CHECK(nst_device_set_power_knobs(device, static_cast<nst_knob_type_t>(7), locators, 2, RecordCCall, &data) == NST_STATUS_INVALID_ARGUMENT);
    CHECK(nst_config_set_actuation_endpoint_url(nst, "udp://127.0.0.1:1") == NST_STATUS_RUNTIME_ERROR);
    REQUIRE(nst_device_set_power_knobs(device, NST_KNOB_GPU_POWER, locators, 2, RecordCCall, &data) == NST_STATUS_OK);
    REQUIRE(nst_config_set_actuation_endpoint_url(nst, ActuationURL(reservation.port).c_str()) == NST_STATUS_OK);

    size_t required = 0;
    std::string url(128, '\0');
    REQUIRE(nst_config_get_actuation_endpoint_url(nst, url.data(), url.size(), &required) == NST_STATUS_OK);
    CHECK(url.c_str() == ActuationURL(reservation.port));

    Bytes storage;
    CHECK(DescriptorsOf(*controller.Announcement(0, storage))
          == std::vector<Descriptor>{
              { wire::KnobType_GPUBasePower, DEVICE_B, GPU_0 },
              { wire::KnobType_GPUBasePower, DEVICE_B, GPU_1 }
    });
    controller.Send(RequestBody(5, {
                                       { wire::KnobType_GPUBasePower, DEVICE_B, GPU_1, 75.0F },
                                       { wire::KnobType_GPUBasePower, DEVICE_B, GPU_0, 50.0F }
    }));
    CHECK(StatusesOf(*controller.Response(1, storage)) == std::vector<wire::StatusCode>{ wire::StatusCode_InvalidValue, wire::StatusCode_InvalidValue });

    nst_destroy(nst);
    std::scoped_lock lock(data.mutex);
    CHECK(data.calls
          == std::vector<std::tuple<DeviceLocator, float>>{
              { GPU_1, 75.0F },
              { GPU_0, 50.0F }
    });
}


static nst_actuation_status_t ReadCKnob(void *user_data, nst_device_locator_t const *device, float *watts)
{
    auto *data = static_cast<actuation_test::CCallbackData *>(user_data);
    DeviceLocator copy{ {}, device->index };
    memcpy(copy.uuid.data(), device->uuid, copy.uuid.size());
    std::scoped_lock lock(data->mutex);
    data->calls.emplace_back(copy, 0.0F);
    *watts = 60.0F + static_cast<float>(device->index);
    return NST_ACTUATION_OK;
}


TEST_CASE("Query - C API registers read-only knobs", "[actuation][query][tcp][c_api]")
{
    const auto reservation = nst::test::ReserveLoopbackPort();
    Controller controller(reservation.port);
    actuation_test::CCallbackData data;
    nst_t *handle = nullptr;
    REQUIRE(nst_create(&handle) == NST_STATUS_OK);
    const std::unique_ptr<nst_t, decltype(&nst_destroy)> nst(handle, nst_destroy);
    nst_device_t *device = nullptr;
    REQUIRE(nst_add_device(nst.get(), IANA_ID, 1, 2, &device) == NST_STATUS_OK);
    const nst_device_locator_t locators[] = {
        { GPU_0.uuid.data(), GPU_0.index },
        { GPU_1.uuid.data(), GPU_1.index }
    };

    CHECK(nst_device_set_power_knobs_with_query(device, NST_KNOB_GPU_POWER, locators, 2, nullptr, nullptr, &data) == NST_STATUS_INVALID_ARGUMENT);
    CHECK(nst_device_set_power_knobs_with_query(nullptr, NST_KNOB_GPU_POWER, locators, 2, nullptr, ReadCKnob, &data) == NST_STATUS_INVALID_ARGUMENT);
    CHECK(nst_device_set_power_knobs_with_query(device, static_cast<nst_knob_type_t>(7), locators, 2, nullptr, ReadCKnob, &data) == NST_STATUS_INVALID_ARGUMENT);
    REQUIRE(nst_device_set_power_knobs_with_query(device, NST_KNOB_GPU_POWER, locators, 2, nullptr, ReadCKnob, &data) == NST_STATUS_OK);
    REQUIRE(nst_config_set_actuation_endpoint_url(nst.get(), ActuationURL(reservation.port).c_str()) == NST_STATUS_OK);

    Bytes storage;
    CHECK(controller.Announcement(0, storage)->knobs()->size() == 2);
    controller.Send(RequestBody(1, {
                                       { wire::KnobType_GPUBasePower, DEVICE_B, GPU_0, 10.0F }
    }));
    CHECK(StatusesOf(*controller.Response(1, storage)) == std::vector<wire::StatusCode>{ wire::StatusCode_Unsupported });
    controller.Send(QueryBody(2,
                        {
                            { wire::KnobType_GPUBasePower, DEVICE_B, GPU_1 },
                            { wire::KnobType_GPUBasePower, DEVICE_B, GPU_0 }
    }),
        nst::PAYLOAD_TYPE_QUERY_REQUEST_V1);
    const auto *response = controller.QueryResponse(2, storage);
    CHECK(response->status() == wire::StatusCode_Ok);
    CHECK(ReadingsOf(*response)
          == std::vector<Reading>{
              { wire::StatusCode_Ok, wire::UKnob_GPUBasePowerWatts, 61.0F },
              { wire::StatusCode_Ok, wire::UKnob_GPUBasePowerWatts, 60.0F }
    });

    REQUIRE(nst_config_set_actuation_endpoint_url(nst.get(), "") == NST_STATUS_OK);
    std::scoped_lock lock(data.mutex);
    CHECK(data.calls
          == std::vector<std::tuple<DeviceLocator, float>>{
              { GPU_1, 0.0F },
              { GPU_0, 0.0F }
    });
}


TEST_CASE("Actuation - disabling clears callbacks before re-enabling", "[actuation][tcp][c_api]")
{
    const auto reservation = nst::test::ReserveLoopbackPort();
    auto controller = std::make_unique<Controller>(reservation.port);
    actuation_test::CCallbackData old_data;
    actuation_test::CCallbackData new_data;
    nst_t *handle = nullptr;
    REQUIRE(nst_create(&handle) == NST_STATUS_OK);
    const std::unique_ptr<nst_t, decltype(&nst_destroy)> nst(handle, nst_destroy);
    nst_device_t *cpu = nullptr;
    nst_device_t *gpu = nullptr;
    REQUIRE(nst_add_device(nst.get(), IANA_ID, 1, 1, &cpu) == NST_STATUS_OK);
    REQUIRE(nst_add_device(nst.get(), IANA_ID, 1, 2, &gpu) == NST_STATUS_OK);
    const nst_device_locator_t cpu_locator{ CPU_0.uuid.data(), CPU_0.index };
    const nst_device_locator_t gpu_locator{ GPU_0.uuid.data(), GPU_0.index };
    REQUIRE(nst_device_set_power_knobs(cpu, NST_KNOB_CPU_POWER, &cpu_locator, 1, RecordCCall, &old_data) == NST_STATUS_OK);
    REQUIRE(nst_device_set_power_knobs(gpu, NST_KNOB_GPU_POWER, &gpu_locator, 1, RecordCCall, &old_data) == NST_STATUS_OK);
    const std::string url = ActuationURL(reservation.port);
    REQUIRE(nst_config_set_actuation_endpoint_url(nst.get(), url.c_str()) == NST_STATUS_OK);
    Bytes storage;
    REQUIRE(controller->Announcement(0, storage)->knobs()->size() == 2);

    REQUIRE(nst_config_set_actuation_endpoint_url(nst.get(), "") == NST_STATUS_OK);
    REQUIRE(controller->Peer().WaitDisconnected(1));
    controller.reset();
    controller = std::make_unique<Controller>(reservation.port);
    REQUIRE(nst_config_set_actuation_endpoint_url(nst.get(), url.c_str()) == NST_STATUS_OK);
    const Bytes request = RequestBody(1, {
                                             { wire::KnobType_CPUPower,     DEVICE_A, CPU_0, 100.0F },
                                             { wire::KnobType_GPUBasePower, DEVICE_B, GPU_0, 200.0F }
    });
    controller->Send(request);
    // No knobs remain, so nothing is announced before the response
    CHECK(StatusesOf(*controller->Response(0, storage)) == std::vector<wire::StatusCode>{ wire::StatusCode_InvalidKnob, wire::StatusCode_InvalidKnob });
    {
        // Keep the old data alive so a stale registration fails without dereferencing freed memory.
        std::scoped_lock lock(old_data.mutex);
        CHECK(old_data.calls.empty());
    }

    REQUIRE(nst_device_set_power_knobs(gpu, NST_KNOB_GPU_POWER, &gpu_locator, 1, RecordCCall, &new_data) == NST_STATUS_OK);
    CHECK(DescriptorsOf(*controller->Announcement(1, storage))
          == std::vector<Descriptor>{
              { wire::KnobType_GPUBasePower, DEVICE_B, GPU_0 }
    });
    controller->Send(request);
    CHECK(StatusesOf(*controller->Response(2, storage)) == std::vector<wire::StatusCode>{ wire::StatusCode_InvalidKnob, wire::StatusCode_InvalidValue });
    {
        std::scoped_lock lock(new_data.mutex);
        CHECK(new_data.calls
              == std::vector<std::tuple<DeviceLocator, float>>{
                  { GPU_0, 200.0F }
        });
    }
    {
        std::scoped_lock lock(old_data.mutex);
        CHECK(old_data.calls.empty());
    }
}
