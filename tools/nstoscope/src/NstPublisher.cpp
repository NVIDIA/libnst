// SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include "NstPublisher.h"
#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <sstream>
#include <string>
#include <system_error>
#include "Error.h"
#include "Logging.h"
#include "nst_defs.h"

namespace nstoscope
{

namespace
{

constexpr uint32_t kDeviceSchemaId = 1;
constexpr uint64_t kDeviceId = 1;

}

constexpr auto INITIAL_MANIFEST_TIMEOUT = std::chrono::seconds(5);
constexpr auto INITIAL_MANIFEST_RETRY_INTERVAL = std::chrono::milliseconds(10);


/// Retry ENOTCONN for up to five seconds; return false on shutdown and propagate send failures.
static bool dispatch_initial_manifest(nst::Nst *publisher, const std::atomic<bool> &stopRequested)
{
    if(publisher == nullptr)
        throw NstoscopeError("Cannot dispatch initial manifest: publisher is null");

    const auto deadline = std::chrono::steady_clock::now() + INITIAL_MANIFEST_TIMEOUT;
    std::mutex mutex;
    std::condition_variable retry;
    std::unique_lock lock(mutex);
    // Observe shutdown between attempts without performing signal-unsafe notification.
    while(!stopRequested.load())
    {
        try
        {
            publisher->DispatchManifest();
            return true;
        }
        catch(const std::system_error &error)
        {
            // Shutdown takes precedence over connection failures during initialization.
            if(stopRequested.load())
                return false;
            const auto now = std::chrono::steady_clock::now();
            if(error.code() != std::errc::not_connected || now >= deadline)
                throw;
            // The public API has no readiness event; retry without busy-waiting.
            retry.wait_until(lock, std::min(deadline, now + INITIAL_MANIFEST_RETRY_INTERVAL), [&stopRequested] { return stopRequested.load(); });
            // Prefer clean cancellation when shutdown coincides with the retry deadline.
            if(!stopRequested.load() && std::chrono::steady_clock::now() >= deadline)
                throw;
        }
    }
    return false;
}


NstPublisher::NstPublisher(const std::string &endpoint, uint64_t manifestIntervalMs, bool useSnapshot, const std::vector<SensorEntry> &entries, const SensorRegistry &registry,
    const std::atomic<bool> &stopRequested)
    : mUseSnapshot(useSnapshot)
{
    mNst = nst::Nst::Create();
    if(!mNst)
    {
        throw NstoscopeError("Nst::Create returned null");
    }

    mNst->SetConfig(nst::ConfigKey::ENDPOINT_URL, endpoint);
    mNst->SetConfig(nst::ConfigKey::MANIFEST_INTERVAL_MS, manifestIntervalMs);
    mNst->SetConfig(nst::ConfigKey::MANIFEST_AUTO_SEND, true);
    mNst->SetConfig(nst::ConfigKey::ACTIVE, true);
    mDevice = mNst->AddDevice(nst::IANA_NVIDIA_ID, kDeviceSchemaId, kDeviceId);

    for(const auto &entry : entries)
    {
        mDevice->AddSensor(registry.BuildSensorInfo(entry));
        mKnownSensors.insert(entry.sensorId);
        if(!mUseSnapshot)
        {
            // interval_ms = 0 so libnst timestamps each AddValue; this is robust to
            // poll-rate jitter at the cost of slightly larger packets.
            nst::Reading *r = mDevice->AcquireReading(entry.sensorId, nst::Nst::Precision::FLOAT32, 0);
            if(r == nullptr)
            {
                throw NstoscopeError("AcquireReading returned null for sensor " + entry.sensorName);
            }
            mReadings.emplace(entry.sensorId, r);
        }
    }

    // Leave cleanup to the caller when shutdown cancels the initial manifest.
    if(!dispatch_initial_manifest(mNst.get(), stopRequested))
        return;

    std::ostringstream os;
    os << "NstPublisher initialized: endpoint=" << endpoint << " mode=" << (mUseSnapshot ? "snapshot" : "readings") << " manifest=" << entries.size()
       << " sensor(s) interval_ms=" << manifestIntervalMs;
    LogInfo(os.str());
}

NstPublisher::~NstPublisher()
{
    if(mNst)
    {
        // Readings are owned by the device; release them before the NstPtr
        // tears the device down.
        for(const auto &[id, reading] : mReadings)
        {
            (void)id;
            mDevice->ReleaseReading(reading);
        }
        mReadings.clear();
        mNst.reset();
    }
}

void NstPublisher::Publish(const SensorEntry &entry, float value)
{
    if(mUseSnapshot)
    {
        if(mKnownSensors.find(entry.sensorId) == mKnownSensors.end())
        {
            throw NstoscopeError("NstPublisher::Publish: unknown sensor id " + entry.sensorName);
        }
        mPendingSnapshotValues[entry.sensorId] = value;
        return;
    }

    auto it = mReadings.find(entry.sensorId);
    if(it == mReadings.end())
    {
        throw NstoscopeError("NstPublisher::Publish: unknown sensor id " + entry.sensorName);
    }
    it->second->AddValue(value);
}

void NstPublisher::Dispatch()
{
    if(mUseSnapshot)
    {
        nst::Snapshot *snapshot = mDevice->AcquireSnapshot();
        if(snapshot == nullptr)
        {
            throw NstoscopeError("AcquireSnapshot returned null");
        }

        for(const auto &[sensorId, value] : mPendingSnapshotValues)
        {
            snapshot->AddValue(sensorId, value);
        }

        mNst->Dispatch();
        mDevice->ReleaseSnapshot(snapshot);
        return;
    }

    mNst->Dispatch();
}

} // namespace nstoscope
