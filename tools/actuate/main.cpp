// SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include <algorithm>
#include <array>
#include <charconv>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <deque>
#include <exception>
#include <fmt/format.h>
#include <fmt/ranges.h>
#include <limits>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <v1/actuation_generated.h>
#include <vector>
#include "network_transport.h"
#ifndef NST_DISABLE_QUIC
#include "network_transport_quic.h"
#endif
#include "nst_defs.h"
#include "uri.h"

namespace wire = nst::actuation::v1;

constexpr auto WAIT_TIMEOUT = std::chrono::seconds(30);
// One payload of the largest size
constexpr uint64_t MAX_PACKET_SIZE = sizeof(nst::ContainerHeader) + sizeof(nst::PayloadHeader) + std::numeric_limits<uint16_t>::max();

namespace actuate
{

struct Payload
{
    nst::NetworkPeer peer;
    uint32_t iana_id;
    uint32_t payload_type_id;
    std::vector<uint8_t> data; ///< copied, so FlatBuffers reads aligned data
};

// Hands payloads from the transport I/O thread to the main thread.
class Inbox
{
public:
    void Push(const nst::NetworkPeer &peer, uint32_t iana_id, uint32_t payload_type_id, const uint8_t *data, uint16_t size)
    {
        std::scoped_lock lock(_mutex);
        _payloads.push_back(Payload{ peer, iana_id, payload_type_id, std::vector<uint8_t>(data, data + size) });
        _condition.notify_all();
    }

    // Waits for the next NVIDIA payload of the given type, skipping others.
    std::optional<Payload> Pop(uint32_t payload_type_id, std::chrono::steady_clock::time_point deadline)
    {
        std::unique_lock lock(_mutex);
        for(;;)
        {
            if(std::chrono::steady_clock::now() >= deadline || !_condition.wait_until(lock, deadline, [this] { return !_payloads.empty(); }))
                return std::nullopt;
            Payload payload = std::move(_payloads.front());
            _payloads.pop_front();
            if(payload.iana_id == nst::IANA_NVIDIA_ID && payload.payload_type_id == payload_type_id)
                return payload;
        }
    }

private:
    std::mutex _mutex;
    std::condition_variable _condition;
    std::deque<Payload> _payloads;
};

struct PowerSetting
{
    wire::KnobType type;
    std::optional<wire::UUID> device_urn; ///< the default device when unset
    wire::UUID uuid;
    uint32_t index;
    float watts; ///< unused by a query
};

struct Options
{
    std::string url;
#ifndef NST_DISABLE_QUIC
    std::string certificate; ///< quic:// only
    std::string key;         ///< quic:// only
#endif
    std::optional<wire::UUID> device;
    uint64_t request_id = 1;
    std::vector<PowerSetting> settings;
    std::vector<PowerSetting> queries;
};

}


static void print_usage(const char *program)
{
#ifndef NST_DISABLE_QUIC
    fmt::print(stderr, "usage: {} <url> [--cert FILE --key FILE] [--device URN] [--cpu LOCATOR=WATTS]... [--gpu LOCATOR=WATTS]...\n", program);
    fmt::print(stderr, "       [--query-cpu LOCATOR]... [--query-gpu LOCATOR]... [--request-id N]\n");
    fmt::print(stderr, "Waits for an actuation announcement on <url> and prints it. Then sends one actuation request with\n");
    fmt::print(stderr, "the --cpu and --gpu knobs, and one query request with the --query-cpu and --query-gpu knobs, and\n");
    fmt::print(stderr, "prints each response. <url> is a tcp:// URL, or quic://[host]:port to listen for a gateway's QUIC\n");
    fmt::print(stderr, "stream output with a PEM --cert and --key. URN and UUID are 32 hex\n");
#else
    fmt::print(stderr, "usage: {} <url> [--device URN] [--cpu LOCATOR=WATTS]... [--gpu LOCATOR=WATTS]...\n", program);
    fmt::print(stderr, "       [--query-cpu LOCATOR]... [--query-gpu LOCATOR]... [--request-id N]\n");
    fmt::print(stderr, "Waits for an actuation announcement on <url> and prints it. Then sends one actuation request with\n");
    fmt::print(stderr, "the --cpu and --gpu knobs, and one query request with the --query-cpu and --query-gpu knobs, and\n");
    fmt::print(stderr, "prints each response. <url> is a tcp:// URL. URN and UUID are 32 hex\n");
#endif
    fmt::print(stderr, "digits (dashes are ignored); the device defaults to the first announced knob's device.\n");
    fmt::print(stderr, "LOCATOR is [URN/]UUID:INDEX, or for a gateway to complete, UUID alone or :INDEX alone; a URN/\n");
    fmt::print(stderr, "prefix overrides the device, so one request can reach the devices of several hosts behind a gateway.\n");
    fmt::print(stderr, "The query is sent after the actuation completes, with request id N+1 when both are sent.\n");
    fmt::print(stderr, "e.g. {} 'tcp://:9100?listen' --gpu a0a0a0a0a0a0a0a0a0a0a0a0a0a0a0a0:1=400 --query-gpu a0a0a0a0a0a0a0a0a0a0a0a0a0a0a0a0:1\n", program);
}


