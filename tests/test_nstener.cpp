// SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include <array>
#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <catch2/generators/catch_generators_range.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>
#include <sstream>

// Exercise the executable's private decoder without introducing a public API.
#define main nstener_main
#include "../tools/nstener/main.cpp"
#undef main

namespace
{
class CaptureOutput
{
public:
    explicit CaptureOutput(std::ostream &stream = std::cout)
        : _stream(stream)
        , _previous(stream.rdbuf(output.rdbuf()))
    {
    }
    ~CaptureOutput()
    {
        _stream.rdbuf(_previous);
    }
    std::ostringstream output;

private:
    std::ostream &_stream;
    std::streambuf *_previous;
};

flatbuffers::Offset<nst::protocol::Timeseries> TimeseriesFB(flatbuffers::FlatBufferBuilder &builder)
{
    using namespace nst::protocol;
    const auto values = builder.CreateVector(std::vector<double>{ 42.0 });
    const auto instance = CreateInstanceReadingsFloat64(builder, 1000, 0, 0, values);
    const auto array = CreateInstanceReadingsArrayFloat64(builder, builder.CreateVector(std::vector{ instance }));
    const auto reading = CreateReading(builder, -1, WindowReadings_NONE, 0, InstanceReadings_InstanceReadingsArrayFloat64, array.Union());
    const Namespace device_namespace(5703, 1);
    const DeviceURN urn(device_namespace, 1);
    return CreateTimeseries(builder, &urn, builder.CreateVector(std::vector{ reading }));
}

std::vector<uint8_t> TimeseriesPayload()
{
    flatbuffers::FlatBufferBuilder builder;
    builder.Finish(TimeseriesFB(builder));
    return { builder.GetBufferPointer(), builder.GetBufferPointer() + builder.GetSize() };
}

std::vector<uint8_t> ManifestPayload()
{
    flatbuffers::FlatBufferBuilder builder;
    const auto sensor = nst::protocol::CreateSensor(builder, -1);
    builder.Finish(nst::protocol::CreateSensorManifest(builder, builder.CreateVector(&sensor, 1)));
    return { builder.GetBufferPointer(), builder.GetBufferPointer() + builder.GetSize() };
}

std::vector<uint8_t> AggregatePayload(bool nested)
{
    using namespace nst::protocol;
    flatbuffers::FlatBufferBuilder builder;
    const auto device = TimeseriesFB(builder);
    auto entry = CreateAggregateReading(builder, AggregateReadingValue_Timeseries, device.Union());
    const auto uuid = builder.CreateVector(std::vector<uint8_t>(16, 0));
    auto root = CreateAggregateSystemReadings(builder, uuid, builder.CreateVector(std::vector{ entry }));
    if(nested)
    {
        entry = CreateAggregateReading(builder, AggregateReadingValue_AggregateSystemReadings, root.Union());
        root = CreateAggregateSystemReadings(builder, uuid, builder.CreateVector(std::vector{ entry }));
    }
    builder.Finish(root);
    return { builder.GetBufferPointer(), builder.GetBufferPointer() + builder.GetSize() };
}


// Include repeated readings, different scalar windows, and an empty window array.
std::vector<uint8_t> nested_window_payload(bool malformed)
{
    using namespace nst::protocol;
    flatbuffers::FlatBufferBuilder builder;
    const auto integerWindow = CreateWindowReadingInt16(builder, 100, 200, 2, 1, 2, 1.5);
    const auto integerWindows = CreateWindowReadingsArrayInt16(builder, builder.CreateVector(std::vector{ integerWindow, integerWindow }));
    const auto integerReading = CreateReading(builder, 1, WindowReadings_WindowReadingsArrayInt16, integerWindows.Union());
    const auto floatWindow = CreateWindowReadingFloat64(builder, 100, 200, 3, 1.0, 2.0, 1.5);
    const auto floatWindows = CreateWindowReadingsArrayFloat64(builder, builder.CreateVector(std::vector{ floatWindow, floatWindow, floatWindow }));
    const auto values = builder.CreateVector(std::vector<double>{ 42.0 });
    const auto instance = CreateInstanceReadingsFloat64(builder, 100, 10, 0, values);
    const auto instances = CreateInstanceReadingsArrayFloat64(builder, builder.CreateVector(std::vector{ instance }));
    const auto floatReading = CreateReading(builder, 2, WindowReadings_WindowReadingsArrayFloat64, floatWindows.Union(), InstanceReadings_InstanceReadingsArrayFloat64, instances.Union());
    const auto emptyWindows = CreateWindowReadingsArrayUint32(builder);
    const auto emptyReading = CreateReading(builder, 3, WindowReadings_WindowReadingsArrayUint32, emptyWindows.Union());
    const auto snapshot = CreateSnapshot(builder, 200);
    const auto richTimeseries =
        CreateTimeseries(builder, nullptr, builder.CreateVector(std::vector{ integerReading, integerReading, floatReading, emptyReading }), builder.CreateVector(std::vector{ snapshot, snapshot }));
    const auto richEntry = CreateAggregateReading(builder, AggregateReadingValue_Timeseries, richTimeseries.Union());
    const auto simpleEntry = CreateAggregateReading(builder, AggregateReadingValue_Timeseries, TimeseriesFB(builder).Union());
    const auto nested = CreateAggregateSystemReadings(builder, 0, builder.CreateVector(std::vector{ richEntry, simpleEntry }));
    const auto nestedEntry = CreateAggregateReading(builder, AggregateReadingValue_AggregateSystemReadings, nested.Union());
    builder.Finish(CreateAggregateSystemReadings(builder, 0, builder.CreateVector(std::vector{ richEntry, nestedEntry })));
    std::vector<uint8_t> payload(builder.GetBufferPointer(), builder.GetBufferPointer() + builder.GetSize());
    if(malformed)
    {
        // Corrupt the final leaf so validation must reject the earlier valid leaves too.
        const auto *root = flatbuffers::GetRoot<AggregateSystemReadings>(payload.data());
        const auto *child = root->aggregate_readings()->Get(1)->value_as_AggregateSystemReadings();
        const auto *last = child->aggregate_readings()->Get(1)->value_as_Timeseries();
        const auto offset = reinterpret_cast<const uint8_t *>(last) - payload.data();
        std::fill_n(payload.data() + offset, sizeof(flatbuffers::soffset_t), 0xff);
    }
    return payload;
}


// Exercise every wire scalar with the same values and output expectations.
template<typename Value, typename CreateInstance, typename CreateArray>
flatbuffers::Offset<nst::protocol::Reading> instance_reading(flatbuffers::FlatBufferBuilder &builder, bool empty, CreateInstance createInstance, CreateArray createArray,
    nst::protocol::InstanceReadings type)
{
    const auto values = builder.CreateVector(std::vector<Value>(empty ? 0 : 10, static_cast<Value>(1)));
    const auto instance = createInstance(builder, 100, 10, 0, values);
    const auto array = createArray(builder, builder.CreateVector(std::vector{ instance }));
    return nst::protocol::CreateReading(builder, 1, nst::protocol::WindowReadings_NONE, 0, type, array.Union());
}


template<typename CreateWindow, typename CreateArray>
flatbuffers::Offset<nst::protocol::Reading> window_reading(flatbuffers::FlatBufferBuilder &builder, bool empty, CreateWindow createWindow, CreateArray createArray, nst::protocol::WindowReadings type)
{
    auto window = createWindow(builder, 100, 200, 2, 1, 2, 1.5);
    std::vector<decltype(window)> windows;
    if(!empty)
        windows.push_back(window);
    const auto array = createArray(builder, builder.CreateVector(windows));
    return nst::protocol::CreateReading(builder, 1, type, array.Union());
}

}

