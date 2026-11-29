// SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <exception>
#include <functional>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>
#include "network_transport.h"

namespace nst::test
{

using TcpConnectionId = uint64_t;
using Bytes = std::vector<uint8_t>;

struct ReceivedPayload
{
    TcpConnectionId connection = 0;
    uint32_t iana_id = 0;
    uint32_t payload_type_id = 0;
    Bytes data;
};

constexpr auto EVENT_TIMEOUT = std::chrono::seconds(5);

// Records transport callbacks so tests can wait for them without fixed sleeps.
class TcpPeer
{
public:
    NetworkHandlers Handlers()
    {
        NetworkHandlers handlers;
        handlers.receive = [this](const NetworkPeer &peer, uint32_t iana_id, uint32_t payload_type_id, const uint8_t *data, uint16_t size)
        {
            std::scoped_lock lock(_mutex);
            _payloads.push_back(ReceivedPayload{ peer.connection, iana_id, payload_type_id, Bytes(data, data + size) });
            _condition.notify_all();
        };
        handlers.connection = [this](const NetworkPeer &peer, bool connected)
        {
            std::scoped_lock lock(_mutex);
            if(connected)
                _connected.push_back(peer.connection);
            else
                _disconnected.push_back(peer.connection);
            _condition.notify_all();
        };
        handlers.failure = [this](std::exception_ptr)
        {
            std::scoped_lock lock(_mutex);
            _failed = true;
            _condition.notify_all();
        };
        handlers.log = [this](const std::string &message)
        {
            std::scoped_lock lock(_mutex);
            _log.push_back(message);
            _condition.notify_all();
        };
        return handlers;
    }

    // The predicate runs with the lock held, so it must read members directly.
    bool WaitFor(const std::function<bool()> &predicate)
    {
        std::unique_lock lock(_mutex);
        return _condition.wait_for(lock, EVENT_TIMEOUT, predicate);
    }

    bool WaitConnected(size_t count)
    {
        return WaitFor([this, count] { return _connected.size() >= count; });
    }

    bool WaitDisconnected(size_t count)
    {
        return WaitFor([this, count] { return _disconnected.size() >= count; });
    }

    std::optional<ReceivedPayload> WaitPayload(size_t index)
    {
        if(!WaitFor([this, index] { return _payloads.size() > index; }))
            return std::nullopt;
        std::scoped_lock lock(_mutex);
        return _payloads[index];
    }

    TcpConnectionId Connected(size_t index)
    {
        std::scoped_lock lock(_mutex);
        return _connected.at(index);
    }

    size_t PayloadCount()
    {
        std::scoped_lock lock(_mutex);
        return _payloads.size();
    }

    size_t ConnectedCount()
    {
        std::scoped_lock lock(_mutex);
        return _connected.size();
    }

    size_t LogSize()
    {
        std::scoped_lock lock(_mutex);
        return _log.size();
    }

    // Returns the first log line at or after `from` that contains `text`.
    std::optional<std::string> WaitForLog(std::string_view text, size_t from = 0)
    {
        std::optional<std::string> found;
        WaitFor(
            [&]
            {
                for(size_t index = from; index < _log.size() && !found; ++index)
                {
                    if(_log[index].find(text) != std::string::npos)
                        found = _log[index];
                }
                return found.has_value();
            });
        return found;
    }

    bool Failed()
    {
        std::scoped_lock lock(_mutex);
        return _failed;
    }

private:
    std::mutex _mutex;
    std::condition_variable _condition;
    std::vector<ReceivedPayload> _payloads;
    std::vector<TcpConnectionId> _connected;
    std::vector<TcpConnectionId> _disconnected;
    std::vector<std::string> _log;
    bool _failed = false;
};

}