template<typename T>
static bool parse_number(std::string_view text, T &value, int base = 10)
{
    const char *end = text.data() + text.size();
    const auto parsed = std::from_chars(text.data(), end, value, base);
    return parsed.ec == std::errc() && parsed.ptr == end;
}


static bool parse_number(std::string_view text, float &value)
{
    const char *end = text.data() + text.size();
    const auto parsed = std::from_chars(text.data(), end, value);
    return parsed.ec == std::errc() && parsed.ptr == end;
}


// Reads 32 hex digits into the 16 wire bytes of a UUID
static std::optional<wire::UUID> parse_uuid(std::string_view text)
{
    std::string digits;
    for(const char digit : text)
    {
        if(digit != '-')
            digits.push_back(digit);
    }
    std::array<uint8_t, 16> bytes{};
    if(digits.size() != bytes.size() * 2)
        return std::nullopt;
    for(size_t index = 0; index < bytes.size(); ++index)
    {
        if(!parse_number(std::string_view(digits).substr(index * 2, 2), bytes[index], 16))
            return std::nullopt;
    }
    wire::UUID uuid;
    memcpy(static_cast<void *>(&uuid), bytes.data(), bytes.size());
    return uuid;
}


static std::string hex_of(const wire::UUID &uuid)
{
    std::array<uint8_t, 16> bytes{};
    memcpy(bytes.data(), &uuid, bytes.size());
    return fmt::format("{:02x}", fmt::join(bytes, ""));
}


static std::string device_of(const wire::DeviceLocator *device)
{
    return device ? fmt::format("{} {}:{}", hex_of(device->device_urn()), hex_of(device->uuid()), device->index()) : "-";
}


// A gateway completes a locator given as UUID alone (index 4294967295, unavailable, is sent) or :INDEX alone (a zero UUID is sent)
static std::optional<actuate::PowerSetting> parse_locator(wire::KnobType type, std::string_view locator)
{
    actuate::PowerSetting setting{ type, std::nullopt, wire::UUID(), std::numeric_limits<uint32_t>::max(), 0.0F };
    if(const size_t slash = locator.find('/'); slash != std::string_view::npos)
    {
        setting.device_urn = parse_uuid(locator.substr(0, slash));
        if(!setting.device_urn)
            return std::nullopt;
        locator.remove_prefix(slash + 1);
    }
    const size_t colon = locator.find(':');
    const std::string_view uuid_text = locator.substr(0, colon);
    if(colon == std::string_view::npos && uuid_text.empty())
        return std::nullopt;
    if(!uuid_text.empty())
    {
        const auto uuid = parse_uuid(uuid_text);
        if(!uuid)
            return std::nullopt;
        setting.uuid = *uuid;
    }
    if(colon != std::string_view::npos && !parse_number(locator.substr(colon + 1), setting.index))
        return std::nullopt;
    return setting;
}


// LOCATOR=WATTS
static std::optional<actuate::PowerSetting> parse_setting(wire::KnobType type, std::string_view text)
{
    const size_t equals = text.find('=');
    if(equals == std::string_view::npos)
        return std::nullopt;
    auto setting = parse_locator(type, text.substr(0, equals));
    if(!setting || !parse_number(text.substr(equals + 1), setting->watts))
        return std::nullopt;
    return setting;
}