TEST_CASE("Nstener - decodes direct timeseries roots and unaligned input", "[nstener][timeseries]")
{
    const bool summary = GENERATE(false, true);
    const size_t offset = GENERATE(0, 1);
    const auto payload = TimeseriesPayload();
    std::vector<uint8_t> storage(payload.size() + offset);
    std::copy(payload.begin(), payload.end(), storage.begin() + offset);
    nst::Statistics counts;
    nst::output_options options;
    options.summary = summary;
    options.print_timestamps = true;
    CaptureOutput capture;
    nst::handle_payload(nst::IANA_OCP_ID, nst::PAYLOAD_TYPE_TIMESERIES_V1, storage.data() + offset, payload.size(), counts, options, 123);
    CHECK(counts.Get(NST_STATISTICS_TOTAL_PAYLOADS) == 1);
    CHECK(counts.Get(NST_STATISTICS_TIMESERIES_PAYLOADS) == 1);
    CHECK(counts.Get(NST_STATISTICS_AGGREGATE_PAYLOADS) == 0);
    CHECK(counts.Get(NST_STATISTICS_INSTANCE_READING) == 1);
    CHECK(counts.Get(NST_STATISTICS_INVALID_PAYLOADS) == 0);
    CHECK_THAT(capture.output.str(), Catch::Matchers::ContainsSubstring("latency_recv seq=42 recv_ns=123"));
    if(!summary)
        CHECK_THAT(capture.output.str(), Catch::Matchers::ContainsSubstring("sensor_id=0xffffffff"));
}

TEST_CASE("Nstener - rejects malformed direct timeseries before decoding", "[nstener][timeseries]")
{
    const bool summary = GENERATE(false, true);
    auto payload = TimeseriesPayload();
    const auto root_offset = flatbuffers::ReadScalar<flatbuffers::uoffset_t>(payload.data());
    std::fill_n(payload.data() + root_offset, sizeof(flatbuffers::soffset_t), 0xff);
    nst::Statistics counts;
    nst::output_options options;
    options.summary = summary;
    CaptureOutput capture;
    nst::handle_payload(nst::IANA_OCP_ID, nst::PAYLOAD_TYPE_TIMESERIES_V1, payload.data(), payload.size(), counts, options, 0);
    CHECK(counts.Get(NST_STATISTICS_INVALID_PAYLOADS) == 1);
    CHECK(counts.Get(NST_STATISTICS_TIMESERIES_PAYLOADS) == 0);
    CHECK(counts.Get(NST_STATISTICS_INSTANCE_READING) == 0);
    payload.resize(3);
    nst::handle_payload(nst::IANA_OCP_ID, nst::PAYLOAD_TYPE_TIMESERIES_V1, payload.data(), payload.size(), counts, options, 0);
    CHECK(counts.Get(NST_STATISTICS_INVALID_PAYLOADS) == 2);
}

