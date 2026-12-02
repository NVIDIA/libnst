#!/usr/bin/env bash
# SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES. All rights reserved.
# SPDX-License-Identifier: Apache-2.0

set -euo pipefail
SCRIPT_DIR=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
# shellcheck source=/dev/null
source "${SCRIPT_DIR}/common.sh"

log=$(mktemp)
appout=$(mktemp)

zp=""
stop_running_nstener() {
  stop_nstener "${zp}"
  return $?
}
trap stop_running_nstener EXIT

"${NSTENER}" --host 127.0.0.1 --port "${NSTIGATOR_PORT}" >"$log" 2>&1 &
zp=$!
sleep 0.3
"${NSTIGATOR}" correctness --host 127.0.0.1 --port "${NSTIGATOR_PORT}" >"$appout"
trap - EXIT
stop_running_nstener
zp=""

expected=$(grep '^nstigator_correctness_expected_total_datagrams=' "$appout" | head -1 | cut -d= -f2 | tr -d '\r')
total=$(get_summary_int "total datagrams" "$log")

inv=$(get_summary_int "invalid datagrams" "$log")
badpay=$(get_summary_int "invalid payloads" "$log")

if [[ -z "${expected}" ]] || ! [[ "${expected}" =~ ^[0-9]+$ ]]; then
  fail "FAIL: correctness test could not parse expected total datagrams"
  exit 1
fi
if [[ -z "${total}" ]] || ! [[ "${total}" =~ ^[0-9]+$ ]]; then
  fail "FAIL: correctness test could not parse nstener total datagrams from summary"
  exit 1
fi
if [[ "${total}" -ne "${expected}" ]]; then
  fail "FAIL: correctness test nstener total datagrams ${total} != expected ${expected}"
  exit 1
fi

if [[ -z "${inv}" ]] || ! [[ "${inv}" =~ ^[0-9]+$ ]]; then
  fail "FAIL: correctness test could not parse invalid datagram count"
  exit 1
fi
if [[ -z "${badpay}" ]] || ! [[ "${badpay}" =~ ^[0-9]+$ ]]; then
  fail "FAIL: correctness test could not parse invalid payload count"
  exit 1
fi
if [[ "${inv}" != "0" ]] || [[ "${badpay}" != "0" ]]; then
  fail "FAIL: correctness test expected no invalid datagrams/payloads, got invalid_datagrams=${inv} invalid_payloads=${badpay}"
  exit 1
fi

# Check for the expected output lines.
correctness_haystack
FAILURES=0
for needle in "${CORRECTNESS_HAYSTACK[@]}"; do
  if ! grep -qF "$needle" "$log"; then
    # report each missing expected output line
    fail "FAIL: correctness test missing expected output: ${needle}"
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

echo "correctness:"
echo "  expected total datagrams: ${expected}"
echo "  total datagrams: ${total}"
echo "  invalid datagrams: ${inv}"
echo "  invalid payloads: ${badpay}"
pass "PASS: correctness test"

# Clean up temporary files
rm -f "$log" "$appout"
