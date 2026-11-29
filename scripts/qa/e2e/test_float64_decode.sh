#!/usr/bin/env bash
# SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES. All rights reserved.
# SPDX-License-Identifier: Apache-2.0

set -euo pipefail
SCRIPT_DIR=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
# shellcheck source=/dev/null
source "${SCRIPT_DIR}/common.sh"

readonly FLOAT64_BURST_COUNT=5

log=$(mktemp)
appout=$(mktemp)

zp=""
cleanup() {
  stop_nstener "${zp}"
  rm -f "$log" "$appout"
  return $?
}
trap cleanup EXIT

"${NSTENER}" --host 127.0.0.1 --port "${NSTIGATOR_PORT}" >"$log" 2>&1 &
zp=$!
sleep 0.3
"${NSTIGATOR}" burst --count "${FLOAT64_BURST_COUNT}" --host 127.0.0.1 --port "${NSTIGATOR_PORT}" >"$appout"
stop_nstener "${zp}"
zp=""

expected=$(grep '^nstigator_expected_total_datagrams=' "$appout" | head -1 | cut -d= -f2 | tr -d '\r')
total=$(get_summary_int "total datagrams" "$log")
inv=$(get_summary_int "invalid datagrams" "$log")
badpay=$(get_summary_int "invalid payloads" "$log")
ts=$(get_summary_int "timeseries payloads" "$log")
inst=$(get_summary_int "instance reading" "$log")

# Validate the parsed values.
if [[ -z "${expected}" ]] || ! [[ "${expected}" =~ ^[0-9]+$ ]]; then
  fail "FAIL: float64 decode test could not parse expected total datagrams"
  exit 1
fi
if [[ -z "${total}" ]] || ! [[ "${total}" =~ ^[0-9]+$ ]]; then
  fail "FAIL: float64 decode test could not parse nstener total datagrams from summary"
  exit 1
fi
if [[ -z "${inv}" ]] || ! [[ "${inv}" =~ ^[0-9]+$ ]]; then
  fail "FAIL: float64 decode test could not parse invalid datagram count"
  exit 1
fi
if [[ -z "${badpay}" ]] || ! [[ "${badpay}" =~ ^[0-9]+$ ]]; then
  fail "FAIL: float64 decode test could not parse invalid payload count"
  exit 1
fi
if [[ -z "${ts}" ]] || ! [[ "${ts}" =~ ^[0-9]+$ ]]; then
  fail "FAIL: float64 decode test could not parse timeseries payload count"
  exit 1
fi
if [[ -z "${inst}" ]] || ! [[ "${inst}" =~ ^[0-9]+$ ]]; then
  fail "FAIL: float64 decode test could not parse instance reading count"
  exit 1
fi

# Validate the expected vs. actual values.
if [[ "${total}" -ne "${expected}" ]]; then
  fail "FAIL: float64 decode test nstener total datagrams ${total:-?} != expected ${expected}"
  exit 1
fi
if [[ "${inv}" != "0" ]] || [[ "${badpay}" != "0" ]]; then
  fail "FAIL: float64 decode test expected no invalid datagrams/payloads, got invalid_datagrams=${inv} invalid_payloads=${badpay}"
  exit 1
fi
if [[ "${ts}" -lt "${FLOAT64_BURST_COUNT}" ]]; then
  fail "FAIL: float64 decode test expected at least ${FLOAT64_BURST_COUNT} timeseries payloads, got ${ts:-0}"
  exit 1
fi
if [[ "${inst}" -lt "${FLOAT64_BURST_COUNT}" ]]; then
  fail "FAIL: float64 decode test expected at least ${FLOAT64_BURST_COUNT} instance readings, got ${inst:-0}"
  exit 1
fi

HAYSTACK=(
  "InstanceReadingsArrayFloat64"
  "instance_type: 8 (InstanceReadingsArrayFloat64)"
)

for value in $(seq 0 $((FLOAT64_BURST_COUNT - 1))); do
  HAYSTACK+=("first_instance_values(float64): ${value}")
done

FAILURES=0
for needle in "${HAYSTACK[@]}"; do
  if ! grep -qF "$needle" "$log"; then
    fail "FAIL: float64 decode test missing expected output: ${needle}"
    FAILURES=$((FAILURES + 1))
  fi
done

if [[ "${FAILURES}" != "0" ]]; then
  summary "---- LOG FILE OUTPUT ----"
  debug "$(cat "$log")"
  summary "---- END LOG FILE OUTPUT ----"
  echo ""
  exit 1
fi

echo "float64_decode:"
echo "  burst count: ${FLOAT64_BURST_COUNT}"
echo "  expected total datagrams: ${expected}"
echo "  total datagrams: ${total}"
echo "  timeseries payloads: ${ts}"
echo "  instance readings: ${inst}"
pass "PASS: float64 decode test"
