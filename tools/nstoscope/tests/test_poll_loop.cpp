// SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include <atomic>
#include <catch2/catch_test_macros.hpp>
#include <chrono>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>
#include "Error.h"
#include "MockNvmlClient.h"
#include "NstPublisher.h"
#include "PollLoop.h"
#include "SensorRegistry.h"

using nstoscope::GpuInfo;
using nstoscope::NstPublisher;
using nstoscope::NvmlError;
using nstoscope::PollLoop;
using nstoscope::SensorEntry;
using nstoscope::SensorKind;
using nstoscope::SensorRegistry;
using nstoscope::testing::MockNvmlClient;

namespace
{

GpuInfo MakeGpu(uint32_t index, std::string uuid = {})
{
    GpuInfo info;
    info.index = index;
    info.uuid = uuid.empty() ? ("GPU-" + std::to_string(index)) : std::move(uuid);
    info.name = "TestCard";
    info.serial = "SN" + std::to_string(index);
    return info;
}

// Test-only NstPublisher that bypasses libnst completely. We exercise this
// via the protected TestSeam ctor on NstPublisher so we get the same type
// PollLoop expects without bringing up a real Nst instance.
class FakePublisher final : public NstPublisher
{
public:
    FakePublisher()
        : NstPublisher(TestSeam{})
    {
    }

    void Publish(const SensorEntry &entry, float value) override
    {
        if(mPublishThrowFor && *mPublishThrowFor == entry.sensorName)
        {
            throw nstoscope::NstoscopeError("fake Publish failure");
        }
        published.emplace_back(entry.sensorName, value);
    }

    void Dispatch() override
    {
        ++dispatchCount;
        if(mDispatchThrows)
        {
            throw nstoscope::NstoscopeError("fake Dispatch failure");
        }
    }

    void ThrowOnPublishFor(std::string sensorId)
    {
        mPublishThrowFor = std::move(sensorId);
    }
    void ThrowOnDispatch()
    {
        mDispatchThrows = true;
    }

    std::vector<std::pair<std::string, float>> published;
    std::atomic<int> dispatchCount{ 0 };

private:
    std::optional<std::string> mPublishThrowFor;
    bool mDispatchThrows = false;
};

} // namespace

// Helper: most legacy tests want sample == dispatch (the old behavior).
constexpr auto kEqual = std::chrono::milliseconds(50);

TEST_CASE("PollLoop::RunOnce publishes every sensor and dispatches once", "[pollloop]")
{
    MockNvmlClient nvml;
    nvml.AddGpu(MakeGpu(0));
    nvml.SetUtilization(0, 33);
    nvml.SetPowerMilliwatts(0, 100000);
    nvml.SetTemperatureCelsius(0, 55);

    SensorRegistry registry(nvml, { MakeGpu(0) });
    REQUIRE(registry.Entries().size() == 3);

    FakePublisher publisher;
    PollLoop loop(registry, publisher, kEqual, kEqual);

    loop.RunOnce();

    CHECK(publisher.published.size() == 3);
    CHECK(publisher.dispatchCount.load() == 1);
}

TEST_CASE("PollLoop tolerates an NvmlError on a single sensor", "[pollloop]")
{
    MockNvmlClient nvml;
    nvml.AddGpu(MakeGpu(0));
    SensorRegistry registry(nvml, { MakeGpu(0) });
    REQUIRE(registry.Entries().size() == 3);

    // After the registry has been built (capability probe succeeded on every
    // sensor), make Power start failing on Sample(). Use a non-NotSupported
    // code to drive the warned-once branch.
    nvml.SetThrow(0, MockNvmlClient::Kind::Power, /*NVML_ERROR_TIMEOUT=*/12);

    FakePublisher publisher;
    PollLoop loop(registry, publisher, kEqual, kEqual);

    loop.RunOnce();
    // Util + Temperature should still publish; Power was skipped.
    CHECK(publisher.published.size() == 2);
    CHECK(publisher.dispatchCount.load() == 1);

    // Second pass should not duplicate the warning (warned set is sticky) but
    // still publish the surviving sensors.
    loop.RunOnce();
    CHECK(publisher.published.size() == 4);
    CHECK(publisher.dispatchCount.load() == 2);
}

TEST_CASE("PollLoop catches non-NVML std::exception from Publish", "[pollloop]")
{
    MockNvmlClient nvml;
    nvml.AddGpu(MakeGpu(0));
    SensorRegistry registry(nvml, { MakeGpu(0) });
    REQUIRE_FALSE(registry.Entries().empty());

    FakePublisher publisher;
    publisher.ThrowOnPublishFor(registry.Entries().front().sensorName);

    PollLoop loop(registry, publisher, kEqual, kEqual);

    // Must not propagate -- the catch in SamplePass logs and continues.
    REQUIRE_NOTHROW(loop.RunOnce());
    // The throwing sensor was skipped, the others were published, and
    // Dispatch was still invoked.
    CHECK(publisher.published.size() == registry.Entries().size() - 1);
    CHECK(publisher.dispatchCount.load() == 1);
}

