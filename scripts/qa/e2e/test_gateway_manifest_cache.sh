#!/usr/bin/env bash
# SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES. All rights reserved.
# SPDX-License-Identifier: Apache-2.0

# The gateway caches every sensor manifest it forwards and sends the cache each
# time its QUIC output becomes ready, so a collector that connects late, or
# reconnects, learns the sensors without the publisher resending them.

set -euo pipefail
SCRIPT_DIR=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
# shellcheck source=/dev/null
source "${SCRIPT_DIR}/common.sh"

e2e_init gateway_manifest_cache

if ! have_quic; then
  skip "the cached manifest is dispatched on QUIC connections; QUIC is not built"
  exit 0
fi
CERTS="${E2E_DIR}/certs"
if ! make_test_certs "${CERTS}"; then
  skip "openssl is required to create QUIC test certificates"
  exit 0
fi
require_tool "${GATEWAY}"

# Reconnect backoff reaches five seconds while the collector is away. A stopped
# libnst QUIC listener closes its connections silently, so the gateway only
# notices a restarted collector after the QUIC idle timeout (about 30 seconds).
CONNECT_SECONDS=15
RECONNECT_SECONDS=45

start_collector() {
  start_nstener_bg "$1" --transport quic --quic-mode stream --cert "${CERTS}/server.pem" --key "${CERTS}/server.key" \
    --host 127.0.0.1 --port "${NSTIGATOR_PORT}"
  collectorPid=${LAST_PID}
  return 0
}

# expect_replay LOG READY_COUNT SECONDS: wait for the gateway's next ready
# connection and the manifest the collector then receives.
expect_replay() {
  local name="$1" ready="$2" seconds="$3"
  local attempt
  for ((attempt = 0; attempt < seconds * 20; ++attempt)); do
    (($(count_lines gateway "is ready with") >= ready)) && break
    sleep 0.05
  done
  (($(count_lines gateway "is ready with") >= ready)) || die "gateway QUIC output did not become ready (${ready})"
  wait_for_message "${name}" "SensorManifest: " "${collectorPid}" 10
  drain_and_stop "${collectorPid}"
  expect_summary "${name}" "timeseries payloads" 0
  expect_summary "${name}" "invalid payloads" 0
  return 0
}

manifest_sensor_total() {
  awk '/SensorManifest: [0-9]+ sensor/ { total += $2 } END { print total + 0 }' "$(log_of "$1")"
  return 0
}

start_bg gateway 90 "${GATEWAY}" --debug --output "quic://127.0.0.1:${NSTIGATOR_PORT}" --quic-mode stream \
  --quic-ca "${CERTS}/ca.pem" --quic-server-name localhost --input "127.0.0.1:${NST_GATEWAY_UDP_PORT}"
gatewayPid=${LAST_PID}
wait_for_message gateway "UDP input 127.0.0.1:${NST_GATEWAY_UDP_PORT} bound" "${gatewayPid}"

# The publisher announces its sensor while no collector is connected; its telemetry is dropped.
start_bg sender 15 "${NSTIGATOR}" burst --count 5 --host 127.0.0.1 --port "${NST_GATEWAY_UDP_PORT}"
wait_bg "${LAST_PID}" 0
sleep 0.2

start_collector first
expect_replay first 1 "${CONNECT_SECONDS}"
expect_summary first "sensor payloads" 1
expect_lines first "SensorManifest: 1 sensor(s)" "model_name=Burst"
pass "PASS: gateway sends its cached manifest when the collector connects"

# While the collector is away, a newer manifest for the same device replaces sensor 1 and adds nine more.
start_bg sender 15 "${NSTIGATOR}" correctness --host 127.0.0.1 --port "${NST_GATEWAY_UDP_PORT}"
wait_bg "${LAST_PID}" 0
sleep 0.2
start_collector second
expect_replay second 2 "${RECONNECT_SECONDS}"
[[ $(manifest_sensor_total second) -eq 10 ]] || die "expected 10 cached sensors, got $(manifest_sensor_total second)"
expect_lines second "model_name=Int16Probe" "model_name=Uint64Probe"
[[ $(count_lines second "model_name=Burst") -eq 0 ]] || die "gateway replayed a replaced sensor definition"
pass "PASS: gateway sends its cached manifest again after a reconnect, with only the newest definitions"

stop_bg "${gatewayPid}"
