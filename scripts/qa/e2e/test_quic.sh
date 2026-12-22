#!/usr/bin/env bash
# SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES. All rights reserved.
# SPDX-License-Identifier: Apache-2.0

# QUIC datagram and stream delivery from libnst and from the gateway's QUIC
# output, mutual TLS, and rejection of peers that the configured CA does not
# vouch for. A build without QUIC must reject the transport instead.

set -euo pipefail
SCRIPT_DIR=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
# shellcheck source=/dev/null
source "${SCRIPT_DIR}/common.sh"

e2e_init quic

if ! have_quic; then
  # NST_ENABLE_QUIC=OFF compiles QUIC out; both tools must refuse it as an unknown transport.
  for tool in nstener nstigator; do
    status=0
    if [[ "${tool}" == nstener ]]; then
      "${NSTENER}" --transport quic --port "${NSTIGATOR_PORT}" >"$(log_of "${tool}")" 2>&1 || status=$?
    else
      "${NSTIGATOR}" burst --transport quic --count 1 --port "${NSTIGATOR_PORT}" >"$(log_of "${tool}")" 2>&1 || status=$?
    fi
    if [[ "${status}" -eq 0 ]] || ! grep -qF "unknown transport 'quic'" "$(log_of "${tool}")"; then
      die "${tool} accepted quic in a build without QUIC"
    fi
  done
  pass "PASS: a build without QUIC rejects the quic transport"
  exit 0
fi

CERTS="${E2E_DIR}/certs"
if ! make_test_certs "${CERTS}"; then
  skip "openssl is required to create QUIC test certificates"
  exit 0
fi
require_tool "${GATEWAY}"
SERVER_TLS=(--cert "${CERTS}/server.pem" --key "${CERTS}/server.key")

# start_quic_receiver MODE [nstener options...]
start_quic_receiver() {
  local mode="$1"
  shift
  start_nstener_bg receiver --transport quic --quic-mode "${mode}" "${SERVER_TLS[@]}" \
    --host 127.0.0.1 --port "${NSTIGATOR_PORT}" --summary --print-timestamps "$@"
  receiverPid=${LAST_PID}
  return 0
}

# Require one manifest and five timeseries payloads at the receiver.
expect_five_payloads() {
  wait_for_message receiver "latency_recv seq=4 " "${receiverPid}" 10
  drain_and_stop "${receiverPid}"
  expect_summary receiver "total payloads" 6
  expect_summary receiver "sensor payloads" 1
  expect_summary receiver "timeseries payloads" 5
  expect_summary receiver "invalid payloads" 0
  return 0
}

# expect_refused [STATUS...]: a refused sender delivers nothing and exits with one of STATUS
# (default 2: it gives up after its connection deadline).
expect_refused() {
  local allowed="${*:-2}" status=0
  wait "${LAST_PID}" || status=$?
  [[ " ${allowed} " == *" ${status} "* ]] || die "sender ${LAST_PID} exited ${status}, expected one of: ${allowed}"
  drain_and_stop "${receiverPid}"
  expect_summary receiver "total payloads" 0
  return 0
}

for mode in datagram stream; do
  quicArgs=(--transport quic --quic-mode "${mode}" --server-name localhost --host 127.0.0.1 --port "${NSTIGATOR_PORT}")

  start_quic_receiver "${mode}"
  start_bg sender 20 "${NSTIGATOR}" burst --count 5 "${quicArgs[@]}" --ca "${CERTS}/ca.pem"
  wait_bg "${LAST_PID}" 0
  expect_five_payloads
  pass "PASS: libnst delivers over QUIC ${mode} mode"

  # A listener with a CA requires a client certificate that the CA signed.
  start_quic_receiver "${mode}" --ca "${CERTS}/ca.pem"
  start_bg sender 20 "${NSTIGATOR}" burst --count 5 "${quicArgs[@]}" --ca "${CERTS}/ca.pem" \
    --cert "${CERTS}/client.pem" --key "${CERTS}/client.key"
  wait_bg "${LAST_PID}" 0
  expect_five_payloads
  pass "PASS: libnst delivers over QUIC ${mode} mode with mutual TLS"
done

# A configured CA replaces the system roots: a server certificate from another CA is refused.
start_quic_receiver stream
start_bg sender 20 "${NSTIGATOR}" burst --count 5 --transport quic --quic-mode stream --server-name localhost \
  --host 127.0.0.1 --port "${NSTIGATOR_PORT}" --ca "${CERTS}/other-ca.pem"
expect_refused
pass "PASS: libnst refuses a QUIC server its CA did not sign"

# Mutual TLS: a client without a certificate is refused. A TLS 1.3 client completes its handshake
# before the server checks its certificate, so it may queue the burst and exit 0 before the refusal
# arrives; the receiver must still accept nothing.
start_quic_receiver stream --ca "${CERTS}/ca.pem"
start_bg sender 20 "${NSTIGATOR}" burst --count 5 --transport quic --quic-mode stream --server-name localhost \
  --host 127.0.0.1 --port "${NSTIGATOR_PORT}" --ca "${CERTS}/ca.pem"
expect_refused 0 2
pass "PASS: a QUIC listener with a CA refuses a client without a certificate"

# The gateway's QUIC output carries UDP input traffic in both modes.
for mode in datagram stream; do
  start_quic_receiver "${mode}"
  start_bg gateway 30 "${GATEWAY}" --debug --output "quic://127.0.0.1:${NSTIGATOR_PORT}" --quic-mode "${mode}" \
    --quic-ca "${CERTS}/ca.pem" --quic-server-name localhost --input "127.0.0.1:${NST_GATEWAY_UDP_PORT}"
  gatewayPid=${LAST_PID}
  wait_for_message gateway "is ready with" "${gatewayPid}" 10
  start_bg sender 15 "${NSTIGATOR}" burst --count 5 --host 127.0.0.1 --port "${NST_GATEWAY_UDP_PORT}"
  wait_bg "${LAST_PID}" 0
  expect_five_payloads
  stop_bg "${gatewayPid}"
  pass "PASS: gateway forwards over QUIC ${mode} mode"
done

# A gateway that does not trust the receiver's certificate never becomes ready.
start_quic_receiver stream
start_bg gateway 30 "${GATEWAY}" --debug --output "quic://127.0.0.1:${NSTIGATOR_PORT}" \
  --quic-ca "${CERTS}/other-ca.pem" --quic-server-name localhost --input "127.0.0.1:${NST_GATEWAY_UDP_PORT}"
gatewayPid=${LAST_PID}
wait_for_message gateway "connecting to" "${gatewayPid}"
start_bg sender 15 "${NSTIGATOR}" burst --count 5 --host 127.0.0.1 --port "${NST_GATEWAY_UDP_PORT}"
wait_bg "${LAST_PID}" 0
sleep 1
stop_bg "${gatewayPid}"
drain_and_stop "${receiverPid}"
[[ $(count_lines gateway "is ready with") -eq 0 ]] || die "gateway trusted a certificate its CA did not sign"
expect_summary receiver "total payloads" 0
pass "PASS: gateway refuses a QUIC receiver its CA did not sign"
