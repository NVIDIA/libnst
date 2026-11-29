// SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include "PollLoop.h"
#include <sstream>
#include <stdexcept>
#include <unordered_set>
#include "Error.h"
#include "Logging.h"
#include "NvmlInterface.h"

namespace nstoscope
{

PollLoop::PollLoop(SensorRegistry &registry, NstPublisher &publisher, std::chrono::milliseconds pollInterval, std::chrono::milliseconds dispatchInterval)
    : mRegistry(registry)
    , mPublisher(publisher)
    , mPollInterval(pollInterval)
    , mDispatchInterval(dispatchInterval)
{
}

PollLoop::~PollLoop()
{
    Stop();
}

void PollLoop::Start()
{
    if(mRunning.exchange(true, std::memory_order_acq_rel))
    {
        return;
    }
    mStop.store(false, std::memory_order_relaxed);
    mThread = std::thread(&PollLoop::Run, this);
}

void PollLoop::Stop()
{
    if(!mRunning.exchange(false, std::memory_order_acq_rel))
    {
        return;
    }
    mStop.store(true, std::memory_order_relaxed);
    if(mThread.joinable())
    {
        mThread.join();
    }
}

void PollLoop::SamplePass()
{
    // Track which (sensorId, errorCode) pairs we've logged so a chronically
    // unsupported sensor doesn't spam the log every poll.
    static thread_local std::unordered_set<std::string> warned;

    for(const auto &entry : mRegistry.Entries())
    {
        try
        {
            const float value = mRegistry.Sample(entry);
            mPublisher.Publish(entry, value);
        }
        catch(const NvmlError &e)
        {
            const std::string key = entry.sensorName + ":" + std::to_string(e.Code());
            if(warned.insert(key).second)
            {
                std::ostringstream os;
                os << "Skipping sensor " << entry.sensorName << " due to NVML error: " << e.what();
                LogWarn(os.str());
            }
        }
        catch(const NstoscopeError &e)
        {
            std::ostringstream os;
            os << "Sensor " << entry.sensorName << " failed: " << e.what();
            LogError(os.str());
        }
    }
}

void PollLoop::DispatchPass()
{
    try
    {
        mPublisher.Dispatch();
    }
    catch(const NstoscopeError &e)
    {
        std::ostringstream os;
        os << "Dispatch failed: " << e.what();
        LogError(os.str());
    }
}

void PollLoop::RunOnce()
{
    SamplePass();
    DispatchPass();
}

void PollLoop::Run()
{
    LogInfo("Poll loop started");
    auto nextDispatchAt = std::chrono::steady_clock::now() + mDispatchInterval;
    while(!mStop.load(std::memory_order_relaxed))
    {
        SamplePass();
        if(std::chrono::steady_clock::now() >= nextDispatchAt)
        {
            DispatchPass();
            // Anchor on the wakeup, not on the previous deadline, so we can't
            // accumulate dispatch backlog after a long sample stall.
            nextDispatchAt = std::chrono::steady_clock::now() + mDispatchInterval;
        }
        // Sleep in small slices so shutdown is responsive even on long intervals.
        // Both loop-exit conditions live in the while() test, so the body needs no
        // break: while under the deadline, sleep at most 50ms at a time (a shorter
        // final slice is clamped by the deadline; a non-positive slice yields a
        // no-op sleep_for).
        const auto deadline = std::chrono::steady_clock::now() + mPollInterval;
        while(!mStop.load(std::memory_order_relaxed) && std::chrono::steady_clock::now() < deadline)
        {
            const auto remaining = deadline - std::chrono::steady_clock::now();
            const auto slice = std::min<std::chrono::steady_clock::duration>(remaining, std::chrono::milliseconds(50));
            std::this_thread::sleep_for(slice);
        }
    }
    // Final flush: dispatch telemetry already buffered since the last dispatch.
    // We deliberately do not sample again here, so shutdown does not emit an
    // extra off-cadence datapoint.
    DispatchPass();
    LogInfo("Poll loop stopped");
}

} // namespace nstoscope