static std::optional<actuate::Options> parse_options(int argc, char *argv[])
{
    if(argc < 2 || argc % 2 != 0)
        return std::nullopt;
    actuate::Options options;
    options.url = argv[1];
    for(int index = 2; index < argc; index += 2)
    {
        const std::string_view flag = argv[index];
        const std::string_view value = argv[index + 1];
        if(flag == "--cpu" || flag == "--gpu")
        {
            const auto setting = parse_setting(flag == "--cpu" ? wire::KnobType_CPUPower : wire::KnobType_GPUBasePower, value);
            if(!setting)
                return std::nullopt;
            options.settings.push_back(*setting);
        }
        else if(flag == "--query-cpu" || flag == "--query-gpu")
        {
            const auto query = parse_locator(flag == "--query-cpu" ? wire::KnobType_CPUPower : wire::KnobType_GPUBasePower, value);
            if(!query)
                return std::nullopt;
            options.queries.push_back(*query);
        }
        else if(flag == "--device")
        {
            options.device = parse_uuid(value);
            if(!options.device)
                return std::nullopt;
        }
        else if(flag == "--request-id")
        {
            if(!parse_number(value, options.request_id))
                return std::nullopt;
        }
#ifndef NST_DISABLE_QUIC
        else if(flag == "--cert")
            options.certificate = value;
        else if(flag == "--key")
            options.key = value;
#endif
        else
            return std::nullopt;
    }
    return options;
}


template<typename Root>
static const Root *verified(const std::vector<uint8_t> &body)
{
    flatbuffers::Verifier verifier(body.data(), body.size());
    return verifier.VerifyBuffer<Root>(nullptr) ? flatbuffers::GetRoot<Root>(body.data()) : nullptr;
}


static wire::DeviceLocator locator_of(const actuate::PowerSetting &setting, const wire::UUID &device_urn)
{
    return wire::DeviceLocator(setting.device_urn.value_or(device_urn), setting.uuid, setting.index);
}


static std::vector<uint8_t> build_request(const actuate::Options &options, const wire::UUID &device_urn)
{
    flatbuffers::FlatBufferBuilder builder;
    std::vector<flatbuffers::Offset<wire::Knob>> knobs;
    for(const actuate::PowerSetting &setting : options.settings)
    {
        const wire::DeviceLocator device = locator_of(setting, device_urn);
        const auto knob =
            setting.type == wire::KnobType_CPUPower ? wire::CreateCPUPowerKnob(builder, &device, setting.watts).Union() : wire::CreateGPUBasePowerWatts(builder, &device, setting.watts).Union();
        knobs.push_back(wire::CreateKnob(builder, static_cast<wire::UKnob>(setting.type), knob));
    }
    builder.Finish(wire::CreateActuationRequestDirect(builder, options.request_id, &knobs));
    return std::vector<uint8_t>(builder.GetBufferPointer(), builder.GetBufferPointer() + builder.GetSize());
}


static std::vector<uint8_t> build_query(const actuate::Options &options, uint64_t request_id, const wire::UUID &device_urn)
{
    flatbuffers::FlatBufferBuilder builder;
    std::vector<flatbuffers::Offset<wire::KnobDescriptor>> queries;
    for(const actuate::PowerSetting &query : options.queries)
    {
        const wire::DeviceLocator device = locator_of(query, device_urn);
        queries.push_back(wire::CreateKnobDescriptor(builder, query.type, &device));
    }
    builder.Finish(wire::CreateQueryRequestDirect(builder, request_id, &queries));
    return std::vector<uint8_t>(builder.GetBufferPointer(), builder.GetBufferPointer() + builder.GetSize());
}


static bool announces(const wire::ActuationAnnouncement &announcement, const wire::UUID &device_urn)
{
    if(!announcement.knobs())
        return false;
    for(const wire::KnobDescriptor *knob : *announcement.knobs())
    {
        if(knob->device() && knob->device()->device_urn().high() == device_urn.high() && knob->device()->device_urn().low() == device_urn.low())
            return true;
    }
    return false;
}


static std::optional<wire::UUID> first_device(const wire::ActuationAnnouncement &announcement)
{
    if(announcement.knobs())
    {
        for(const wire::KnobDescriptor *knob : *announcement.knobs())
        {
            if(knob->device())
                return knob->device()->device_urn();
        }
    }
    return std::nullopt;
}


