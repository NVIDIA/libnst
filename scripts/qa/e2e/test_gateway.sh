#!/usr/bin/env bash
# SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES. All rights reserved.
# SPDX-License-Identifier: Apache-2.0

# The gateway executable forwards nstigator traffic from a UDP and a TCP input
# to nstener over UDP, payload by payload and byte for byte.

set -euo pipefail
SCRIPT_DIR=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
# shellcheck source=/dev/null
source "${SCRIPT_DIR}/common.sh"

e2e_init gateway
require_tool "${GATEWAY}"

start_bg gateway 120 "${GATEWAY}" --debug --output "udp://127.0.0.1:${NSTIGATOR_PORT}" \
  --input "127.0.0.1:${NST_GATEWAY_UDP_PORT}" \
  --tcp-input "tcp://127.0.0.1:${NST_GATEWAY_TCP_PORT}?listen"
gatewayPid=${LAST_PID}
wait_for_message gateway "TCP input 127.0.0.1:${NST_GATEWAY_TCP_PORT} bound" "${gatewayPid}"

# Each case gets a fresh receiver so its summary counts only that case.
correctness_haystack
for transport in udp tcp; do
  port=${NST_GATEWAY_UDP_PORT}
  [[ "${transport}" == tcp ]] && port=${NST_GATEWAY_TCP_PORT}
  start_nstener_bg receiver --host 127.0.0.1 --port "${NSTIGATOR_PORT}"
  receiverPid=${LAST_PID}
  start_bg sender 15 "${NSTIGATOR}" correctness --transport "${transport}" --host 127.0.0.1 --port "${port}"
  wait_bg "${LAST_PID}" 0
  # One manifest, five timeseries, one window dispatch, and two raw payloads.
  expected=$(($(counter_of sender nstigator_correctness_manifest_datagrams) + $(counter_of sender nstigator_correctness_timeseries_dispatches) \
    + $(counter_of sender nstigator_correctness_window_dispatches) + $(counter_of sender nstigator_correctness_raw_payloads_in_last_dispatch)))
  wait_for_message receiver "iana_id=12345 payload_type_id=2" "${receiverPid}"
  drain_and_stop "${receiverPid}"
  expect_lines receiver "${CORRECTNESS_HAYSTACK[@]}"
  expect_summary receiver "total payloads" "${expected}"
  # The gateway sends every payload in its own container.
  expect_summary receiver "total datagrams" "${expected}"
  expect_summary receiver "raw payloads" 2
  expect_summary receiver "invalid datagrams" 0
  expect_summary receiver "invalid payloads" 0
  pass "PASS: gateway forwards the correctness fixture from its ${transport} input unchanged"
done

# Concurrent senders on both inputs are multiplexed onto the one output.
count=200
start_nstener_bg receiver --host 127.0.0.1 --port "${NSTIGATOR_PORT}" --summary --print-timestamps
receiverPid=${LAST_PID}
start_bg udp_sender 15 "${NSTIGATOR}" burst --transport udp --host 127.0.0.1 --port "${NST_GATEWAY_UDP_PORT}" --count "${count}" --rate 2000
udpSenderPid=${LAST_PID}
start_bg tcp_sender 15 "${NSTIGATOR}" burst --transport tcp --host 127.0.0.1 --port "${NST_GATEWAY_TCP_PORT}" --count "${count}" --rate 2000
wait_bg "${LAST_PID}" 0
wait_bg "${udpSenderPid}" 0
for ((attempt = 0; attempt < 40; ++attempt)); do
  (($(count_lines receiver "latency_recv seq=$((count - 1)) ") >= 2)) && break
  sleep 0.05
done
drain_and_stop "${receiverPid}"
expect_summary receiver "sensor payloads" 2
expect_summary receiver "timeseries payloads" $((2 * count))
expect_summary receiver "invalid datagrams" 0
expect_summary receiver "invalid payloads" 0
pass "PASS: gateway multiplexes concurrent UDP and TCP senders"

stop_bg "${gatewayPid}"
pass "PASS: gateway stops cleanly on SIGINT"