TEST_CASE("Nstener - documents UDP, TCP, and QUIC selection", "[nstener][cli]")
{
    std::array<char, 7> executable = { 'z', 'a', 'p', 'p', 'l', 'e', '\0' };
    std::array<char, 7> help = { '-', '-', 'h', 'e', 'l', 'p', '\0' };
    char *arguments[] = { executable.data(), help.data() };
    CaptureOutput capture;
    CHECK(nstener_main(2, arguments) == 0);
    CHECK_THAT(capture.output.str(), Catch::Matchers::ContainsSubstring("--transport"));
    CHECK_THAT(capture.output.str(), Catch::Matchers::ContainsSubstring("udp"));
    CHECK_THAT(capture.output.str(), Catch::Matchers::ContainsSubstring("tcp"));
#ifndef NST_DISABLE_QUIC
    CHECK_THAT(capture.output.str(), Catch::Matchers::ContainsSubstring("quic"));
    CHECK_THAT(capture.output.str(), Catch::Matchers::ContainsSubstring("--cert"));
    CHECK_THAT(capture.output.str(), Catch::Matchers::ContainsSubstring("--quic-mode"));
#else
    CHECK_THAT(capture.output.str(), !Catch::Matchers::ContainsSubstring("quic", Catch::CaseSensitive::No));
#endif
}

TEST_CASE("Nstener - rejects invalid command line options", "[nstener][cli]")
{
    const std::vector<std::vector<std::string>> cases = {
        { "--transport" },
        { "--transport", "quic" },
        { "--transport", "quic", "--cert", "server.pem" },
        { "--transport", "quic", "--key", "server.key" },
        { "--transport", "quic", "--cert", "server.pem", "--key", "server.key", "--quic-mode", "both" },
        { "--transport", "udp", "--cert", "server.pem", "--key", "server.key" },
        { "--transport", "tcp", "--ca", "ca.pem" },
        { "--quic-mode", "stream" },
        { "--cert" },
        { "--key" },
        { "--ca" },
        { "--quic-mode" },
        { "--transport", "TCP" },
        { "--host" },
        { "--port" },
        { "--port", "1023" },
        { "--port", "65536" },
        { "--port", "9091tail" },
        { "--port", "invalid" },
        { "--unknown" },
        { "--host", "[invalid" }
    };
    auto arguments = GENERATE_COPY(Catch::Generators::from_range(cases));
    arguments.insert(arguments.begin(), "nstener");
    std::vector<char *> pointers;
    for(auto &argument : arguments)
        pointers.push_back(argument.data());
    CaptureOutput output;
    CaptureOutput errors(std::cerr);
    CHECK(nstener_main(static_cast<int>(pointers.size()), pointers.data()) == 1);
    CHECK_THAT(errors.output.str(), Catch::Matchers::ContainsSubstring("error:"));
}

TEST_CASE("Nstener - rejects empty payloads without classifying them", "[nstener][statistics]")
{
    const bool summary = GENERATE(false, true);
    nst::Statistics counts;
    nst::output_options options;
    options.summary = summary;
    CaptureOutput capture;
    nst::handle_payload(nst::IANA_OCP_ID, nst::PAYLOAD_TYPE_TIMESERIES_V1, nullptr, 0, counts, options, 0);
    CHECK(counts.Get(NST_STATISTICS_TOTAL_PAYLOADS) == 1);
    CHECK(counts.Get(NST_STATISTICS_INVALID_PAYLOADS) == 1);
    CHECK(counts.Get(NST_STATISTICS_TIMESERIES_PAYLOADS) == 0);
    CHECK(counts.Get(NST_STATISTICS_RAW_PAYLOADS) == 0);
}

TEST_CASE("Nstener - counts every window entry and snapshots once per timeseries", "[nstener][statistics]")
{
    using namespace nst::protocol;
    const bool summary = GENERATE(false, true);
    flatbuffers::FlatBufferBuilder builder;
    const auto window = CreateWindowReadingFloat64(builder, 100, 200, 2, 1.0, 2.0, 1.5);
    const auto windows = CreateWindowReadingsArrayFloat64(builder, builder.CreateVector(std::vector{ window, window }));
    const auto reading = CreateReading(builder, 1, WindowReadings_WindowReadingsArrayFloat64, windows.Union());
    const auto snapshotValue = CreateSnapshotValueFloat64(builder, 42.0);
    const auto snapshotReading = CreateSnapshotReading(builder, 1, SnapshotValue_SnapshotValueFloat64, snapshotValue.Union());
    const auto snapshot = CreateSnapshot(builder, 200, builder.CreateVector(std::vector{ snapshotReading }));
    const Namespace deviceNamespace(5703, 1);
    const DeviceURN urn(deviceNamespace, 1);
    const auto timeseries = CreateTimeseries(builder, &urn, builder.CreateVector(std::vector{ reading, reading }), builder.CreateVector(std::vector{ snapshot, snapshot }));
    builder.Finish(timeseries);
    nst::Statistics counts;
    nst::output_options options;
    options.summary = summary;
    CaptureOutput capture;
    nst::handle_payload(nst::IANA_OCP_ID, nst::PAYLOAD_TYPE_TIMESERIES_V1, builder.GetBufferPointer(), builder.GetSize(), counts, options, 0);
    CHECK(counts.Get(NST_STATISTICS_TOTAL_PAYLOADS) == 1);
    CHECK(counts.Get(NST_STATISTICS_TIMESERIES_PAYLOADS) == 1);
    CHECK(counts.Get(NST_STATISTICS_WINDOW_READING) == 4);
    CHECK(counts.Get(NST_STATISTICS_SNAPSHOT) == 1);
    CHECK(counts.Get(NST_STATISTICS_INSTANCE_READING) == 0);
    CHECK(counts.Get(NST_STATISTICS_INVALID_PAYLOADS) == 0);
}

