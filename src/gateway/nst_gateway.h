// SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include <stddef.h>
#include <stdint.h>
#ifdef NST_ENABLE_STATISTICS
#include "nst_statistics.h"
#endif

#if defined(NST_GATEWAY_BUILD_SHARED)
#define NST_GATEWAY_API __attribute__((visibility("default")))
#else
#define NST_GATEWAY_API
#endif

#ifdef __cplusplus
extern "C"
{
#endif

    /** Opaque handle for one configured gateway service. */
    typedef struct nst_gateway_context nst_gateway_t;

    /** Status codes returned by the libnst_gateway C API. */
    typedef enum nst_gateway_status              // NOSONAR - Public C API must use a C-compatible enum.
    {
        NST_GATEWAY_STATUS_OK = 0,               /**< Operation completed successfully */
        NST_GATEWAY_STATUS_INVALID_ARGUMENT = 1, /**< A handle, pointer, endpoint, or setting argument is invalid */
        NST_GATEWAY_STATUS_INVALID_STATE = 2,    /**< The operation is not valid in the handle's current lifecycle state */
        NST_GATEWAY_STATUS_BUFFER_TOO_SMALL = 3, /**< Caller-provided output buffer is absent or too small */
        NST_GATEWAY_STATUS_OUT_OF_MEMORY = 4,    /**< Memory allocation failed */
        NST_GATEWAY_STATUS_RUNTIME_ERROR = 5,    /**< Socket, worker, or other runtime operation failed */
        NST_GATEWAY_STATUS_UNKNOWN_ERROR = 6     /**< A non-standard exception or unknown failure occurred */
    } nst_gateway_status_t;

#ifndef NST_DISABLE_QUIC
    /** QUIC output mode. Stream is the default. */
    typedef enum nst_gateway_quic_mode     // NOSONAR - Public C API must use a C-compatible enum.
    {
        NST_GATEWAY_QUIC_MODE_STREAM = 0,  /**< One persistent bidirectional NST stream */
        NST_GATEWAY_QUIC_MODE_DATAGRAM = 1 /**< One complete container per unreliable datagram */
    } nst_gateway_quic_mode_t;
#endif

    /**
     * Receives serialized diagnostic messages from gateway setup and workers.
     * The message is valid only until the callback returns. The callback may
     * not call API functions on the same gateway handle.
     */
    typedef void (*nst_gateway_log_callback_t)(void *user_data, char const *message);

    /** Return a static description for a nst_gateway_status_t value. */
    NST_GATEWAY_API char const *nst_gateway_status_string(nst_gateway_status_t status);

    /** Create an empty, configurable gateway handle. */
    NST_GATEWAY_API nst_gateway_status_t nst_gateway_create(nst_gateway_t **out_gateway);

    /**
     * Destroy a handle, requesting stop and joining workers when necessary.
     * Destruction waits for in-flight API calls; callers must not begin new
     * calls after destruction starts.
     */
    NST_GATEWAY_API void nst_gateway_destroy(nst_gateway_t *gateway);

    /**
     * Configure the single downstream URI: udp://host:port, or quic:// when
     * libnst_gateway is built with QUIC (NST_DISABLE_QUIC is not defined).
     * A UDP output sends to its host and takes no query options. A QUIC output
     * takes the libnst quic:// query: quic://host:port connects to a remote
     * and quic://[host]:port?listen accepts remotes (an empty host means all
     * interfaces). mode=stream|datagram and the percent-encoded TLS keys ca,
     * cert, key, and server_name replace the settings of
     * nst_gateway_set_quic_mode and nst_gateway_set_quic_tls; settings the
     * URI omits keep their values, and a later call to either setter overrides
     * the URI. A listening output needs cert and key. Its newest ready remote
     * is the upstream; when it leaves, the previous remote still connected
     * takes over. Actuation requests from other remotes are ignored.
     */
    NST_GATEWAY_API nst_gateway_status_t nst_gateway_set_output_uri(nst_gateway_t *gateway, char const *uri);

#ifndef NST_DISABLE_QUIC
    /**
     * Select QUIC stream (default) or datagram output before start. The output
     * URI must already use quic://. The selection survives output URI changes
     * and has no effect on UDP output. There is no automatic mode fallback.
     * Stream mode appends payload records to one persistent bidirectional
     * stream per connection, dropping malformed or empty containers. Datagram
     * mode forwards each complete input unchanged after optional aggregation.
     */
    NST_GATEWAY_API nst_gateway_status_t nst_gateway_set_quic_mode(nst_gateway_t *gateway, nst_gateway_quic_mode_t mode);
#endif

    /**
     * Enable type 3 aggregation for all inputs with a system UUID. A non-NULL
     * uuid must point to 16 readable bytes, which are copied exactly into the
     * payload's system_id. Callers perform any UUID string conversion.
     * Every byte value is accepted, including an all-zero UUID. NULL disables
     * aggregation, which is disabled by default. Configure before start.
     */
    NST_GATEWAY_API nst_gateway_status_t nst_gateway_set_system_uuid(nst_gateway_t *gateway, uint8_t const *uuid);

#ifndef NST_DISABLE_QUIC
    /**
     * Configure QUIC trust, the local certificate, and an optional
     * SNI/certificate-name override. NULL and empty strings select defaults.
     * A connecting output validates the server against a nonempty ca_path,
     * which replaces the system trust roots, and presents the certificate as
     * its client certificate. A listening output requires the certificate as
     * its server certificate, requires remotes to present a client certificate
     * chained to a nonempty ca_path, and ignores server_name.
     * Passing defaults for every argument clears custom TLS configuration.
     * The output URI must already be configured with the quic:// scheme.
     */
    NST_GATEWAY_API nst_gateway_status_t nst_gateway_set_quic_tls(nst_gateway_t *gateway, char const *ca_path, char const *client_certificate_path, char const *client_key_path,
        char const *server_name);
#endif

    /**
     * Add an upstream UDP bind endpoint. An empty host binds wildcard addresses.
     * Equivalent to nst_gateway_add_input_uri with udp://host:port?listen.
     */
    NST_GATEWAY_API nst_gateway_status_t nst_gateway_add_input(nst_gateway_t *gateway, char const *host, uint16_t port);

    /**
     * Request a receive buffer in bytes for every UDP input socket before start.
     * Zero clears the request and keeps the system default. Nonzero values must
     * not exceed INT_MAX / 2. TCP inputs and output sockets are unaffected.
     * Linux reports twice the accepted SO_RCVBUF request for bookkeeping.
     * Start fails if setting or querying the buffer fails, or if the reported
     * value is less than twice the request (for example, due to rmem_max).
     */
    NST_GATEWAY_API nst_gateway_status_t nst_gateway_set_udp_receive_buffer_size(nst_gateway_t *gateway, uint32_t bytes);

    /**
     * Add an upstream input from a libnst transport URI, so switching protocol
     * or role changes only the URI:
     * - "udp://[host]:port?listen" binds every resolved address (an empty host
     *   binds wildcard addresses). The listen flag is required. The optional
     *   receive_buffer_size key overrides nst_gateway_set_udp_receive_buffer_size
     *   for this input.
     * - "tcp://[host]:port?listen" accepts peers (an empty host binds all
     *   interfaces, IPv4 and IPv6); "tcp://host:port" connects to one peer, such
     *   as a libnst instance listening for its telemetry or actuation channel,
     *   and reconnects with backoff whenever the connection drops.
     * Each TCP connection carries one NST container per direction: both ends
     * send a container header first, then the peer sends payload records. Each
     * payload is forwarded as its own container; payloads too large for one
     * datagram are dropped. Optional TCP query keys, joined with '&':
     * handshake_timeout_ms (default 5000), nodelay=0|1, keepalive=0|1,
     * keepalive_idle_s, keepalive_interval_s, keepalive_count, user_timeout_ms,
     * and send_timeout_ms; listen only: max_clients (default 256) and
     * when_full=reject|replace_oldest (default reject); connect only:
     * connect_timeout_ms, reconnect_min_ms, and reconnect_max_ms.
     * Unknown, duplicate, or role-mismatched keys are rejected.
     */
    NST_GATEWAY_API nst_gateway_status_t nst_gateway_add_input_uri(nst_gateway_t *gateway, char const *uri);

    /** Add an upstream TCP input; nst_gateway_add_input_uri restricted to the tcp:// scheme. */
    NST_GATEWAY_API nst_gateway_status_t nst_gateway_add_tcp_input(nst_gateway_t *gateway, char const *uri);

    /** Set or clear the serialized diagnostic callback. */
    NST_GATEWAY_API nst_gateway_status_t nst_gateway_set_log_callback(nst_gateway_t *gateway, nst_gateway_log_callback_t callback, void *user_data);

    /** Resolve endpoints, bind sockets, and start one worker per bound UDP socket and per TCP input.
     * Concurrent destruction cancels startup with INVALID_STATE.
     */
    NST_GATEWAY_API nst_gateway_status_t nst_gateway_start(nst_gateway_t *gateway);

    /** Request shutdown without waiting for workers. Idempotent after start. */
    NST_GATEWAY_API nst_gateway_status_t nst_gateway_stop(nst_gateway_t *gateway);

    /** Join all workers and return their cached terminal result. */
    NST_GATEWAY_API nst_gateway_status_t nst_gateway_wait(nst_gateway_t *gateway);

    /** Send the currently cached sensor manifest through the configured output.
     * Valid only while running. The cache remains unchanged. An empty cache
     * sends nothing. A failure can occur after earlier batches were accepted.
     * A QUIC output also sends it by itself each time its connection becomes ready.
     */
    NST_GATEWAY_API nst_gateway_status_t nst_gateway_dispatch_cached_manifest(nst_gateway_t *gateway);

    /**
     * Copy the handle's latest detailed error. out_required_size receives the
     * byte count including the null terminator. Passing NULL or an undersized
     * buffer returns NST_GATEWAY_STATUS_BUFFER_TOO_SMALL.
     */
    NST_GATEWAY_API nst_gateway_status_t nst_gateway_get_last_error(nst_gateway_t const *gateway, char *buffer, size_t buffer_size, size_t *out_required_size);

#ifdef NST_ENABLE_STATISTICS
    /** Read a total before start, during operation, or after stop. Invalid keys or
     * NULL arguments return INVALID_ARGUMENT. A valid unused counter reads zero. */
    NST_GATEWAY_API nst_gateway_status_t nst_gateway_get_statistics_counter(nst_gateway_t const *gateway, StatisticsCounter counter, uint64_t *out_value);
    /** Atomically reset one total; invalid keys/handles return INVALID_ARGUMENT. */
    NST_GATEWAY_API nst_gateway_status_t nst_gateway_reset_statistics_counter(nst_gateway_t *gateway, StatisticsCounter counter);
    /** Reset all totals independently; concurrent events may fall on either side
     * of each counter's reset. Does not change buffered data or connections. */
    NST_GATEWAY_API nst_gateway_status_t nst_gateway_reset_statistics(nst_gateway_t *gateway);
#endif

#ifdef __cplusplus
}
#endif
