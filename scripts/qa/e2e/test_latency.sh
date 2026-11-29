#!/usr/bin/env bash
# SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES. All rights reserved.
# SPDX-License-Identifier: Apache-2.0

set -euo pipefail
SCRIPT_DIR=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
# shellcheck source=/dev/null
source "${SCRIPT_DIR}/common.sh"

logz=$(mktemp)
logs=$(mktemp)
log=$(mktemp)

zp=""
stop_running_nstener() {
  stop_nstener "${zp}"
  return $?
}
trap stop_running_nstener EXIT

"${NSTENER}" --host 127.0.0.1 --port "${NSTIGATOR_PORT}" --summary --print-timestamps >"$logz" 2>&1 &
zp=$!
sleep 0.25
"${NSTIGATOR}" latency --count "${NST_LATENCY_COUNT}" --host 127.0.0.1 --port "${NSTIGATOR_PORT}" >"$logs"
trap - EXIT
stop_running_nstener

zp=""

cat "$logs" "$logz" >"$log"

awk '
  /^latency_send / {
    split($2, a, "="); seq=a[2]+0
    split($3, b, "="); send=b[2]+0
    s[seq]=send
  }
  /^latency_recv / {
    split($2, a, "="); seq=a[2]+0
    split($3, b, "="); recv=b[2]+0
    if (seq in s) {
      d = recv - s[seq]
      if (d < 0) d = -d
      print d
    }
  }
' "$log" | sort -n >"${log}.deltas"

max=$(tail -1 "${log}.deltas" 2>/dev/null || echo 0)
count=$(wc -l <"${log}.deltas" | tr -d ' ')
rm -f "${log}.deltas"

if [[ "${count}" -lt "${NST_LATENCY_COUNT}" ]]; then
  fail "FAIL: latency test paired ${count}/${NST_LATENCY_COUNT} send/recv lines"
  exit 1
fi

echo "latency:"
echo "  samples: ${count}"
echo "  max delta: ${max}ns"
echo "  threshold: >${NST_MAX_LATENCY_NS}ns"

if [[ "${max}" -gt "${NST_MAX_LATENCY_NS}" ]]; then
  fail "FAIL: latency test max delta ${max} ns > ${NST_MAX_LATENCY_NS} ns"
  exit 1
fi

pass "PASS: latency test"

# Clean up temporary files
rm -f "$logz" "$logs" "$log"