TEST_CASE("Nstener - decodes OCP manifests and unaligned input", "[nstener][manifest]")
{
    const bool summary = GENERATE(false, true);
    const size_t offset = GENERATE(0, 1);
    const auto payload = ManifestPayload();
    std::vector<uint8_t> storage(payload.size() + offset);
    std::copy(payload.begin(), payload.end(), storage.begin() + offset);
    nst::Statistics counts;
    nst::output_options options;
    options.summary = summary;
    CaptureOutput capture;
    nst::handle_payload(nst::IANA_OCP_ID, nst::PAYLOAD_TYPE_SENSOR_MANIFEST_V1, storage.data() + offset, payload.size(), counts, options, 0);
    CHECK(counts.Get(NST_STATISTICS_TOTAL_PAYLOADS) == 1);
    CHECK(counts.Get(NST_STATISTICS_SENSOR_PAYLOADS) == 1);
    CHECK(counts.Get(NST_STATISTICS_RAW_PAYLOADS) == 0);
    CHECK(counts.Get(NST_STATISTICS_INVALID_PAYLOADS) == 0);
    if(summary)
        CHECK(capture.output.str().empty());
    else
        CHECK_THAT(capture.output.str(), Catch::Matchers::ContainsSubstring("SensorManifest: 1 sensor(s)"));
}

TEST_CASE("Nstener - rejects malformed and truncated OCP manifests", "[nstener][manifest]")
{
    const bool summary = GENERATE(false, true);
    auto payload = ManifestPayload();
    const auto root_offset = flatbuffers::ReadScalar<flatbuffers::uoffset_t>(payload.data());
    std::fill_n(payload.data() + root_offset, sizeof(flatbuffers::soffset_t), 0xff);
    nst::Statistics counts;
    nst::output_options options;
    options.summary = summary;
    CaptureOutput capture;
    nst::handle_payload(nst::IANA_OCP_ID, nst::PAYLOAD_TYPE_SENSOR_MANIFEST_V1, payload.data(), payload.size(), counts, options, 0);
    CHECK(counts.Get(NST_STATISTICS_INVALID_PAYLOADS) == 1);
    CHECK(counts.Get(NST_STATISTICS_SENSOR_PAYLOADS) == 0);
    payload.resize(3);
    nst::handle_payload(nst::IANA_OCP_ID, nst::PAYLOAD_TYPE_SENSOR_MANIFEST_V1, payload.data(), payload.size(), counts, options, 0);
    CHECK(counts.Get(NST_STATISTICS_INVALID_PAYLOADS) == 2);
    CHECK(counts.Get(NST_STATISTICS_SENSOR_PAYLOADS) == 0);
}

TEST_CASE("Nstener - treats other namespace pairs as raw payloads", "[nstener][namespace]")
{
    const bool summary = GENERATE(false, true);
    const bool malformed = GENERATE(false, true);
    const uint32_t type = GENERATE(nst::PAYLOAD_TYPE_TIMESERIES_V1, nst::PAYLOAD_TYPE_SENSOR_MANIFEST_V1, nst::PAYLOAD_TYPE_AGGREGATE_TIMESERIES_V1);
    auto payload = type == nst::PAYLOAD_TYPE_TIMESERIES_V1 ? TimeseriesPayload() : type == nst::PAYLOAD_TYPE_SENSOR_MANIFEST_V1 ? ManifestPayload() : AggregatePayload(false);
    if(malformed)
        payload.resize(3);
    const uint32_t iana = type == nst::PAYLOAD_TYPE_AGGREGATE_TIMESERIES_V1 ? nst::IANA_OCP_ID : nst::IANA_NVIDIA_ID;
    nst::Statistics counts;
    nst::output_options options;
    options.summary = summary;
    CaptureOutput capture;
    nst::handle_payload(iana, type, payload.data(), payload.size(), counts, options, 0);
    CHECK(counts.Get(NST_STATISTICS_TOTAL_PAYLOADS) == 1);
    CHECK(counts.Get(NST_STATISTICS_RAW_PAYLOADS) == 1);
    CHECK(counts.Get(NST_STATISTICS_TIMESERIES_PAYLOADS) == 0);
    CHECK(counts.Get(NST_STATISTICS_SENSOR_PAYLOADS) == 0);
    CHECK(counts.Get(NST_STATISTICS_AGGREGATE_PAYLOADS) == 0);
    CHECK(counts.Get(NST_STATISTICS_INVALID_PAYLOADS) == 0);
    if(summary)
        CHECK(capture.output.str().empty());
    else
        CHECK_THAT(capture.output.str(), Catch::Matchers::ContainsSubstring("(raw payload)"));
}

