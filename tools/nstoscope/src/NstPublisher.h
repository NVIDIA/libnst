// SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include <atomic>
#include <cstdint>
#include <nst_api.h>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>
#include "SensorRegistry.h"

namespace nstoscope
{

// Owns a libnst Nst instance. Constructor configures the endpoint, registers
// manifest entries, and sends the initial manifest before polling starts,
// retrying ENOTCONN for up to five seconds while TCP connects and handshakes.
// A shutdown request cancels the initial send; callers must skip polling afterwards.
// Libnst's auto-send thread handles periodic resends afterwards.
//
// In the default (reading) mode, each sensor gets an AcquireReading buffer and
// Publish() appends time-series samples that Dispatch() flushes as instance
// readings. With useSnapshot=true, Publish() caches the latest value per sensor
// and Dispatch() acquires a Snapshot, populates it with all cached values, and
// sends one timestamp-major payload instead of instance readings.
//
// Publish/Dispatch are virtual purely so tests can substitute a fake publisher
// without spinning up libnst -- there is no production polymorphism today.
class NstPublisher
{
public:
    NstPublisher(const std::string &endpoint, uint64_t manifestIntervalMs, bool useSnapshot, const std::vector<SensorEntry> &entries, const SensorRegistry &registry,
        const std::atomic<bool> &stopRequested);
    virtual ~NstPublisher();

    NstPublisher(const NstPublisher &) = delete;
    NstPublisher &operator=(const NstPublisher &) = delete;

    // Pushes a value for the named sensor. In reading mode this appends to the
    // sensor's Reading buffer; in snapshot mode it overwrites the cached value.
    // Cheap; does not send.
    virtual void Publish(const SensorEntry &entry, float value);

    // Flushes accumulated telemetry through the configured UDP or TCP endpoint.
    virtual void Dispatch();

protected:
    // Test-only constructor: skips libnst setup so subclasses can override
    // Publish/Dispatch.
    struct TestSeam
    {
    };
    explicit NstPublisher(TestSeam) {}

private:
    // Adapted from upstream (which used the C++ free functions nst_create/nst_destroy)
    // to libnst's in-tree factory: Nst::Create() returns a self-owning NstPtr.
    nst::NstPtr mNst{ nullptr, nullptr };
    nst::Device *mDevice = nullptr;
    bool mUseSnapshot = false;
    std::unordered_map<uint16_t, nst::Reading *> mReadings;
    std::unordered_map<uint16_t, float> mPendingSnapshotValues;
    // Sensor IDs from the manifest; used to reject unknown IDs in snapshot mode
    // (reading mode validates via mReadings).
    std::unordered_set<uint16_t> mKnownSensors;
};

} // namespace nstoscope
