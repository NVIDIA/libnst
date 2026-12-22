#!/usr/bin/env bash
# SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES. All rights reserved.
# SPDX-License-Identifier: Apache-2.0

# Actuation end to end: actuate drives the knobs nstigator registers, directly
# over TCP in both connection roles, and through the gateway's QUIC stream,
# which completes locators and splits one request across two hosts.

set -euo pipefail
SCRIPT_DIR=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
# shellcheck source=/dev/null
source "${SCRIPT_DIR}/common.sh"

e2e_init actuation
require_tool "${ACTUATE}"

# nstigator actuation registers CPU c0..c0:0 and GPU a0..a0:0 and :1 on device (5703, 1, --device-id).
CPU_UUID=$(printf 'c0%.0s' {1..16})
GPU_UUID=$(printf 'a0%.0s' {1..16})
FIRST_URN=$(device_urn_hex "${NST_QA_IANA_ID}" 1 1)
SECOND_URN=$(device_urn_hex "${NST_QA_IANA_ID}" 1 2)

start_host() {
  start_bg "$1" 60 "${NSTIGATOR}" actuation --seconds 50 --host 127.0.0.1 --port "${NST_ACTUATION_PORT}" "${@:2}"
  wait_for_message "$1" "nstigator_actuation_ready" "${LAST_PID}"
  return 0
}

# One request with a valid CPU and GPU limit, a value the callback rejects, and a knob nobody registered.
DIRECT_KNOBS=(--cpu "${CPU_UUID}:0=150" --gpu "${GPU_UUID}:1=275" --gpu "${GPU_UUID}:0=-5" --gpu "${GPU_UUID}:9=10" --request-id 7)

expect_direct_results() {
  expect_lines actuate "CPUPower knob ${FIRST_URN} ${CPU_UUID}:0" "GPUBasePower knob ${FIRST_URN} ${GPU_UUID}:1" \
    "response to request 7: " \
    "CPUPower knob ${FIRST_URN} ${CPU_UUID}:0: Ok" \
    "GPUBasePower knob ${FIRST_URN} ${GPU_UUID}:1: Ok" \
    "GPUBasePower knob ${FIRST_URN} ${GPU_UUID}:0: InvalidValue" \
    "GPUBasePower knob ${FIRST_URN} ${GPU_UUID}:9: InvalidKnob"
  expect_lines host "kind=CPU locator=${CPU_UUID}:0 watts=150.0 status=OK" \
    "kind=GPU locator=${GPU_UUID}:1 watts=275.0 status=OK" \
    "kind=GPU locator=${GPU_UUID}:0 watts=-5.0 status=INVALID_VALUE"
  # libnst answers an unregistered knob without calling the application.
  [[ $(count_lines host "locator=${GPU_UUID}:9") -eq 0 ]] || die "libnst ran a callback for an unregistered knob"
  return 0
}

# The controller listens and libnst connects.
start_bg actuate 40 "${ACTUATE}" "tcp://127.0.0.1:${NST_ACTUATION_PORT}?listen" "${DIRECT_KNOBS[@]}"
actuatePid=${LAST_PID}
wait_for_message actuate "waiting for an actuation announcement" "${actuatePid}"
start_host host
hostPid=${LAST_PID}
wait_bg "${actuatePid}" 0
stop_bg "${hostPid}"
expect_direct_results
pass "PASS: actuation over TCP with libnst connecting to the controller"

# libnst listens and the controller connects.
start_host host --listen
hostPid=${LAST_PID}
start_bg actuate 40 "${ACTUATE}" "tcp://127.0.0.1:${NST_ACTUATION_PORT}" "${DIRECT_KNOBS[@]}"
wait_bg "${LAST_PID}" 0
stop_bg "${hostPid}"
expect_direct_results
pass "PASS: actuation over TCP with the controller connecting to listening libnst"

if ! have_quic; then
  skip "the gateway forwards actuation on its QUIC stream; QUIC is not built"
  exit 0
fi
CERTS="${E2E_DIR}/certs"
if ! make_test_certs "${CERTS}"; then
  skip "openssl is required to create QUIC test certificates"
  exit 0
fi
require_tool "${GATEWAY}"

# Through the gateway: the controller listens for its QUIC stream and the hosts connect to its TCP input.
# The CPU knob gives its full locator; the GPU knob gives only its index for the gateway to complete.
start_bg actuate 40 "${ACTUATE}" "quic://127.0.0.1:${NST_QUIC_PORT}" --cert "${CERTS}/server.pem" --key "${CERTS}/server.key" \
  --cpu "${FIRST_URN}/${CPU_UUID}:0=100" --gpu "${SECOND_URN}/:1=200" --request-id 9
actuatePid=${LAST_PID}
wait_for_message actuate "waiting for an actuation announcement" "${actuatePid}"
start_bg gateway 60 "${GATEWAY}" --debug --output "quic://127.0.0.1:${NST_QUIC_PORT}" --quic-ca "${CERTS}/ca.pem" \
  --quic-server-name localhost --tcp-input "tcp://127.0.0.1:${NST_ACTUATION_PORT}?listen"
gatewayPid=${LAST_PID}
wait_for_message gateway "TCP input 127.0.0.1:${NST_ACTUATION_PORT} bound" "${gatewayPid}"
start_host host --device-id 1
firstHostPid=${LAST_PID}
start_host second_host --device-id 2
secondHostPid=${LAST_PID}
wait_bg "${actuatePid}" 0
stop_bg "${firstHostPid}"
stop_bg "${secondHostPid}"
stop_bg "${gatewayPid}"
# The split request is answered once, in request order, with each host's result.
expect_lines actuate "response to request 9: Ok" \
  "CPUPower knob ${FIRST_URN} ${CPU_UUID}:0: Ok" \
  "GPUBasePower knob ${SECOND_URN} 00000000000000000000000000000000:1: Ok"
[[ $(count_lines actuate "response to request 9") -eq 1 ]] || die "expected exactly one response"
expect_lines host "kind=CPU locator=${CPU_UUID}:0 watts=100.0 status=OK"
expect_lines second_host "kind=GPU locator=${GPU_UUID}:1 watts=200.0 status=OK"
[[ $(count_lines host "kind=GPU") -eq 0 && $(count_lines second_host "kind=CPU") -eq 0 ]] || die "a knob reached the wrong host"
pass "PASS: gateway completes locators and splits one request across two hosts"
