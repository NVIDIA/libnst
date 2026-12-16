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
"${NSTIGATOR}" latency --count "${NST_LATENCY_COUNT}" --rate "${NST_LATENCY_RATE}" --host 127.0.0.1 --port "${NSTIGATOR_PORT}" >"$logs"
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

count=$(wc -l <"${log}.deltas" | tr -d ' ')

if [[ "${count}" -lt "${NST_LATENCY_COUNT}" ]]; then
  rm -f "${log}.deltas"
  fail "FAIL: latency test paired ${count}/${NST_LATENCY_COUNT} send/recv lines"
  exit 1
fi

# Nearest-rank percentile of the sorted deltas.
percentile() {
  sed -n "$(((count * $1 + 99) / 100))p" "${log}.deltas"
  return 0
}
p50=$(percentile 50)
p99=$(percentile 99)
max=$(tail -1 "${log}.deltas")
rm -f "${log}.deltas"

echo "latency:"
echo "  samples: ${count}"
echo "  p50 delta: ${p50}ns"
echo "  p99 delta: ${p99}ns (threshold: >${NST_LATENCY_P99_NS}ns)"
echo "  max delta: ${max}ns (threshold: >${NST_MAX_LATENCY_NS}ns)"

if [[ "${p99}" -gt "${NST_LATENCY_P99_NS}" ]]; then
  fail "FAIL: latency test p99 delta ${p99} ns > ${NST_LATENCY_P99_NS} ns"
  exit 1
fi

if [[ "${max}" -gt "${NST_MAX_LATENCY_NS}" ]]; then
  fail "FAIL: latency test max delta ${max} ns > ${NST_MAX_LATENCY_NS} ns"
  exit 1
fi

pass "PASS: latency test"

# Clean up temporary files
rm -f "$logz" "$logs" "$log"
