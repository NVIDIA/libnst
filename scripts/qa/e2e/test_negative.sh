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

"${NSTENER}" --host 127.0.0.1 --port "${NSTIGATOR_PORT}" --summary >"$log" 2>&1 &
zp=$!
sleep 0.25
"${NSTIGATOR}" negative --host 127.0.0.1 --port "${NSTIGATOR_PORT}" >"$appout"
trap - EXIT
stop_running_nstener

zp=""

inv=$(get_summary_int "invalid datagrams" "$log")
badpay=$(get_summary_int "invalid payloads" "$log")

if [[ -z "${inv}" ]] || [[ -z "${badpay}" ]]; then
  fail "FAIL: negative test could not parse nstener summary"
  exit 1
fi
if ((inv + badpay == 0)); then
  fail "FAIL: negative test inputs expected some invalid datagrams or payloads, got 0/0"
  exit 1
fi
sent=$(grep '^nstigator_negative_probes_sent=' "$appout" | head -1 | cut -d= -f2 | tr -d '\r')
if [[ -z "${sent}" ]] || ! [[ "${sent}" =~ ^[0-9]+$ ]]; then
  fail "FAIL: negative test could not parse total datagrams sent from nstigator output"
  exit 1
fi
echo "negative:"
echo "  negative probes sent: ${sent}"
echo "  invalid datagrams: ${inv}"
echo "  invalid payloads: ${badpay}"
pass "PASS: negative test"

# Clean up temporary files
rm -f "$log" "$appout"
