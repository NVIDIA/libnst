#!/usr/bin/env bash
# SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES. All rights reserved.
# SPDX-License-Identifier: Apache-2.0

set -euo pipefail
SCRIPT_DIR=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
# shellcheck source=/dev/null
source "${SCRIPT_DIR}/common.sh"

log=$(mktemp)
appout=$(mktemp)

_nstigator_kv() {
  local key="$1"
  local file="$2"
  grep "^${key}=" "${file}" | head -1 | cut -d= -f2 | tr -d '\r' || true
  return $?
}

zp=""
stop_running_nstener() {
  stop_nstener "${zp}"
  return $?
}
trap stop_running_nstener EXIT

"${NSTENER}" --host 127.0.0.1 --port "${NSTIGATOR_PORT}" --summary >"$log" 2>&1 &
zp=$!
sleep 0.25

rss_before=0
if [[ -r "/proc/${zp}/status" ]]; then
  rss_before=$(awk '/^VmRSS:/ {print $2}' "/proc/${zp}/status")
fi

_soak_extra=()
if [[ -n "${NST_SOAK_MANIFEST_EVERY:-}" ]] && [[ "${NST_SOAK_MANIFEST_EVERY}" != "0" ]]; then
  _soak_extra=(--soak-manifest-every "${NST_SOAK_MANIFEST_EVERY}")
fi
"${NSTIGATOR}" soak --seconds "${NST_SOAK_SECONDS}" --rate "${NST_SOAK_RATE}" "${_soak_extra[@]}" --host 127.0.0.1 --port "${NSTIGATOR_PORT}" >"$appout"
trap - EXIT
stop_running_nstener

zp=""

meta=$(_nstigator_kv "nstigator_metadata_datagrams" "$appout")
mid=$(_nstigator_kv "nstigator_mid_manifest_datagrams" "$appout")
payloads=$(_nstigator_kv "nstigator_payload_dispatches" "$appout")
expected=$(_nstigator_kv "nstigator_expected_total_datagrams" "$appout")

for _k in meta mid payloads expected; do
  _v=${!_k}
  if [[ -z "${_v}" ]] || ! [[ "${_v}" =~ ^[0-9]+$ ]]; then
    fail "FAIL: soak test could not parse nstigator soak counters (${_k} empty or non-numeric)"
    exit 1
  fi
done

inv=$(get_summary_int "invalid datagrams" "$log")
total=$(get_summary_int "total datagrams" "$log")
if [[ -z "${inv}" ]] || [[ -z "${total}" ]]; then
  fail "FAIL: soak test could not parse nstener summary"
  exit 1
fi
if [[ "${inv}" != "0" ]]; then
  fail "FAIL: soak produced invalid datagrams: ${inv}"
  exit 1
fi
if [[ "${total}" != "${expected}" ]]; then
  fail "FAIL: soak nstener total datagrams ${total} != nstigator expected ${expected}"
  exit 1
fi

echo "soak test:"
echo "  time: ${NST_SOAK_SECONDS}s"
echo "  rate: ${NST_SOAK_RATE} dispatches/s"
echo "  VmRSS start: ${rss_before}kb"
echo "  metadata datagrams sent: ${meta}"
echo "  mid manifest datagrams sent: ${mid}"
echo "  payload dispatches sent: ${payloads}"
echo "  expected total datagrams: ${expected}"
pass "PASS: soak test"

# Clean up temporary files
rm -f "$log" "$appout"
