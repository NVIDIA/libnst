// SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include "nst_statistics.h"

#ifdef NST_ENABLE_STATISTICS
#include <array>
#include <atomic>
#include <cstddef>

namespace nst
{
class Statistics
{
public:
    static bool Valid(StatisticsCounter counter)
    {
        return static_cast<size_t>(counter) < static_cast<size_t>(NST_STATISTICS_COUNT);
    }

    void Add(StatisticsCounter counter, uint64_t value = 1)
    {
        _counters[static_cast<size_t>(counter)].fetch_add(value, std::memory_order_relaxed);
    }

    uint64_t Get(StatisticsCounter counter) const
    {
        return _counters[static_cast<size_t>(counter)].load(std::memory_order_relaxed);
    }

    void Reset(StatisticsCounter counter)
    {
        _counters[static_cast<size_t>(counter)].exchange(0, std::memory_order_relaxed);
    }

    void Reset()
    {
        for(auto &counter : _counters)
            counter.exchange(0, std::memory_order_relaxed);
    }

    void RecordSend(bool accepted, uint64_t size)
    {
        if(accepted)
        {
            Add(NST_STATISTICS_PACKETS_SENT);
            Add(NST_STATISTICS_BYTES_SENT, size);
        }
        else
            Add(NST_STATISTICS_SEND_FAILURES);
    }

    class SendAttempt
    {
    public:
        SendAttempt(Statistics *statistics, uint64_t size)
            : _statistics(statistics)
            , _size(size)
        {
        }

        ~SendAttempt()
        {
            if(_statistics != nullptr)
                _statistics->RecordSend(_accepted, _size);
        }

        SendAttempt(const SendAttempt &) = delete;
        SendAttempt &operator=(const SendAttempt &) = delete;

        void SetAccepted(bool accepted)
        {
            _accepted = accepted;
        }

    private:
        Statistics *_statistics;
        uint64_t _size;
        bool _accepted = false;
    };

private:
    std::array<std::atomic<uint64_t>, static_cast<size_t>(NST_STATISTICS_COUNT)> _counters{};
};
} // namespace nst
#endif
