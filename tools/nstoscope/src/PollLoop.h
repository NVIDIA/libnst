// SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include <atomic>
#include <chrono>
#include <cstdint>
#include <thread>
#include "NstPublisher.h"
#include "SensorRegistry.h"

namespace nstoscope
{

// Drives sampling and dispatch on its own thread, with independent cadences:
//
//   * `pollInterval`     -- how often each sensor is sampled and the value is
//                           buffered into the libnst Reading. This is the
//                           collection cadence.
//   * `dispatchInterval` -- how often the buffered readings are flushed to the
//                           network as a time-series datagram. Set this >=
//                           pollInterval to batch multiple samples per packet
//                           (e.g. poll every 50 ms, dispatch every 1000 ms).
//
// On Stop(), the worker thread runs one final SamplePass() + DispatchPass() so
// any pending readings are flushed before the thread joins.
class PollLoop
{
public:
    PollLoop(SensorRegistry &registry, NstPublisher &publisher, std::chrono::milliseconds pollInterval, std::chrono::milliseconds dispatchInterval);

    PollLoop(const PollLoop &) = delete;
    PollLoop &operator=(const PollLoop &) = delete;

    ~PollLoop();

    void Start();

    // Idempotent. Sets the stop flag, joins the thread, and runs one final flush.
    void Stop();

    // Non-blocking: true once Start() was called and the thread is running.
    bool IsRunning() const noexcept
    {
        return mRunning.load(std::memory_order_relaxed);
    }

    // Test seam: run a single sample+publish+dispatch pass synchronously without
    // spawning the worker thread.
    void RunOnce();

    // Test seams: the two halves of RunOnce, exposed so tests can verify the
    // decoupled cadence (multiple samples between dispatches).
    void SamplePass();
    void DispatchPass();

private:
    void Run();

    SensorRegistry &mRegistry;
    NstPublisher &mPublisher;
    std::chrono::milliseconds mPollInterval;
    std::chrono::milliseconds mDispatchInterval;
    std::atomic<bool> mStop{ false };
    std::atomic<bool> mRunning{ false };
    std::thread mThread;
};

} // namespace nstoscope
