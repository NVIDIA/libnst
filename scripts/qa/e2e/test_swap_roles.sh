#!/usr/bin/env bash
# SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES. All rights reserved.
# SPDX-License-Identifier: Apache-2.0

# Reversed connection roles: libnst listening on tcp://...?listen for a
# connecting receiver, and a gateway whose TCP input connects to that libnst
# while its QUIC output listens for the collector. Startup order must not matter.

set -euo pipefail
SCRIPT_DIR=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
# shellcheck source=/dev/null
source "${SCRIPT_DIR}/common.sh"

e2e_init swap_roles

start_listening_sender() {
  start_bg sender 20 "${NSTIGATOR}" "$@" --transport tcp --listen --host 127.0.0.1
  senderPid=${LAST_PID}
  return 0
}

# libnst listens and nstener connects, in both startup orders.
for order in sender-first receiver-first; do
  receiverArgs=(--connect --transport tcp --host 127.0.0.1 --port "${NST_GATEWAY_TCP_PORT}" --summary --print-timestamps)
  if [[ "${order}" == sender-first ]]; then
    start_listening_sender burst --count 5 --port "${NST_GATEWAY_TCP_PORT}"
    sleep 0.2
    start_nstener_bg receiver "${receiverArgs[@]}"
    receiverPid=${LAST_PID}
  else
    start_nstener_bg receiver "${receiverArgs[@]}"
    receiverPid=${LAST_PID}
    start_listening_sender burst --count 5 --port "${NST_GATEWAY_TCP_PORT}"
  fi
  wait_bg "${senderPid}" 0
  wait_for_message receiver "latency_recv seq=4 " "${receiverPid}"
  drain_and_stop "${receiverPid}"
  expect_summary receiver "total payloads" 6
  expect_summary receiver "sensor payloads" 1
  expect_summary receiver "timeseries payloads" 5
  expect_summary receiver "invalid payloads" 0
  pass "PASS: libnst listens on TCP for a connecting receiver (${order})"
done

if ! have_quic; then
  skip "the gateway's listening output is QUIC; QUIC is not built"
  exit 0
fi
CERTS="${E2E_DIR}/certs"
if ! make_test_certs "${CERTS}"; then
  skip "openssl is required to create QUIC test certificates"
  exit 0
fi
require_tool "${GATEWAY}"

start_gateway() {
  start_bg gateway 40 "${GATEWAY}" --debug \
    --output "quic://127.0.0.1:${NST_QUIC_PORT}?listen&cert=$(percent_encode "${CERTS}/server.pem")&key=$(percent_encode "${CERTS}/server.key")" \
    --input "tcp://127.0.0.1:${NST_GATEWAY_TCP_PORT}"
  gatewayPid=${LAST_PID}
  return 0
}

start_collector() {
  start_nstener_bg collector --connect --transport quic --quic-mode stream --ca "${CERTS}/ca.pem" --server-name localhost \
    --host 127.0.0.1 --port "${NST_QUIC_PORT}" --summary --print-timestamps
  collectorPid=${LAST_PID}
  return 0
}

# Every connection reversed: the gateway connects to libnst and the collector connects to the gateway.
for order in publisher-first collector-first; do
  if [[ "${order}" == publisher-first ]]; then
    start_listening_sender soak --seconds 5 --rate 10 --port "${NST_GATEWAY_TCP_PORT}"
    start_gateway
    start_collector
  else
    start_collector
    start_gateway
    start_listening_sender soak --seconds 5 --rate 10 --port "${NST_GATEWAY_TCP_PORT}"
  fi
  wait_for_message gateway "is ready with" "${gatewayPid}" 10
  wait_for_message collector "latency_recv seq=" "${collectorPid}" 10
  wait_bg "${senderPid}" 0
  dispatches=$(counter_of sender nstigator_payload_dispatches)
  wait_for_message collector "latency_recv seq=$((dispatches - 1)) " "${collectorPid}" 5
  drain_and_stop "${collectorPid}"
  stop_bg "${gatewayPid}"
  # The collector learns the sensor from the live manifest or from the gateway's cached copy.
  expect_summary_at_least collector "sensor payloads" 1
  expect_summary_at_least collector "timeseries payloads" 1
  expect_summary collector "invalid payloads" 0
  pass "PASS: gateway connects to listening libnst and serves a connecting collector (${order})"
done