TEST_CASE("Nstener - decodes aggregate leaves hierarchy counts and latency", "[nstener][aggregate]")
{
    const bool nested = GENERATE(false, true);
    const auto payload = AggregatePayload(nested);
    nst::Statistics counts;
    nst::output_options options;
    options.print_timestamps = true;
    CaptureOutput capture;
    nst::handle_payload(nst::IANA_NVIDIA_ID, nst::PAYLOAD_TYPE_AGGREGATE_TIMESERIES_V1, payload.data(), payload.size(), counts, options, 123);
    CHECK(counts.Get(NST_STATISTICS_TOTAL_PAYLOADS) == 1);
    CHECK(counts.Get(NST_STATISTICS_AGGREGATE_PAYLOADS) == 1);
    CHECK(counts.Get(NST_STATISTICS_TIMESERIES_PAYLOADS) == 1);
    CHECK(counts.Get(NST_STATISTICS_INSTANCE_READING) == 1);
    CHECK(counts.Get(NST_STATISTICS_INVALID_PAYLOADS) == 0);
    CHECK_THAT(capture.output.str(), Catch::Matchers::ContainsSubstring("system_id=00000000-0000-0000-0000-000000000000"));
    CHECK_THAT(capture.output.str(), Catch::Matchers::ContainsSubstring("sensor_id=0xffffffff"));
    CHECK_THAT(capture.output.str(), Catch::Matchers::ContainsSubstring("latency_recv seq=42 recv_ns=123"));
    if(nested)
        CHECK_THAT(capture.output.str(), Catch::Matchers::ContainsSubstring("depth=1"));
}

TEST_CASE("Nstener - verifies unaligned aggregates in summary mode", "[nstener][aggregate]")
{
    const auto payload = AggregatePayload(true);
    std::vector<uint8_t> unaligned(payload.size() + 1);
    std::copy(payload.begin(), payload.end(), unaligned.begin() + 1);
    nst::Statistics counts;
    nst::output_options options;
    options.summary = true;
    CaptureOutput capture;
    nst::handle_payload(nst::IANA_NVIDIA_ID, nst::PAYLOAD_TYPE_AGGREGATE_TIMESERIES_V1, unaligned.data() + 1, payload.size(), counts, options, 0);
    CHECK(counts.Get(NST_STATISTICS_AGGREGATE_PAYLOADS) == 1);
    CHECK(counts.Get(NST_STATISTICS_TIMESERIES_PAYLOADS) == 1);
    CHECK(counts.Get(NST_STATISTICS_INSTANCE_READING) == 1);
    CHECK(counts.Get(NST_STATISTICS_INVALID_PAYLOADS) == 0);
    CHECK(capture.output.str().empty());
}

TEST_CASE("Nstener - invalid aggregate leaves are rejected before partial decoding", "[nstener][aggregate]")
{
    auto payload = AggregatePayload(true);
    const auto *root = flatbuffers::GetRoot<nst::protocol::AggregateSystemReadings>(payload.data());
    const auto *nested = root->aggregate_readings()->Get(0)->value_as_AggregateSystemReadings();
    const auto *device = nested->aggregate_readings()->Get(0)->value_as_Timeseries();
    const auto leaf_offset = reinterpret_cast<const uint8_t *>(device) - payload.data();
    std::fill_n(payload.data() + leaf_offset, sizeof(flatbuffers::soffset_t), 0xff);
    nst::Statistics counts;
    nst::output_options options;
    options.summary = true;
    CaptureOutput capture;
    nst::handle_payload(nst::IANA_NVIDIA_ID, nst::PAYLOAD_TYPE_AGGREGATE_TIMESERIES_V1, payload.data(), payload.size(), counts, options, 0);
    CHECK(counts.Get(NST_STATISTICS_INVALID_PAYLOADS) == 1);
    CHECK(counts.Get(NST_STATISTICS_AGGREGATE_PAYLOADS) == 0);
    CHECK(counts.Get(NST_STATISTICS_TIMESERIES_PAYLOADS) == 0);
    CHECK(counts.Get(NST_STATISTICS_WINDOW_READING) == 0);
    CHECK(counts.Get(NST_STATISTICS_INSTANCE_READING) == 0);
    payload.resize(3);
    nst::handle_payload(nst::IANA_NVIDIA_ID, nst::PAYLOAD_TYPE_AGGREGATE_TIMESERIES_V1, payload.data(), payload.size(), counts, options, 0);
    CHECK(counts.Get(NST_STATISTICS_INVALID_PAYLOADS) == 2);
}


TEST_CASE("Nstener - counts nested timeseries and every window after full verification", "[nstener][aggregate][statistics]")
{
    const bool summary = GENERATE(false, true);
    const bool malformed = GENERATE(false, true);
    const auto payload = nested_window_payload(malformed);
    nst::Statistics counts;
    nst::output_options options;
    options.summary = summary;
    CaptureOutput capture;
    nst::handle_payload(nst::IANA_NVIDIA_ID, nst::PAYLOAD_TYPE_AGGREGATE_TIMESERIES_V1, payload.data(), payload.size(), counts, options, 0);
    CHECK(counts.Get(NST_STATISTICS_TOTAL_PAYLOADS) == 1);
    CHECK(counts.Get(NST_STATISTICS_AGGREGATE_PAYLOADS) == (malformed ? 0 : 1));
    CHECK(counts.Get(NST_STATISTICS_TIMESERIES_PAYLOADS) == (malformed ? 0 : 3));
    CHECK(counts.Get(NST_STATISTICS_WINDOW_READING) == (malformed ? 0 : 14));
    CHECK(counts.Get(NST_STATISTICS_INSTANCE_READING) == (malformed ? 0 : 3));
    CHECK(counts.Get(NST_STATISTICS_SNAPSHOT) == (malformed ? 0 : 2));
    CHECK(counts.Get(NST_STATISTICS_INVALID_PAYLOADS) == (malformed ? 1 : 0));
    if(summary)
        CHECK(capture.output.str().empty());
}


