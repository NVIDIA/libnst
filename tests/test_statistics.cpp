// SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include <type_traits>
#include "nst_api.h"
#include "nst_c.h"
#include "nst_gateway.h"

namespace
{
template<typename T, typename = void>
struct HasStatistics : std::false_type
{
};

template<typename T>
struct HasStatistics<T, std::void_t<decltype(&T::ResetStatistics)>> : std::true_type
{
};

#ifdef NST_ENABLE_STATISTICS
static_assert(HasStatistics<nst::Nst>::value);
#else
static_assert(!HasStatistics<nst::Nst>::value);
#endif
}

#ifdef NST_ENABLE_STATISTICS
#include <catch2/catch_test_macros.hpp>
#include <memory>
#include <stdexcept>
#include <thread>
#include <vector>
#include "statistics.h"

TEST_CASE("Statistics - instance totals are atomic and independently resettable", "[statistics]")
{
    nst::Statistics statistics;
    nst::Statistics other;
    for(int key = 0; key < NST_STATISTICS_COUNT; ++key)
        CHECK(statistics.Get(static_cast<StatisticsCounter>(key)) == 0);
    CHECK_FALSE(nst::Statistics::Valid(static_cast<StatisticsCounter>(NST_STATISTICS_COUNT + 1)));
    CHECK_FALSE(nst::Statistics::Valid(NST_STATISTICS_COUNT));

    std::vector<std::thread> workers;
    for(int index = 0; index < 4; ++index)
        workers.emplace_back(
            [&statistics]
            {
                for(int packet = 0; packet < 10000; ++packet)
                    statistics.RecordSend(true, 7);
            });
    for(auto &worker : workers)
        worker.join();
    CHECK(statistics.Get(NST_STATISTICS_PACKETS_SENT) == 40000);
    CHECK(statistics.Get(NST_STATISTICS_BYTES_SENT) == 280000);
    CHECK(other.Get(NST_STATISTICS_PACKETS_SENT) == 0);
    statistics.Reset(NST_STATISTICS_PACKETS_SENT);
    CHECK(statistics.Get(NST_STATISTICS_PACKETS_SENT) == 0);
    CHECK(statistics.Get(NST_STATISTICS_BYTES_SENT) == 280000);
    statistics.Reset();
    CHECK(statistics.Get(NST_STATISTICS_BYTES_SENT) == 0);

    std::thread producer(
        [&statistics]
        {
            for(int packet = 0; packet < 10000; ++packet)
                statistics.RecordSend(true, 7);
        });
    for(int index = 0; index < 1000; ++index)
    {
        statistics.Reset(NST_STATISTICS_PACKETS_SENT);
        statistics.Reset();
        CHECK(statistics.Get(NST_STATISTICS_PACKETS_SENT) <= 10000);
    }
    producer.join();
    statistics.Reset();
    CHECK(statistics.Get(NST_STATISTICS_PACKETS_SENT) == 0);
}

TEST_CASE("Statistics - C and C++ APIs validate keys and handles", "[statistics][c-api]")
{
    auto cpp = nst::Nst::Create();
    CHECK(cpp->GetStatisticsCounter(NST_STATISTICS_PACKETS_RECEIVED) == 0);
    CHECK_THROWS_AS(cpp->GetStatisticsCounter(NST_STATISTICS_COUNT), std::runtime_error);
    CHECK_THROWS_AS(cpp->ResetStatisticsCounter(static_cast<StatisticsCounter>(NST_STATISTICS_COUNT + 1)), std::runtime_error);
    cpp->ResetStatistics();

    nst_t *raw = nullptr;
    REQUIRE(nst_create(&raw) == NST_STATUS_OK);
    std::unique_ptr<nst_t, decltype(&nst_destroy)> client(raw, &nst_destroy);
    nst_gateway_t *raw_gateway = nullptr;
    REQUIRE(nst_gateway_create(&raw_gateway) == NST_GATEWAY_STATUS_OK);
    std::unique_ptr<nst_gateway_t, decltype(&nst_gateway_destroy)> gateway(raw_gateway, &nst_gateway_destroy);
    uint64_t value = 123;
    for(int key = 0; key < NST_STATISTICS_COUNT; ++key)
    {
        auto counter = static_cast<StatisticsCounter>(key);
        CHECK(nst_get_statistics_counter(client.get(), counter, &value) == NST_STATUS_OK);
        CHECK(value == 0);
        CHECK(nst_reset_statistics_counter(client.get(), counter) == NST_STATUS_OK);
        CHECK(nst_gateway_get_statistics_counter(gateway.get(), counter, &value) == NST_GATEWAY_STATUS_OK);
        CHECK(value == 0);
        CHECK(nst_gateway_reset_statistics_counter(gateway.get(), counter) == NST_GATEWAY_STATUS_OK);
    }
    CHECK(nst_get_statistics_counter(nullptr, NST_STATISTICS_PACKETS_SENT, &value) == NST_STATUS_INVALID_ARGUMENT);
    CHECK(nst_get_statistics_counter(client.get(), NST_STATISTICS_PACKETS_SENT, nullptr) == NST_STATUS_INVALID_ARGUMENT);
    CHECK(nst_get_statistics_counter(client.get(), NST_STATISTICS_COUNT, &value) == NST_STATUS_INVALID_ARGUMENT);
    CHECK(nst_reset_statistics_counter(client.get(), NST_STATISTICS_COUNT) == NST_STATUS_INVALID_ARGUMENT);
    CHECK(nst_reset_statistics_counter(nullptr, NST_STATISTICS_PACKETS_SENT) == NST_STATUS_INVALID_ARGUMENT);
    CHECK(nst_reset_statistics(nullptr) == NST_STATUS_INVALID_ARGUMENT);
    CHECK(nst_reset_statistics(client.get()) == NST_STATUS_OK);
    CHECK(nst_gateway_get_statistics_counter(nullptr, NST_STATISTICS_PACKETS_SENT, &value) == NST_GATEWAY_STATUS_INVALID_ARGUMENT);
    CHECK(nst_gateway_get_statistics_counter(gateway.get(), NST_STATISTICS_PACKETS_SENT, nullptr) == NST_GATEWAY_STATUS_INVALID_ARGUMENT);
    CHECK(nst_gateway_get_statistics_counter(gateway.get(), NST_STATISTICS_COUNT, &value) == NST_GATEWAY_STATUS_INVALID_ARGUMENT);
    CHECK(nst_gateway_reset_statistics_counter(gateway.get(), NST_STATISTICS_COUNT) == NST_GATEWAY_STATUS_INVALID_ARGUMENT);
    CHECK(nst_gateway_reset_statistics_counter(nullptr, NST_STATISTICS_PACKETS_SENT) == NST_GATEWAY_STATUS_INVALID_ARGUMENT);
    CHECK(nst_gateway_reset_statistics(nullptr) == NST_GATEWAY_STATUS_INVALID_ARGUMENT);
    CHECK(nst_gateway_reset_statistics(gateway.get()) == NST_GATEWAY_STATUS_OK);
}
#endif
