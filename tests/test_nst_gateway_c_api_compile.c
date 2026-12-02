// SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include "nst_gateway.h"

static void discard_log(void *user_data, char const *message)
{
    (void)user_data;
    (void)message;
}

int main(void)
{
    nst_gateway_t *gateway = NULL;
    if(nst_gateway_create(&gateway) != NST_GATEWAY_STATUS_OK)
        return 1;
#ifdef NST_ENABLE_STATISTICS
    uint64_t counter = 1;
    if(nst_gateway_get_statistics_counter(gateway, NST_STATISTICS_PACKETS_SENT, &counter) != NST_GATEWAY_STATUS_OK || counter != 0
        || nst_gateway_reset_statistics_counter(gateway, NST_STATISTICS_PACKETS_SENT) != NST_GATEWAY_STATUS_OK || nst_gateway_reset_statistics(gateway) != NST_GATEWAY_STATUS_OK)
        return 1;
#endif

    if(nst_gateway_set_output_uri(gateway, "udp://127.0.0.1:9091") != NST_GATEWAY_STATUS_OK)
        return 1;
#ifndef NST_DISABLE_QUIC
    if(nst_gateway_set_quic_tls(gateway, NULL, NULL, NULL, NULL) != NST_GATEWAY_STATUS_INVALID_ARGUMENT)
        return 1;
    if(nst_gateway_set_quic_mode(gateway, NST_GATEWAY_QUIC_MODE_STREAM) != NST_GATEWAY_STATUS_INVALID_ARGUMENT)
        return 1;
    if(nst_gateway_set_output_uri(gateway, "quic://127.0.0.1:9091") != NST_GATEWAY_STATUS_OK)
        return 1;
    if(nst_gateway_set_quic_mode(gateway, NST_GATEWAY_QUIC_MODE_DATAGRAM) != NST_GATEWAY_STATUS_OK)
        return 1;
    if(nst_gateway_set_quic_mode(gateway, NST_GATEWAY_QUIC_MODE_STREAM) != NST_GATEWAY_STATUS_OK)
        return 1;
    if(nst_gateway_set_output_uri(gateway, "udp://127.0.0.1:9091") != NST_GATEWAY_STATUS_OK)
        return 1;
#else
    if(nst_gateway_set_output_uri(gateway, "quic://127.0.0.1:9091") != NST_GATEWAY_STATUS_INVALID_ARGUMENT)
        return 1;
#endif
    if(nst_gateway_add_input(gateway, "127.0.0.1", 9092) != NST_GATEWAY_STATUS_OK)
        return 1;
    if(nst_gateway_set_udp_receive_buffer_size(gateway, 4194304) != NST_GATEWAY_STATUS_OK)
        return 1;
    if(nst_gateway_set_udp_receive_buffer_size(gateway, 0) != NST_GATEWAY_STATUS_OK)
        return 1;
    if(nst_gateway_add_tcp_input(gateway, "tcp://127.0.0.1:9092?listen") != NST_GATEWAY_STATUS_OK)
        return 1;
    if(nst_gateway_add_input_uri(gateway, "tcp://127.0.0.1:9093") != NST_GATEWAY_STATUS_OK)
        return 1;
    uint8_t uuid[16] = { 0 };
    if(nst_gateway_set_system_uuid(gateway, uuid) != NST_GATEWAY_STATUS_OK)
        return 1;
    if(nst_gateway_set_system_uuid(gateway, NULL) != NST_GATEWAY_STATUS_OK)
        return 1;
    if(nst_gateway_set_log_callback(gateway, &discard_log, NULL) != NST_GATEWAY_STATUS_OK)
        return 1;
    if(nst_gateway_dispatch_cached_manifest(gateway) != NST_GATEWAY_STATUS_INVALID_STATE)
        return 1;
    nst_gateway_destroy(gateway);
    return 0;
}