// Devices the request names explicitly
static std::vector<wire::UUID> named_devices(const actuate::Options &options)
{
    std::vector<wire::UUID> devices;
    if(options.device)
        devices.push_back(*options.device);
    for(const auto *knobs : { &options.settings, &options.queries })
    {
        for(const actuate::PowerSetting &setting : *knobs)
        {
            if(setting.device_urn)
                devices.push_back(*setting.device_urn);
        }
    }
    return devices;
}


static void print_announcement(const wire::ActuationAnnouncement &announcement)
{
    fmt::print("announcement:\n");
    if(!announcement.knobs())
        return;
    for(const wire::KnobDescriptor *knob : *announcement.knobs())
        fmt::print("  {} knob {}\n", wire::EnumNameKnobType(knob->type()), device_of(knob->device()));
}


static void print_response(const wire::ActuationResponse &response, const actuate::Options &options, const wire::UUID &device_urn)
{
    fmt::print("response to request {}: {}\n", response.request_id(), wire::EnumNameStatusCode(response.status()));
    if(!response.knob_statuses())
        return;
    for(size_t index = 0; index < response.knob_statuses()->size() && index < options.settings.size(); ++index)
    {
        const actuate::PowerSetting &setting = options.settings[index];
        const wire::DeviceLocator device = locator_of(setting, device_urn);
        const auto status = static_cast<wire::StatusCode>(response.knob_statuses()->Get(static_cast<flatbuffers::uoffset_t>(index)));
        fmt::print("  {} knob {}: {}\n", wire::EnumNameKnobType(setting.type), device_of(&device), wire::EnumNameStatusCode(status));
    }
}


// Prints each queried knob's status and value, with the locator the host read it from
static void print_query_response(const wire::QueryResponse &response, const actuate::Options &options, const wire::UUID &device_urn)
{
    fmt::print("response to query {}: {}\n", response.request_id(), wire::EnumNameStatusCode(response.status()));
    for(size_t index = 0; index < options.queries.size(); ++index)
    {
        const auto position = static_cast<flatbuffers::uoffset_t>(index);
        const actuate::PowerSetting &query = options.queries[index];
        const wire::DeviceLocator requested = locator_of(query, device_urn);
        const wire::Knob *knob = response.responses() && position < response.responses()->size() ? response.responses()->Get(position) : nullptr;
        const bool has_status = response.knob_statuses() && position < response.knob_statuses()->size();
        const char *status = has_status ? wire::EnumNameStatusCode(static_cast<wire::StatusCode>(response.knob_statuses()->Get(position))) : "-";
        if(const auto *cpu = knob ? knob->knob_as_CPUPowerKnob() : nullptr)
            fmt::print("  {} knob {}: {} {} W\n", wire::EnumNameKnobType(query.type), device_of(cpu->device()), status, cpu->value());
        else if(const auto *gpu = knob ? knob->knob_as_GPUBasePowerWatts() : nullptr)
            fmt::print("  {} knob {}: {} {} W\n", wire::EnumNameKnobType(query.type), device_of(gpu->device()), status, gpu->value());
        else
            fmt::print("  {} knob {}: {}\n", wire::EnumNameKnobType(query.type), device_of(&requested), status);
    }
}


// Sends one request to the announcing peer and waits for the response with its id; returns an exit code.
template<typename Response, typename Print>
static int exchange(nst::NetworkTransport &transport, actuate::Inbox &inbox, const nst::NetworkPeer &peer, uint32_t request_type_id, const std::vector<uint8_t> &request, uint32_t response_type_id,
    uint64_t request_id, Print print)
{
    if(request.size() > std::numeric_limits<uint16_t>::max())
    {
        fmt::print(stderr, "error: the request does not fit in one payload\n");
        return 1;
    }
    const auto size = static_cast<uint16_t>(request.size());
    const bool sent = transport.AddPayload(nst::IANA_NVIDIA_ID, request_type_id, request.data(), size) && transport.DispatchPayloads(&peer);
    if(!sent)
    {
        fmt::print(stderr, "error: the announcing peer disconnected\n");
        return 2;
    }

    const auto deadline = std::chrono::steady_clock::now() + WAIT_TIMEOUT;
    while(true)
    {
        const std::optional<actuate::Payload> payload = inbox.Pop(response_type_id, deadline);
        if(!payload)
        {
            fmt::print(stderr, "error: no response received\n");
            return 2;
        }
        // Another connected peer may reuse the request id
        if(const auto *response = verified<Response>(payload->data); response && response->request_id() == request_id && payload->peer.connection == peer.connection)
        {
            print(*response);
            return 0;
        }
    }
}


