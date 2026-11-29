#!/usr/bin/env bash
# SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES. All rights reserved.
# SPDX-License-Identifier: Apache-2.0

set -euo pipefail
SCRIPT_DIR=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
# shellcheck source=/dev/null
source "${SCRIPT_DIR}/common.sh"

logDir=$(mktemp -d)
receiverPid=""
senderPid=""

# Reap both tools even when a check fails; timeout bounds their lifetimes.
cleanup() {
  if [[ -n "${senderPid}" ]]; then
    kill -TERM "${senderPid}" 2>/dev/null || true
    wait "${senderPid}" 2>/dev/null || true
  fi
  stop_nstener "${receiverPid}"
  rm -rf "${logDir}"
}
trap cleanup EXIT

# Include both process logs when a transport assertion fails.
die() {
  fail "FAIL: transports: $*"
  cat "${logDir}/receiver.log" "${logDir}/sender.log" 2>/dev/null || true
  exit 1
}

# Bound readiness and delivery waits instead of assuming a fixed startup delay.
wait_for_message() {
  local logFile="$1" message="$2" processPid="$3"
  for ((attempt = 0; attempt < 100; ++attempt)); do
    if grep -qF "${message}" "${logFile}"; then
      return 0
    fi
    if ! kill -0 "${processPid}" 2>/dev/null; then
      break
    fi
    sleep 0.05
  done
  die "missing '${message}' in ${logFile}"
}

# Use the same exclusive QA port as the existing sequential E2E scripts.
start_receiver() {
  # Clear the previous run before the background child can race readiness checks.
  : >"${logDir}/receiver.log"
  timeout --preserve-status --signal=INT --kill-after=2s 20s \
    "${NSTENER}" --host 127.0.0.1 --port "${NSTIGATOR_PORT}" \
    --transport "$1" --summary --print-timestamps >"${logDir}/receiver.log" 2>&1 &
  receiverPid=$!
  wait_for_message "${logDir}/receiver.log" "nstener listening" "${receiverPid}"
}

# Require a clean receiver exit after the expected payloads have arrived.
stop_receiver() {
  local status=0
  kill -INT "${receiverPid}"
  wait "${receiverPid}" || status=$?
  receiverPid=""
  if [[ "${status}" -ne 0 ]]; then
    die "receiver exited ${status}, expected 0"
  fi
}

# Keep hung senders bounded while allowing seven-second manifest-refresh runs.
start_sender() {
  timeout --kill-after=2s 15s "${NSTIGATOR}" "$@" \
    --host 127.0.0.1 --port "${NSTIGATOR_PORT}" >"${logDir}/sender.log" 2>&1 &
  senderPid=$!
}

# Require the exact exit code, including the expected disconnect failure.
wait_for_sender() {
  local status=0
  wait "${senderPid}" || status=$?
  senderPid=""
  if [[ "${status}" -ne "$1" ]]; then
    die "sender exited ${status}, expected $1"
  fi
}

# Read the publisher's dispatch totals after it exits successfully.
sender_counter() {
  sed -n "s/^$1=//p" "${logDir}/sender.log"
}

# Check summary fields after the receiver has drained and stopped.
expect_summary() {
  local actual
  actual=$(get_summary_int "$1" "${logDir}/receiver.log")
  if [[ "${actual}" != "$2" ]]; then
    die "$1: expected $2, got '${actual}'"
  fi
}

# Preserve the five-payload delivery checks for both transports.
for transport in udp tcp; do
  start_receiver "${transport}"
  start_sender burst --transport "${transport}" --count 5
  wait_for_sender 0
  wait_for_message "${logDir}/receiver.log" "latency_recv seq=4 " "${receiverPid}"
  stop_receiver
  expect_summary "total payloads" 6
  expect_summary "sensor payloads" 1
  expect_summary "timeseries payloads" 5
  expect_summary "invalid payloads" 0
  expect_summary "invalid datagrams" 0
  pass "PASS: ${transport} delivers one manifest and five payloads"
done

# Both paced modes must refresh TCP metadata after the five-second interval.
for mode in burst soak; do
  start_receiver tcp
  start_sender "${mode}" --transport tcp --count 7 --seconds 7 --rate 1
  wait_for_sender 0
  dispatches=$(sender_counter nstigator_payload_dispatches)
  manifests=$(sender_counter nstigator_metadata_datagrams)
  if [[ ! "${dispatches}" =~ ^[1-9][0-9]*$ || ! "${manifests}" =~ ^[0-9]+$ ]] || ((manifests < 2)); then
    die "${mode} did not report payloads and periodic manifests"
  fi
  wait_for_message "${logDir}/receiver.log" "latency_recv seq=$((dispatches - 1)) " "${receiverPid}"
  stop_receiver
  expect_summary "sensor payloads" "${manifests}"
  expect_summary "timeseries payloads" "${dispatches}"
  expect_summary "total payloads" "$(sender_counter nstigator_expected_total_datagrams)"
  expect_summary "invalid datagrams" 0
  expect_summary "invalid payloads" 0
  pass "PASS: TCP ${mode} refreshes manifests"
done

# A receiver disconnect must fail each publishing mode without success counters.
for mode in burst soak; do
  start_receiver tcp
  start_sender "${mode}" --transport tcp --count 300 --seconds 60 --rate 5
  wait_for_message "${logDir}/receiver.log" "latency_recv seq=0 " "${receiverPid}"
  stop_receiver
  wait_for_sender 2
  if ! grep -qF "error: telemetry dispatch failed" "${logDir}/sender.log" || \
    grep -qF "nstigator_expected_total_datagrams=" "${logDir}/sender.log"; then
    die "${mode} did not report a failed TCP dispatch"
  fi
  pass "PASS: TCP ${mode} fails after receiver disconnect"
done

# Exchange TEL version 1 headers without reconnecting clients masking eviction.
start_receiver tcp
producerFds=()
for _ in 1 2; do
  exec {producerFd}<>"/dev/tcp/127.0.0.1/${NSTIGATOR_PORT}"
  producerFds+=("${producerFd}")
  printf 'TEL\001' >&"${producerFd}"
  if ! IFS= read -r -N 4 -t 5 -u "${producerFd}" header || [[ "${header}" != $'TEL\001' ]]; then
    die "TCP producer handshake failed"
  fi
done

# EOF indicates eviction; a read timeout means the first connection stayed open.
readStatus=0
IFS= read -r -N 1 -t 0.1 -u "${producerFds[0]}" unexpected || readStatus=$?
if ((readStatus <= 128)); then
  die "accepting a second TCP producer closed or changed the first connection"
fi
for producerFd in "${producerFds[@]}"; do
  exec {producerFd}>&-
done
stop_receiver
pass "PASS: nstener keeps existing TCP producers connected"
