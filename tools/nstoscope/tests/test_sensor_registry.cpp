// SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_floating_point.hpp>
#include <set>
#include <variant>
#include "MockNvmlClient.h"
#include "SensorRegistry.h"

using nstoscope::GpuInfo;
using nstoscope::SensorEntry;
using nstoscope::SensorKind;
using nstoscope::SensorRegistry;
using nstoscope::testing::MockNvmlClient;

namespace
{

GpuInfo MakeGpu(uint32_t index, std::string uuid, std::string name)
{
    GpuInfo info;
    info.index = index;
    info.uuid = std::move(uuid);
    info.name = std::move(name);
    info.serial = "SN" + std::to_string(index);
    return info;
}

nst::PLDMSensorUnits AsPldmUnit(const nst::SensorUnit &unit)
{
    return std::get<nst::PLDMSensorUnits>(unit);
}

} // namespace

TEST_CASE("Two GPUs produce six sensor entries", "[registry]")
{
    MockNvmlClient nvml;
    nvml.AddGpu(MakeGpu(0, "GPU-aaaa", "H100"));
    nvml.AddGpu(MakeGpu(1, "GPU-bbbb", "H100"));

    SensorRegistry registry(nvml, { MakeGpu(0, "GPU-aaaa", "H100"), MakeGpu(1, "GPU-bbbb", "H100") });
    REQUIRE(registry.Entries().size() == 6);

    std::set<std::string> names;
    std::set<uint16_t> ids;
    for(const auto &entry : registry.Entries())
    {
        names.insert(entry.sensorName);
        ids.insert(entry.sensorId);
    }
    CHECK(names.size() == 6);
    CHECK(ids.size() == 6);
    CHECK(names.count("GPU-aaaa.utilization") == 1);
    CHECK(names.count("GPU-aaaa.power") == 1);
    CHECK(names.count("GPU-aaaa.temperature") == 1);
    CHECK(names.count("GPU-bbbb.utilization") == 1);
    CHECK(names.count("GPU-bbbb.power") == 1);
    CHECK(names.count("GPU-bbbb.temperature") == 1);
}

TEST_CASE("Sensor IDs are assigned sequentially from 1", "[registry]")
{
    MockNvmlClient nvml;
    nvml.AddGpu(MakeGpu(0, "GPU-x", "TestCard"));
    SensorRegistry registry(nvml, { MakeGpu(0, "GPU-x", "TestCard") });
    REQUIRE(registry.Entries().size() == 3);

    CHECK(registry.Entries()[0].sensorId == 1);
    CHECK(registry.Entries()[1].sensorId == 2);
    CHECK(registry.Entries()[2].sensorId == 3);
}

TEST_CASE("PLDM unit mapping is correct", "[registry]")
{
    MockNvmlClient nvml;
    nvml.AddGpu(MakeGpu(0, "GPU-x", "TestCard"));

    SensorRegistry registry(nvml, { MakeGpu(0, "GPU-x", "TestCard") });
    REQUIRE(registry.Entries().size() == 3);

    for(const auto &entry : registry.Entries())
    {
        switch(entry.kind)
        {
        case SensorKind::Utilization:
            CHECK(AsPldmUnit(entry.unit) == nst::PLDMSensorUnits::Percentage);
            break;
        case SensorKind::Power:
            CHECK(AsPldmUnit(entry.unit) == nst::PLDMSensorUnits::Watts);
            break;
        case SensorKind::Temperature:
            CHECK(AsPldmUnit(entry.unit) == nst::PLDMSensorUnits::DegreesC);
            break;
        }
    }
}

TEST_CASE("Sample converts power milliwatts to watts", "[registry]")
{
    MockNvmlClient nvml;
    nvml.AddGpu(MakeGpu(0, "GPU-x", "TestCard"));
    nvml.SetUtilization(0, 87);
    nvml.SetPowerMilliwatts(0, 250000); // 250 W
    nvml.SetTemperatureCelsius(0, 71);

    SensorRegistry registry(nvml, { MakeGpu(0, "GPU-x", "TestCard") });
    REQUIRE(registry.Entries().size() == 3);

    for(const auto &entry : registry.Entries())
    {
        const float v = registry.Sample(entry);
        switch(entry.kind)
        {
        case SensorKind::Utilization:
            CHECK_THAT(v, Catch::Matchers::WithinAbs(87.0f, 1e-4f));
            break;
        case SensorKind::Power:
            CHECK_THAT(v, Catch::Matchers::WithinAbs(250.0f, 1e-4f));
            break;
        case SensorKind::Temperature:
            CHECK_THAT(v, Catch::Matchers::WithinAbs(71.0f, 1e-4f));
            break;
        }
    }
}

TEST_CASE("NVML_ERROR_NOT_SUPPORTED skips a sensor without dropping the others", "[registry]")
{
    MockNvmlClient nvml;
    nvml.AddGpu(MakeGpu(0, "GPU-x", "ConsumerCard"));
    nvml.AddGpu(MakeGpu(1, "GPU-y", "DataCenterCard"));
    // Consumer card returns NOT_SUPPORTED for power.
    constexpr int kNvmlErrorNotSupported = 3; // matches nvml.h NVML_ERROR_NOT_SUPPORTED
    nvml.SetThrow(0, MockNvmlClient::Kind::Power, kNvmlErrorNotSupported);

    SensorRegistry registry(nvml, { MakeGpu(0, "GPU-x", "ConsumerCard"), MakeGpu(1, "GPU-y", "DataCenterCard") });

    // Expect 5 entries: GPU0 has util+temp; GPU1 has all three.
    CHECK(registry.Entries().size() == 5);
    bool foundConsumerPower = false;
    for(const auto &entry : registry.Entries())
    {
        if(entry.gpuIndex == 0 && entry.kind == SensorKind::Power)
        {
            foundConsumerPower = true;
        }
    }
    CHECK_FALSE(foundConsumerPower);
}

