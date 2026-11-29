// SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include <condition_variable>
#include <mutex>
#include "tcp_peer.h"

namespace nst::test
{

class CallbackGate
{
public:
    void Block()
    {
        std::unique_lock lock(_mutex);
        _entered = true;
        _condition.notify_all();
        _condition.wait(lock, [this] { return _released; });
    }

    bool WaitEntered()
    {
        std::unique_lock lock(_mutex);
        return _condition.wait_for(lock, EVENT_TIMEOUT, [this] { return _entered; });
    }

    void Release()
    {
        std::scoped_lock lock(_mutex);
        _released = true;
        _condition.notify_all();
    }

private:
    std::mutex _mutex;
    std::condition_variable _condition;
    bool _entered = false;
    bool _released = false;
};

// Declare after transports and futures so failed assertions unblock them before destruction.
class CallbackRelease
{
public:
    explicit CallbackRelease(CallbackGate &gate)
        : _gate(gate)
    {
    }

    ~CallbackRelease()
    {
        _gate.Release();
    }

    CallbackRelease(const CallbackRelease &) = delete;
    CallbackRelease &operator=(const CallbackRelease &) = delete;

private:
    CallbackGate &_gate;
};

}