TEST_CASE("Nstener - rejects timeseries with a union type but no body", "[nstener][timeseries]")
{
    using namespace nst::protocol;
    const bool summary = GENERATE(false, true);
    const auto [windows, instances, snapshotValue] = GENERATE(Catch::Generators::table<WindowReadings, InstanceReadings, SnapshotValue>({
        { WindowReadings_WindowReadingsArrayInt64,  InstanceReadings_NONE,                         SnapshotValue_NONE               },
        { WindowReadings_WindowReadingsArrayUint64, InstanceReadings_NONE,                         SnapshotValue_NONE               },
        { WindowReadings_NONE,                      InstanceReadings_InstanceReadingsArrayFloat64, SnapshotValue_NONE               },
        { WindowReadings_NONE,                      InstanceReadings_NONE,                         SnapshotValue_SnapshotValueInt64 },
    }));
    flatbuffers::FlatBufferBuilder builder;
    const std::vector readings = { window_reading(builder, false, CreateWindowReadingInt64, CreateWindowReadingsArrayInt64, WindowReadings_WindowReadingsArrayInt64),
        CreateReading(builder, 2, windows, 0, instances) };
    const std::vector snapshotReadings = { CreateSnapshotReading(builder, 1, SnapshotValue_SnapshotValueInt64, CreateSnapshotValueInt64(builder, -2).Union()),
        CreateSnapshotReading(builder, 2, snapshotValue) };
    const auto snapshot = CreateSnapshot(builder, 200, builder.CreateVector(snapshotReadings));
    builder.Finish(CreateTimeseries(builder, nullptr, builder.CreateVector(readings), builder.CreateVector(std::vector{ snapshot })));
    flatbuffers::Verifier verifier(builder.GetBufferPointer(), builder.GetSize());
    REQUIRE(verifier.VerifyBuffer<Timeseries>(nullptr));
    nst::Statistics counts;
    nst::output_options options;
    options.summary = summary;
    CaptureOutput capture;
    nst::handle_payload(nst::IANA_OCP_ID, nst::PAYLOAD_TYPE_TIMESERIES_V1, builder.GetBufferPointer(), builder.GetSize(), counts, options, 0);
    CHECK(counts.Get(NST_STATISTICS_INVALID_PAYLOADS) == 1);
    CHECK(counts.Get(NST_STATISTICS_TIMESERIES_PAYLOADS) == 0);
    CHECK(counts.Get(NST_STATISTICS_WINDOW_READING) == 0);
    CHECK(counts.Get(NST_STATISTICS_INSTANCE_READING) == 0);
    CHECK(counts.Get(NST_STATISTICS_SNAPSHOT) == 0);
    if(!summary)
    {
        CHECK_THAT(capture.output.str(), Catch::Matchers::ContainsSubstring("FlatBuffer verify failed (Timeseries)"));
        CHECK_THAT(capture.output.str(), !Catch::Matchers::ContainsSubstring("Reading ["));
    }
}


TEST_CASE("Nstener - rejects manifests with a unit type but no body", "[nstener][manifest]")
{
    using namespace nst::protocol;
    const bool summary = GENERATE(false, true);
    const auto unit = GENERATE(Unit_PLDMUnit, Unit_GPUMgmtUnit);
    flatbuffers::FlatBufferBuilder builder;
    const std::vector sensors = { CreateSensor(builder, 1, nullptr, 0, Unit_PLDMUnit, CreatePLDMUnit(builder, PLDMSensorUnits_DegreesC).Union()), CreateSensor(builder, 2, nullptr, 0, unit) };
    builder.Finish(CreateSensorManifest(builder, builder.CreateVector(sensors)));
    flatbuffers::Verifier verifier(builder.GetBufferPointer(), builder.GetSize());
    REQUIRE(verifier.VerifyBuffer<SensorManifest>(nullptr));
    nst::Statistics counts;
    nst::output_options options;
    options.summary = summary;
    CaptureOutput capture;
    nst::handle_payload(nst::IANA_OCP_ID, nst::PAYLOAD_TYPE_SENSOR_MANIFEST_V1, builder.GetBufferPointer(), builder.GetSize(), counts, options, 0);
    CHECK(counts.Get(NST_STATISTICS_INVALID_PAYLOADS) == 1);
    CHECK(counts.Get(NST_STATISTICS_SENSOR_PAYLOADS) == 0);
    if(summary)
        CHECK(capture.output.str().empty());
    else
        CHECK_THAT(capture.output.str(), Catch::Matchers::ContainsSubstring("FlatBuffer verify failed (SensorManifest)"));
}