TEST_CASE("BuildSensorInfo populates DeviceDetail", "[registry]")
{
    MockNvmlClient nvml;
    nvml.AddGpu(MakeGpu(0, "GPU-x", "H100-SXM"));
    SensorRegistry registry(nvml, { MakeGpu(0, "GPU-x", "H100-SXM") });
    REQUIRE_FALSE(registry.Entries().empty());

    const auto &entry = registry.Entries()[0];
    auto info = registry.BuildSensorInfo(entry);
    REQUIRE(info.device_detail.has_value());
    CHECK(info.device_detail->type == "GPU");
    CHECK(info.device_detail->id == "GPU-x");
    CHECK(info.device_detail->manufacturer == "NVIDIA");
    CHECK(info.device_detail->model_name == "H100-SXM");
    CHECK(info.device_detail->serial_number == "SN0");
    CHECK(info.sensor_id == entry.sensorId);
}

TEST_CASE("BuildSensorInfo falls back to 'NVIDIA GPU' when name is empty", "[registry]")
{
    MockNvmlClient nvml;
    GpuInfo gpu = MakeGpu(0, "GPU-no-name", /*name=*/"");
    nvml.AddGpu(gpu);
    SensorRegistry registry(nvml, { gpu });
    REQUIRE_FALSE(registry.Entries().empty());

    auto info = registry.BuildSensorInfo(registry.Entries()[0]);
    REQUIRE(info.device_detail.has_value());
    CHECK(info.device_detail->model_name == "NVIDIA GPU");
}

TEST_CASE("MakeSensorName is stable and namespaced by UUID", "[registry]")
{
    CHECK(SensorRegistry::MakeSensorName("GPU-abc", SensorKind::Utilization) == "GPU-abc.utilization");
    CHECK(SensorRegistry::MakeSensorName("GPU-abc", SensorKind::Power) == "GPU-abc.power");
    CHECK(SensorRegistry::MakeSensorName("GPU-abc", SensorKind::Temperature) == "GPU-abc.temperature");
    // Different UUIDs never collide.
    CHECK(SensorRegistry::MakeSensorName("GPU-aaa", SensorKind::Power) != SensorRegistry::MakeSensorName("GPU-bbb", SensorKind::Power));
}

TEST_CASE("Probe propagates non-NotSupported NVML errors", "[registry]")
{
    MockNvmlClient nvml;
    nvml.AddGpu(MakeGpu(0, "GPU-x", "TestCard"));
    // NVML_ERROR_DRIVER_NOT_LOADED = 9 is not "not supported"; should bubble out.
    nvml.SetThrow(0, MockNvmlClient::Kind::Utilization, 9);

    REQUIRE_THROWS_AS(SensorRegistry(nvml, { MakeGpu(0, "GPU-x", "TestCard") }), nstoscope::NvmlError);
}

TEST_CASE("Sample re-throws NvmlError post-construction", "[registry]")
{
    MockNvmlClient nvml;
    nvml.AddGpu(MakeGpu(0, "GPU-x", "TestCard"));
    SensorRegistry registry(nvml, { MakeGpu(0, "GPU-x", "TestCard") });

    // Configure a Sample-time failure (post-probe) so RunOnce-style callers
    // observe a thrown NvmlError.
    nvml.SetThrow(0, MockNvmlClient::Kind::Temperature, /*timeout=*/12);
    bool sawThrow = false;
    for(const auto &entry : registry.Entries())
    {
        if(entry.kind != SensorKind::Temperature)
        {
            continue;
        }
        try
        {
            (void)registry.Sample(entry);
        }
        catch(const nstoscope::NvmlError &e)
        {
            sawThrow = true;
            CHECK(e.Code() == 12);
        }
    }
    CHECK(sawThrow);
}

TEST_CASE("MakeSensorName handles unknown sensor kinds", "[registry]")
{
    CHECK(SensorRegistry::MakeSensorName("GPU-x", static_cast<SensorKind>(99)) == "GPU-x.unknown");
}

TEST_CASE("UnitFor handles unknown sensor kinds", "[registry]")
{
    const auto unit = SensorRegistry::UnitFor(static_cast<SensorKind>(99));
    CHECK(std::get<nst::PLDMSensorUnits>(unit) == nst::PLDMSensorUnits::None);
}

TEST_CASE("Sample returns zero for unknown sensor kinds", "[registry]")
{
    MockNvmlClient nvml;
    nvml.AddGpu(MakeGpu(0, "GPU-x", "TestCard"));
    SensorRegistry registry(nvml, { MakeGpu(0, "GPU-x", "TestCard") });
    REQUIRE_FALSE(registry.Entries().empty());

    auto entry = registry.Entries().front();
    entry.kind = static_cast<SensorKind>(99);
    CHECK(registry.Sample(entry) == 0.0f);
}

TEST_CASE("Probe rethrows non-NotSupported NVML errors after logging", "[registry]")
{
    MockNvmlClient nvml;
    nvml.AddGpu(MakeGpu(0, "GPU-x", "TestCard"));
    nvml.SetThrow(0, MockNvmlClient::Kind::Temperature, /*timeout=*/12);
    REQUIRE_THROWS_AS(SensorRegistry(nvml, { MakeGpu(0, "GPU-x", "TestCard") }), nstoscope::NvmlError);
}
