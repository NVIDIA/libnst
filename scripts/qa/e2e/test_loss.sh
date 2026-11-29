#!/usr/bin/env bash
# SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES. All rights reserved.
# SPDX-License-Identifier: Apache-2.0

set -euo pipefail
SCRIPT_DIR=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
# shellcheck source=/dev/null
source "${SCRIPT_DIR}/common.sh"

log=$(mktemp)

zp=""
stop_running_nstener() {
  stop_nstener "${zp}"
  return $?
}
trap stop_running_nstener EXIT

"${NSTENER}" --host 127.0.0.1 --port "${NSTIGATOR_PORT}" --summary >"$log" 2>&1 &
zp=$!
sleep 0.25

# Bound the offered load so scheduler pauses do not turn this into a UDP overload test.
exp_line=$("${NSTIGATOR}" burst --count "${NST_LOSS_COUNT}" --rate 1000 --host 127.0.0.1 --port "${NSTIGATOR_PORT}" | grep '^nstigator_expected_total_datagrams=' || true)
trap - EXIT
stop_running_nstener

zp=""

exp="${exp_line#nstigator_expected_total_datagrams=}"
got=$(get_summary_int "total datagrams" "$log")

if [[ -z "${exp}" ]]; then
  fail "FAIL: loss test could not parse nstigator_expected_total_datagrams"
  exit 1
fi
if [[ -z "${got}" ]]; then
  fail "FAIL: loss test could not parse nstener total datagrams"
  exit 1
fi

if [[ "${got}" != "${exp}" ]]; then
  fail "FAIL: loss test data loss or mismatch expected_total_datagrams=${exp} nstener_total=${got}"
  exit 1
fi

echo "loss:"
echo "  expected total datagrams: ${exp}"
echo "  total datagrams: ${got}"
pass "PASS: loss test"

# Clean up temporary files
rm -f "$log"
