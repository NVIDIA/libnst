#!/usr/bin/env bash
# SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES. All rights reserved.
# SPDX-License-Identifier: Apache-2.0

set -euo pipefail
SCRIPT_DIR=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
# shellcheck source=/dev/null
source "${SCRIPT_DIR}/common.sh"

run_one_case() {
  local case_id=$1
  local log
  local appout
  log=$(mktemp)
  appout=$(mktemp)
  local zp=""

  stop_running_nstener() {
    stop_nstener "${zp}"
    return $?
  }
  trap stop_running_nstener EXIT

  "${NSTENER}" --host 127.0.0.1 --port "${NSTIGATOR_PORT}" --summary >"$log" 2>&1 &
  zp=$!
  sleep 0.25

  local start
  local end
  start=$(date +%s%N)
  "${NSTIGATOR}" throughput --case "${case_id}" --rate "${NST_THROUGHPUT_RATE}" --host 127.0.0.1 --port "${NSTIGATOR_PORT}" >"$appout"
  end=$(date +%s%N)
  trap - EXIT
  stop_running_nstener

  local expected
  expected=$(grep '^nstigator_expected_total_datagrams=' "$appout" | head -1 | cut -d= -f2 | tr -d '\r')
  local kind
  kind=$(grep '^nstigator_throughput_kind=' "$appout" | head -1 | cut -d= -f2 | tr -d '\r')

  zp=""
  # Summary lines are written when nstener exits; read the log after stop_nstener.
  local total
  total=$(get_summary_int "total datagrams" "$log")

  if [[ -z "${expected}" ]] || ! [[ "${expected}" =~ ^[0-9]+$ ]]; then
    fail "FAIL: throughput test case ${case_id}: could not parse nstigator_expected_total_datagrams"
    exit 1
  fi
  if [[ -z "${total}" ]]; then
    fail "FAIL: throughput test case ${case_id}: could not parse total datagrams from nstener log"
    exit 1
  fi
  if [[ "${total}" -ne "${expected}" ]]; then
    fail "FAIL: throughput test case ${case_id}: nstener total datagrams ${total} != expected ${expected}"
    exit 1
  fi

  local elapsed_ns=$((end - start))
  if [[ "${elapsed_ns}" -le 0 ]]; then
    elapsed_ns=1
  fi
  # shellcheck disable=SC2004
  local dps=$((1000000000 * total / elapsed_ns))
  echo "  datagrams/sec=${dps} (kind=${kind}, total=${total}, elapsed_ns=${elapsed_ns})"

  if [[ "${dps}" -lt "${NST_MIN_DATAGRAMS_PER_SEC}" ]]; then
    fail "FAIL: throughput test case ${case_id}: ${dps} datagrams/s < minimum ${NST_MIN_DATAGRAMS_PER_SEC}"
    exit 1
  fi

  # Clean up temporary files
  rm -f "$log" "$appout"
  return 0
}

echo "throughput:"

for case_id in {1..6}; do
  run_one_case "${case_id}"
done

pass "PASS: throughput test"