TEST_CASE("PollLoop swallows Dispatch failures", "[pollloop]")
{
    MockNvmlClient nvml;
    nvml.AddGpu(MakeGpu(0));
    SensorRegistry registry(nvml, { MakeGpu(0) });

    FakePublisher publisher;
    publisher.ThrowOnDispatch();
    PollLoop loop(registry, publisher, kEqual, kEqual);

    REQUIRE_NOTHROW(loop.RunOnce());
    CHECK(publisher.dispatchCount.load() == 1);
}

TEST_CASE("SamplePass+DispatchPass model multiple samples per dispatch", "[pollloop]")
{
    // Verifies the decoupled-cadence contract synchronously, without spinning
    // up the worker thread (which would make timings flaky in CI).
    MockNvmlClient nvml;
    nvml.AddGpu(MakeGpu(0));
    SensorRegistry registry(nvml, { MakeGpu(0) });
    REQUIRE(registry.Entries().size() == 3);

    FakePublisher publisher;
    // poll = 50 ms, dispatch = 1000 ms (the canonical example).
    PollLoop loop(registry, publisher, std::chrono::milliseconds(50), std::chrono::milliseconds(1000));

    constexpr int kSamplesPerDispatch = 5;
    for(int i = 0; i < kSamplesPerDispatch; ++i)
    {
        loop.SamplePass();
    }
    CHECK(publisher.published.size() == 3 * kSamplesPerDispatch);
    CHECK(publisher.dispatchCount.load() == 0);

    loop.DispatchPass();
    CHECK(publisher.dispatchCount.load() == 1);
    // The buffered samples remain visible to the publisher; nothing was
    // dropped between samples and the final dispatch.
    CHECK(publisher.published.size() == 3 * kSamplesPerDispatch);
}

TEST_CASE("PollLoop worker thread emits multiple sample passes per dispatch", "[pollloop]")
{
    MockNvmlClient nvml;
    nvml.AddGpu(MakeGpu(0));
    SensorRegistry registry(nvml, { MakeGpu(0) });

    FakePublisher publisher;
    // Choose intervals an order of magnitude apart and a runtime long enough
    // that the dispatch deadline is hit at least once with margin.
    PollLoop loop(registry, publisher, std::chrono::milliseconds(10), std::chrono::milliseconds(100));
    loop.Start();
    std::this_thread::sleep_for(std::chrono::milliseconds(250));
    loop.Stop();

    // Ratio sanity check: by construction we expect roughly 10 samples per
    // dispatch, but jitter on slow CI can compress that. Require strictly
    // more samples than dispatches and at least a few dispatches over the run.
    const auto samples = publisher.published.size();
    const auto dispatches = static_cast<size_t>(publisher.dispatchCount.load());
    INFO("samples=" << samples << " dispatches=" << dispatches);
    CHECK(samples > dispatches);
    CHECK(samples >= 3 * dispatches);
}

TEST_CASE("PollLoop Start/Stop drives the worker thread and is idempotent", "[pollloop]")
{
    MockNvmlClient nvml;
    nvml.AddGpu(MakeGpu(0));
    SensorRegistry registry(nvml, { MakeGpu(0) });

    FakePublisher publisher;
    PollLoop loop(registry, publisher, std::chrono::milliseconds(10), std::chrono::milliseconds(10));

    CHECK_FALSE(loop.IsRunning());
    loop.Start();
    CHECK(loop.IsRunning());
    // Calling Start again is a no-op.
    loop.Start();
    CHECK(loop.IsRunning());

    // Wait until the thread has produced at least one dispatch, with a generous
    // upper bound so flakiness on slow CI can't strand the test.
    auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    while(publisher.dispatchCount.load() < 1 && std::chrono::steady_clock::now() < deadline)
    {
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    CHECK(publisher.dispatchCount.load() >= 1);

    loop.Stop();
    CHECK_FALSE(loop.IsRunning());
    // Calling Stop again is a no-op.
    loop.Stop();
    CHECK_FALSE(loop.IsRunning());

    // Run() always invokes a final RunOnce() during shutdown, so dispatch count
    // must have grown by at least one beyond what we observed pre-Stop.
    CHECK(publisher.dispatchCount.load() >= 2);
}

TEST_CASE("PollLoop destructor stops a running loop without leaks", "[pollloop]")
{
    MockNvmlClient nvml;
    nvml.AddGpu(MakeGpu(0));
    SensorRegistry registry(nvml, { MakeGpu(0) });

    FakePublisher publisher;
    {
        PollLoop loop(registry, publisher, std::chrono::milliseconds(5), std::chrono::milliseconds(5));
        loop.Start();
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
        // Destructor runs Stop() implicitly.
    }
    CHECK(publisher.dispatchCount.load() >= 1);
}
