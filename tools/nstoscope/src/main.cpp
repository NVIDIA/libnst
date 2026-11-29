// SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include <atomic>
#include <chrono>
#include <csignal>
#include <iostream>
#include <sstream>
#include <thread>
#include <variant>
#include "Config.h"
#include "Logging.h"
#include "NstPublisher.h"
#include "NvmlClient.h"
#include "PollLoop.h"
#include "SensorRegistry.h"

// Signal handler declared with C language linkage; extern "C" must not live
// inside a namespace, so it is declared here and defined below main's namespace.
extern "C" void HandleSignal(int signum);

namespace
{

// Async-signal-safe stop flag. Held in a function-local static (constant-
// initialized, so it is ready before any signal can arrive) instead of a
// mutable namespace-scope global. Polled by the main thread; the poll thread
// observes it indirectly via PollLoop::Stop().
std::atomic<bool> &StopFlag()
{
    static std::atomic flag{ false };
    return flag;
}

void InstallSignalHandlers()
{
    struct sigaction sa
    {
    };
    sa.sa_handler = &HandleSignal;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = 0;
    sigaction(SIGINT, &sa, nullptr);
    sigaction(SIGTERM, &sa, nullptr);
}

int RunPrintManifest(const nstoscope::Config &cfg, nstoscope::NvmlClient &nvml)
{
    const auto gpus = nvml.Enumerate();
    if(gpus.empty())
    {
        std::cerr << "No NVIDIA GPUs found.\n";
        return 3;
    }
    nstoscope::SensorRegistry registry(nvml, gpus);
    std::cout << "# sensor_id\tunit\tgpu_uuid\tgpu_index\tsensor_name\tgpu_name\n";
    for(const auto &entry : registry.Entries())
    {
        const int unitValue = std::visit([](const auto &u) { return static_cast<int>(u); }, entry.unit);
        std::cout << entry.sensorId << '\t' << unitValue << '\t' << entry.gpuUuid << '\t' << entry.gpuIndex << '\t' << entry.sensorName << '\t' << entry.gpuName << '\n';
    }
    (void)cfg;
    return 0;
}

} // namespace

extern "C" void HandleSignal(int signum)
{
    (void)signum;
    StopFlag().store(true);
}

int main(int argc, char **argv)
{
    auto parseResult = nstoscope::ParseConfig(argc, argv, std::cout, std::cerr);
    switch(parseResult.outcome)
    {
    case nstoscope::ParseOutcome::HelpRequested:
        return 0;
    case nstoscope::ParseOutcome::Error:
        return 1;
    case nstoscope::ParseOutcome::Run:
        break;
    }
    const auto &cfg = parseResult.config;
    nstoscope::SetLogLevel(cfg.logLevel);

    InstallSignalHandlers();

    std::unique_ptr<nstoscope::NvmlClient> nvml;
    try
    {
        nvml = std::make_unique<nstoscope::NvmlClient>();
    }
    catch(const std::exception &e)
    {
        nstoscope::LogError(std::string("Failed to initialize NVML: ") + e.what());
        return 2;
    }

    if(cfg.printManifest)
    {
        try
        {
            return RunPrintManifest(cfg, *nvml);
        }
        catch(const std::exception &e)
        {
            nstoscope::LogError(std::string("--print-manifest failed: ") + e.what());
            return 2;
        }
    }

    std::vector<nstoscope::GpuInfo> gpus;
    try
    {
        gpus = nvml->Enumerate();
    }
    catch(const std::exception &e)
    {
        nstoscope::LogError(std::string("Failed to enumerate GPUs: ") + e.what());
        return 2;
    }

    if(gpus.empty())
    {
        nstoscope::LogError("No NVIDIA GPUs found");
        return 3;
    }

    {
        std::ostringstream os;
        os << "Discovered " << gpus.size() << " GPU(s):";
        for(const auto &g : gpus)
        {
            os << " [" << g.index << "] " << g.name << " (" << g.uuid << ")";
        }
        nstoscope::LogInfo(os.str());
    }

    std::unique_ptr<nstoscope::SensorRegistry> registry;
    try
    {
        registry = std::make_unique<nstoscope::SensorRegistry>(*nvml, gpus);
    }
    catch(const std::exception &e)
    {
        nstoscope::LogError(std::string("Failed to build sensor registry: ") + e.what());
        return 2;
    }

    if(registry->Entries().empty())
    {
        nstoscope::LogError("Sensor registry is empty after capability probing; nothing to publish");
        return 3;
    }

    {
        std::ostringstream os;
        os << "Sensor registry built: " << registry->Entries().size() << " sensor(s)";
        nstoscope::LogInfo(os.str());
    }

    std::unique_ptr<nstoscope::NstPublisher> publisher;
    try
    {
        publisher = std::make_unique<nstoscope::NstPublisher>(cfg.endpoint, cfg.manifestIntervalMs, cfg.useSnapshot, registry->Entries(), *registry, StopFlag());
    }
    catch(const std::exception &e)
    {
        nstoscope::LogError(std::string("Failed to initialize libnst publisher: ") + e.what());
        return 4;
    }

    // Skip polling and destroy the publisher normally when startup was cancelled.
    if(StopFlag().load())
    {
        nstoscope::LogInfo("Shutdown signal received during publisher initialization");
        return 0;
    }

    nstoscope::PollLoop loop(*registry, *publisher, std::chrono::milliseconds(cfg.pollIntervalMs), std::chrono::milliseconds(cfg.dispatchIntervalMs));
    loop.Start();

    {
        std::ostringstream os;
        os << "Poll loop running: poll=" << cfg.pollIntervalMs << "ms dispatch=" << cfg.dispatchIntervalMs << "ms manifest=" << cfg.manifestIntervalMs
           << "ms mode=" << (cfg.useSnapshot ? "snapshot" : "readings");
        nstoscope::LogInfo(os.str());
    }

    while(!StopFlag().load())
    {
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
    }

    nstoscope::LogInfo("Shutdown signal received, stopping poll loop");
    loop.Stop();
    publisher.reset();
    registry.reset();
    nvml.reset();
    nstoscope::LogInfo("nstoscope exited cleanly");
    return 0;
}