TEST_CASE("Nstener - rejects aggregates with a nested union type but no body", "[nstener][aggregate]")
{
    using namespace nst::protocol;
    const bool summary = GENERATE(false, true);
    const bool missingLeafWindow = GENERATE(false, true);
    flatbuffers::FlatBufferBuilder builder;
    const auto valid = CreateAggregateReading(builder, AggregateReadingValue_Timeseries, TimeseriesFB(builder).Union());
    auto malformed = CreateAggregateReading(builder, AggregateReadingValue_Timeseries);
    if(missingLeafWindow)
    {
        const auto reading = CreateReading(builder, 1, WindowReadings_WindowReadingsArrayUint64);
        const auto leaf = CreateTimeseries(builder, nullptr, builder.CreateVector(std::vector{ reading }));
        malformed = CreateAggregateReading(builder, AggregateReadingValue_Timeseries, leaf.Union());
    }
    const auto nested = CreateAggregateSystemReadings(builder, 0, builder.CreateVector(std::vector{ valid, malformed }));
    const auto nestedEntry = CreateAggregateReading(builder, AggregateReadingValue_AggregateSystemReadings, nested.Union());
    builder.Finish(CreateAggregateSystemReadings(builder, 0, builder.CreateVector(std::vector{ valid, nestedEntry })));
    flatbuffers::Verifier verifier(builder.GetBufferPointer(), builder.GetSize());
    REQUIRE(verifier.VerifyBuffer<AggregateSystemReadings>(nullptr));
    nst::Statistics counts;
    nst::output_options options;
    options.summary = summary;
    CaptureOutput capture;
    nst::handle_payload(nst::IANA_NVIDIA_ID, nst::PAYLOAD_TYPE_AGGREGATE_TIMESERIES_V1, builder.GetBufferPointer(), builder.GetSize(), counts, options, 0);
    CHECK(counts.Get(NST_STATISTICS_INVALID_PAYLOADS) == 1);
    CHECK(counts.Get(NST_STATISTICS_AGGREGATE_PAYLOADS) == 0);
    CHECK(counts.Get(NST_STATISTICS_TIMESERIES_PAYLOADS) == 0);
    if(!summary)
        CHECK_THAT(capture.output.str(), Catch::Matchers::ContainsSubstring("FlatBuffer verify failed (AggregateSystemReadings)"));
}


TEST_CASE("Nstener - prints a missing window array as none", "[nstener][printing]")
{
    CaptureOutput capture;
    nst::print_window_array<nst::protocol::WindowReadingsArrayInt64>(nullptr, "int64");
    CHECK(capture.output.str() == "    window: (none)\n");
}


TEST_CASE("Nstener - prints every supported numeric reading category", "[nstener][printing]")
{
    using namespace nst::protocol;
    const bool empty = GENERATE(false, true);
    flatbuffers::FlatBufferBuilder builder;
    const std::vector<flatbuffers::Offset<Reading>> readings = { instance_reading<int16_t>(builder, empty, CreateInstanceReadingsInt16, CreateInstanceReadingsArrayInt16,
                                                                     InstanceReadings_InstanceReadingsArrayInt16),
        instance_reading<uint16_t>(builder, empty, CreateInstanceReadingsUint16, CreateInstanceReadingsArrayUint16, InstanceReadings_InstanceReadingsArrayUint16),
        instance_reading<int32_t>(builder, empty, CreateInstanceReadingsInt32, CreateInstanceReadingsArrayInt32, InstanceReadings_InstanceReadingsArrayInt32),
        instance_reading<uint32_t>(builder, empty, CreateInstanceReadingsUint32, CreateInstanceReadingsArrayUint32, InstanceReadings_InstanceReadingsArrayUint32),
        instance_reading<int64_t>(builder, empty, CreateInstanceReadingsInt64, CreateInstanceReadingsArrayInt64, InstanceReadings_InstanceReadingsArrayInt64),
        instance_reading<uint64_t>(builder, empty, CreateInstanceReadingsUint64, CreateInstanceReadingsArrayUint64, InstanceReadings_InstanceReadingsArrayUint64),
        instance_reading<float>(builder, empty, CreateInstanceReadingsFloat32, CreateInstanceReadingsArrayFloat32, InstanceReadings_InstanceReadingsArrayFloat32),
        instance_reading<double>(builder, empty, CreateInstanceReadingsFloat64, CreateInstanceReadingsArrayFloat64, InstanceReadings_InstanceReadingsArrayFloat64),
        instance_reading<uint8_t>(builder, empty, CreateInstanceReadingsByte, CreateInstanceReadingsArrayByte, InstanceReadings_InstanceReadingsArrayByte),
        instance_reading<uint8_t>(builder, empty, CreateInstanceReadingsBool, CreateInstanceReadingsArrayBool, InstanceReadings_InstanceReadingsArrayBool),
        window_reading(builder, empty, CreateWindowReadingInt16, CreateWindowReadingsArrayInt16, WindowReadings_WindowReadingsArrayInt16),
        window_reading(builder, empty, CreateWindowReadingUint16, CreateWindowReadingsArrayUint16, WindowReadings_WindowReadingsArrayUint16),
        window_reading(builder, empty, CreateWindowReadingInt32, CreateWindowReadingsArrayInt32, WindowReadings_WindowReadingsArrayInt32),
        window_reading(builder, empty, CreateWindowReadingUint32, CreateWindowReadingsArrayUint32, WindowReadings_WindowReadingsArrayUint32),
        window_reading(builder, empty, CreateWindowReadingInt64, CreateWindowReadingsArrayInt64, WindowReadings_WindowReadingsArrayInt64),
        window_reading(builder, empty, CreateWindowReadingUint64, CreateWindowReadingsArrayUint64, WindowReadings_WindowReadingsArrayUint64),
        window_reading(builder, empty, CreateWindowReadingFloat32, CreateWindowReadingsArrayFloat32, WindowReadings_WindowReadingsArrayFloat32),
        window_reading(builder, empty, CreateWindowReadingFloat64, CreateWindowReadingsArrayFloat64, WindowReadings_WindowReadingsArrayFloat64),
        window_reading(builder, empty, CreateWindowReadingByte, CreateWindowReadingsArrayByte, WindowReadings_WindowReadingsArrayByte) };
    builder.Finish(CreateTimeseries(builder, nullptr, builder.CreateVector(readings)));
    nst::Statistics counts;
    nst::output_options options;
    CaptureOutput capture;
    nst::handle_payload(nst::IANA_OCP_ID, nst::PAYLOAD_TYPE_TIMESERIES_V1, builder.GetBufferPointer(), builder.GetSize(), counts, options, 0);
    CHECK(counts.Get(NST_STATISTICS_INVALID_PAYLOADS) == 0);
    CHECK(counts.Get(NST_STATISTICS_WINDOW_READING) == (empty ? 0 : 9));
    CHECK(counts.Get(NST_STATISTICS_INSTANCE_READING) == 1);
    for(const auto *label : { "int16", "uint16", "int32", "uint32", "int64", "uint64", "float32", "float64", "byte", "bool" })
    {
        CHECK_THAT(capture.output.str(), Catch::Matchers::ContainsSubstring("InstanceReadingsArray"));
        if(!empty)
            CHECK_THAT(capture.output.str(), Catch::Matchers::ContainsSubstring(std::string("first_instance_values(") + label + "): 1, 1, 1, 1, 1, 1, 1, 1, ..."));
    }
    CHECK_THAT(capture.output.str(), Catch::Matchers::ContainsSubstring(empty ? "instance_value_count: 0" : "instance_value_count: 10"));
    if(!empty)
    {
        for(const auto *label : { "int16", "uint16", "int32", "uint32", "int64", "uint64", "float32", "float64", "byte" })
            CHECK_THAT(capture.output.str(), Catch::Matchers::ContainsSubstring(std::string("window (") + label + "): 1 entries"));
        CHECK_THAT(capture.output.str(), Catch::Matchers::ContainsSubstring("start_ms=100 end_ms=200 nsamples=2 min=1 max=2 avg=1.5"));
    }
}