int main(int argc, char *argv[])
{
    const std::optional<actuate::Options> options = parse_options(argc, argv);
    if(!options)
    {
        print_usage(argv[0]);
        return 1;
    }

    try
    {
        actuate::Inbox inbox;
        nst::NetworkHandlers handlers;
        handlers.receive = [&inbox](const nst::NetworkPeer &peer, uint32_t iana_id, uint32_t payload_type_id, const uint8_t *data, uint16_t size)
        { inbox.Push(peer, iana_id, payload_type_id, data, size); };
        handlers.log = [](const std::string &message) { fmt::print(stderr, "{}\n", message); };
        std::unique_ptr<nst::NetworkTransport> transport;
#ifndef NST_DISABLE_QUIC
        const nst::network::UriParseResult parsed = nst::network::parse_uri(options->url);
        if(parsed && parsed.uri.scheme == "quic")
        {
            if(options->certificate.empty() || options->key.empty())
            {
                fmt::print(stderr, "error: quic:// requires --cert and --key\n");
                return 1;
            }
            // Listens for a gateway's stream output; replies go back on the stream of the announcing gateway
            const nst::QuicEndpoint endpoint{
                nst::network::Role::LISTEN, nst::network::Endpoint{ parsed.uri.host, parsed.uri.port },
                 nst::QuicTlsConfig{ {}, options->certificate, options->key, {} },
                 true
            };
            transport = std::make_unique<nst::NetworkTransportQUIC>(endpoint, std::move(handlers));
        }
        else
#endif
            transport = nst::NetworkTransport::Create(options->url, std::move(handlers));
        transport->SetPacketSize(MAX_PACKET_SIZE);
        transport->Start();
        fmt::print("waiting for an actuation announcement on {}\n", options->url);
        // Scripts wait for this line before starting libnst, also when stdout is not a terminal.
        std::fflush(stdout);

        // A gateway forwards the announcements of every host; wait until each named device is announced
        std::vector<wire::UUID> awaited = named_devices(*options);
        std::optional<wire::UUID> device = options->device;
        std::optional<nst::NetworkPeer> peer;
        const auto announcement_deadline = std::chrono::steady_clock::now() + WAIT_TIMEOUT;
        while(!peer || !awaited.empty())
        {
            const std::optional<actuate::Payload> payload = inbox.Pop(nst::PAYLOAD_TYPE_ACTUATION_ANNOUNCEMENT_V1, announcement_deadline);
            if(!payload)
            {
                fmt::print(stderr, "error: no announcement received\n");
                return 2;
            }
            const auto *announcement = verified<wire::ActuationAnnouncement>(payload->data);
            if(!announcement)
                continue;
            print_announcement(*announcement);
            peer = payload->peer;
            if(!device)
                device = first_device(*announcement);
            awaited.erase(std::remove_if(awaited.begin(), awaited.end(), [announcement](const wire::UUID &urn) { return announces(*announcement, urn); }), awaited.end());
        }
        if(options->settings.empty() && options->queries.empty())
            return 0;
        if(!device)
        {
            fmt::print(stderr, "error: no device to actuate\n");
            return 1;
        }

        if(!options->settings.empty())
        {
            const int result = exchange<wire::ActuationResponse>(*transport, inbox, *peer, nst::PAYLOAD_TYPE_ACTUATION_REQUEST_V1, build_request(*options, *device),
                nst::PAYLOAD_TYPE_ACTUATION_RESPONSE_V1, options->request_id, [&options, &device](const wire::ActuationResponse &response) { print_response(response, *options, *device); });
            if(result != 0)
                return result;
        }
        if(options->queries.empty())
            return 0;
        // Run after the actuation, so a set knob can be read back in one run
        const uint64_t query_id = options->settings.empty() ? options->request_id : options->request_id + 1;
        return exchange<wire::QueryResponse>(*transport, inbox, *peer, nst::PAYLOAD_TYPE_QUERY_REQUEST_V1, build_query(*options, query_id, *device), nst::PAYLOAD_TYPE_QUERY_RESPONSE_V1, query_id,
            [&options, &device](const wire::QueryResponse &response) { print_query_response(response, *options, *device); });
    }
    catch(const std::exception &error)
    {
        fmt::print(stderr, "error: {}\n", error.what());
        return 1;
    }
}
