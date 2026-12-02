#!/usr/bin/env bash
# SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES. All rights reserved.
# SPDX-License-Identifier: Apache-2.0

set -euo pipefail
SCRIPT_DIR=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
# shellcheck source=/dev/null
source "${SCRIPT_DIR}/common.sh"

e2e_init transports
receiverPid=""
senderPid=""

# Use the same exclusive QA port as the existing sequential E2E scripts.
start_receiver() {
  local transport="$1"
  shift
  start_nstener_bg receiver --host "${RECEIVER_HOST:-127.0.0.1}" --port "${NSTIGATOR_PORT}" \
    --transport "${transport}" --summary --print-timestamps "$@"
  receiverPid=${LAST_PID}
  return 0
}

# Require a clean receiver exit after the expected payloads have arrived.
stop_receiver() {
  stop_bg "${receiverPid}"
  receiverPid=""
  return 0
}

# Keep hung senders bounded while allowing seven-second manifest-refresh runs.
start_sender() {
  start_bg sender 15 "${NSTIGATOR}" "$@" --host "${RECEIVER_HOST:-127.0.0.1}" --port "${NSTIGATOR_PORT}"
  senderPid=${LAST_PID}
  return 0
}

# Require the exact exit code, including the expected disconnect failure.
wait_for_sender() {
  wait_bg "${senderPid}" "$1"
  senderPid=""
  return 0
}

# Preserve the five-payload delivery checks for both transports.
for transport in udp tcp; do
  start_receiver "${transport}"
  start_sender burst --transport "${transport}" --count 5
  wait_for_sender 0
  wait_for_message receiver "latency_recv seq=4 " "${receiverPid}"
  stop_receiver
  expect_summary receiver "total payloads" 6
  expect_summary receiver "sensor payloads" 1
  expect_summary receiver "timeseries payloads" 5
  expect_summary receiver "invalid payloads" 0
  expect_summary receiver "invalid datagrams" 0
  pass "PASS: ${transport} delivers one manifest and five payloads"
done

# Both paced modes must refresh TCP metadata after the five-second interval.
for mode in burst soak; do
  start_receiver tcp
  start_sender "${mode}" --transport tcp --count 7 --seconds 7 --rate 1
  wait_for_sender 0
  dispatches=$(counter_of sender nstigator_payload_dispatches)
  manifests=$(counter_of sender nstigator_metadata_datagrams)
  if [[ ! "${dispatches}" =~ ^[1-9][0-9]*$ || ! "${manifests}" =~ ^[0-9]+$ ]] || ((manifests < 2)); then
    die "${mode} did not report payloads and periodic manifests"
  fi
  wait_for_message receiver "latency_recv seq=$((dispatches - 1)) " "${receiverPid}"
  stop_receiver
  expect_summary receiver "sensor payloads" "${manifests}"
  expect_summary receiver "timeseries payloads" "${dispatches}"
  expect_summary receiver "total payloads" "$(counter_of sender nstigator_expected_total_datagrams)"
  expect_summary receiver "invalid datagrams" 0
  expect_summary receiver "invalid payloads" 0
  pass "PASS: TCP ${mode} refreshes manifests"
done

# A receiver disconnect must fail each publishing mode without success counters.
for mode in burst soak; do
  start_receiver tcp
  start_sender "${mode}" --transport tcp --count 300 --seconds 60 --rate 5
  wait_for_message receiver "latency_recv seq=0 " "${receiverPid}"
  stop_receiver
  wait_for_sender 2
  if ! grep -qF "error: telemetry dispatch failed" "$(log_of sender)" || \
    grep -qF "nstigator_expected_total_datagrams=" "$(log_of sender)"; then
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

# Startup order must not matter: a TCP publisher started first connects once the listener appears.
start_sender burst --transport tcp --count 5
sleep 1
start_receiver tcp
wait_for_sender 0
wait_for_message receiver "latency_recv seq=4 " "${receiverPid}"
stop_receiver
expect_summary receiver "total payloads" 6
expect_summary receiver "timeseries payloads" 5
pass "PASS: a TCP publisher started before its listener delivers once it appears"

# A dropped TCP peer is re-established: telemetry fails while the receiver is away and resumes after it returns.
start_receiver tcp
start_sender soak --transport tcp --seconds 9 --rate 20 --continue-on-failure
wait_for_message receiver "latency_recv seq=5 " "${receiverPid}"
stop_receiver
sleep 1
start_nstener_bg returned --host 127.0.0.1 --port "${NSTIGATOR_PORT}" --transport tcp --summary --print-timestamps
returnedPid=${LAST_PID}
wait_for_sender 0
failed=$(counter_of sender nstigator_failed_dispatches)
if ! [[ "${failed}" =~ ^[0-9]+$ ]] || ((failed < 1)); then
  die "expected failed dispatches while the receiver was away, got '${failed}'"
fi
drain_and_stop "${returnedPid}"
# The periodic TCP manifest refresh names the sensor again on the new connection.
expect_summary_at_least returned "sensor payloads" 1
expect_summary_at_least returned "timeseries payloads" 1
expect_summary returned "invalid payloads" 0
pass "PASS: TCP reconnects after the receiver restarts and telemetry resumes"

# IPv6 loopback for both transports.
if have_ipv6_loopback; then
  for transport in udp tcp; do
    RECEIVER_HOST=::1 start_receiver "${transport}"
    RECEIVER_HOST=::1 start_sender burst --transport "${transport}" --count 5
    wait_for_sender 0
    wait_for_message receiver "latency_recv seq=4 " "${receiverPid}"
    stop_receiver
    expect_summary receiver "total payloads" 6
    expect_summary receiver "invalid payloads" 0
    pass "PASS: ${transport} delivers over IPv6 loopback"
  done
else
  skip "IPv6 loopback (::1) is not configured"
fi

# The shared worker batches telemetry by TELEMETRY_INTERVAL_MS and repeats the manifest by MANIFEST_INTERVAL_MS.
count=50
start_receiver udp
start_sender burst --transport udp --count "${count}" --rate 50 --auto-send
wait_for_sender 0
stop_receiver
expect_summary_at_least receiver "sensor payloads" 2
expect_summary_at_least receiver "timeseries payloads" 2
batches=$(get_summary_int "timeseries payloads" "$(log_of receiver)")
((batches < count)) || die "auto-send sent ${batches} timeseries for ${count} values; expected batching"
expect_lines receiver "latency_recv seq=0 "
expect_summary receiver "invalid payloads" 0
pass "PASS: auto-send dispatches batched telemetry and periodic manifests"