TEST_CASE("Nstener - prints all snapshot scalar types", "[nstener][printing]")
{
    using namespace nst::protocol;
    flatbuffers::FlatBufferBuilder builder;
    const std::vector<flatbuffers::Offset<SnapshotReading>> values = { CreateSnapshotReading(builder, 1),
        CreateSnapshotReading(builder, 2, SnapshotValue_SnapshotValueInt16, CreateSnapshotValueInt16(builder, -2).Union()),
        CreateSnapshotReading(builder, 3, SnapshotValue_SnapshotValueUint16, CreateSnapshotValueUint16(builder, 2).Union()),
        CreateSnapshotReading(builder, 4, SnapshotValue_SnapshotValueInt32, CreateSnapshotValueInt32(builder, -2).Union()),
        CreateSnapshotReading(builder, 5, SnapshotValue_SnapshotValueUint32, CreateSnapshotValueUint32(builder, 2).Union()),
        CreateSnapshotReading(builder, 10, SnapshotValue_SnapshotValueInt64, CreateSnapshotValueInt64(builder, -2).Union()),
        CreateSnapshotReading(builder, 11, SnapshotValue_SnapshotValueUint64, CreateSnapshotValueUint64(builder, 2).Union()),
        CreateSnapshotReading(builder, 6, SnapshotValue_SnapshotValueFloat32, CreateSnapshotValueFloat32(builder, 2.5).Union()),
        CreateSnapshotReading(builder, 7, SnapshotValue_SnapshotValueFloat64, CreateSnapshotValueFloat64(builder, 2.5).Union()),
        CreateSnapshotReading(builder, 8, SnapshotValue_SnapshotValueByte, CreateSnapshotValueByte(builder, 2).Union()),
        CreateSnapshotReading(builder, 9, SnapshotValue_SnapshotValueBool, CreateSnapshotValueBool(builder, true).Union()) };
    const auto snapshot = CreateSnapshot(builder, 123, builder.CreateVector(values));
    const auto emptySnapshot = CreateSnapshot(builder, 124);
    builder.Finish(CreateTimeseries(builder, nullptr, builder.CreateVector(std::vector<flatbuffers::Offset<Reading>>()), builder.CreateVector(std::vector{ snapshot, emptySnapshot })));
    nst::Statistics counts;
    nst::output_options options;
    CaptureOutput capture;
    nst::handle_payload(nst::IANA_OCP_ID, nst::PAYLOAD_TYPE_TIMESERIES_V1, builder.GetBufferPointer(), builder.GetSize(), counts, options, 0);
    CHECK_THAT(capture.output.str(), Catch::Matchers::ContainsSubstring("Snapshots: 2 snapshot(s), 11 reading(s) total"));
    for(const auto *value : { "(none)", "int16:-2", "uint16:2", "int32:-2", "uint32:2", "int64:-2", "uint64:2", "float32:2.5", "float64:2.5", "byte:2", "bool:true" })
        CHECK_THAT(capture.output.str(), Catch::Matchers::ContainsSubstring(std::string("value=") + value));
    CHECK(counts.Get(NST_STATISTICS_SNAPSHOT) == 1);
    CHECK(counts.Get(NST_STATISTICS_INVALID_PAYLOADS) == 0);
}
