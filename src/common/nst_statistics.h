// SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#pragma once

#ifdef NST_ENABLE_STATISTICS

#include <stdint.h>

/** Transport-independent, per-instance event totals. Unused counters read zero.
 * Bytes count logical application packets, one container per dispatch or gateway
 * input payload, excluding transport overhead and the TCP container header sent
 * once per connection, before QUIC stream framing adjustments. Accepted sends do not
 * imply delivery. Resets are atomic per counter, not across counters; later
 * completions count after reset even if their submissions preceded it.
 */
typedef enum StatisticsCounter                  // NOSONAR - Public C API must use a C-compatible enum.
{
    NST_STATISTICS_PACKETS_SENT = 0,            /**< Accepted output packets, including manifests. */
    NST_STATISTICS_BYTES_SENT = 1,              /**< Logical bytes in accepted output packets. */
    NST_STATISTICS_SEND_FAILURES = 2,           /**< Rejected output submissions, including unavailable output. */
    NST_STATISTICS_PACKETS_RECEIVED = 3,        /**< Gateway input payloads, each counted as its own container. */
    NST_STATISTICS_BYTES_RECEIVED = 4,          /**< Logical input packet bytes. */
    NST_STATISTICS_PACKETS_FORWARDED = 5,       /**< Input packets accepted by the output, excluding generated manifests. */
    NST_STATISTICS_ASYNC_SEND_FAILURES = 6,     /**< Accepted QUIC sends subsequently canceled or definitively lost. */
    NST_STATISTICS_CONNECTION_ATTEMPTS = 7,     /**< QUIC output attempts, starting with connection creation. */
    NST_STATISTICS_CONNECTIONS_ESTABLISHED = 8, /**< QUIC output TLS connections established, before stream/datagram readiness. */
    NST_STATISTICS_CONNECTION_FAILURES = 9,     /**< Attempts failing before TLS establishment, excluding intentional stop. */
    NST_STATISTICS_CONNECTIONS_CLOSED = 10,     /**< Established QUIC connections closed, including intentional stop. */
    NST_STATISTICS_TOTAL_PAYLOADS = 11,         /**< Payloads delivered to the decoder, including invalid bodies. */
    NST_STATISTICS_INVALID_PAYLOADS = 12,       /**< Delivered payloads rejected by the decoder. */
    NST_STATISTICS_SENSOR_PAYLOADS = 13,        /**< Valid sensor manifest payloads. */
    NST_STATISTICS_TIMESERIES_PAYLOADS = 14,    /**< Valid timeseries, including all aggregate leaves. */
    NST_STATISTICS_AGGREGATE_PAYLOADS = 15,     /**< Valid aggregate wire payloads, excluding nested aggregates. */
    NST_STATISTICS_WINDOW_READING = 16,         /**< Individual window reading entries across all timeseries, including aggregate leaves. */
    NST_STATISTICS_INSTANCE_READING = 17,       /**< Timeseries with instance readings, including aggregate leaves. */
    NST_STATISTICS_SNAPSHOT = 18,               /**< Timeseries with a snapshot vector, including aggregate leaves. */
    NST_STATISTICS_RAW_PAYLOADS = 19,           /**< Payloads with unrecognized IANA/type pairs. */
    NST_STATISTICS_TOTAL_DATAGRAMS = 20,        /**< Received UDP and QUIC datagrams, including malformed ones; one accepted TCP or QUIC stream container header per connection. */
    NST_STATISTICS_INVALID_DATAGRAMS = 21,      /**< UDP and QUIC datagrams rejected for invalid framing. */
    NST_STATISTICS_COUNT = 22                   /**< Sentinel; not a queryable counter. */
} StatisticsCounter;

#endif
