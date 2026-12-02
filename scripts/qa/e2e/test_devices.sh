#!/usr/bin/env bash
# SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES. All rights reserved.
# SPDX-License-Identifier: Apache-2.0

# Device identity on the wire: two devices with the same signed boundary sensor
# IDs, a composite manifest, an interval reading, a partial manifest for a late
# sensor (DispatchSensorManifest), and the manifest and telemetry after RemoveDevice.

set -euo pipefail
SCRIPT_DIR=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
# shellcheck source=/dev/null
source "${SCRIPT_DIR}/common.sh"

e2e_init devices

FIRST_URN=$(device_urn_hex "${NST_QA_IANA_ID}" 1 1)
SECOND_URN=$(device_urn_hex "${NST_QA_IANA_ID}" 1 2)
SHARED_IDS=(0x00000000 0xffffffff 0x80000000 0x7fffffff)

start_nstener_bg receiver --host 127.0.0.1 --port "${NSTIGATOR_PORT}"
receiverPid=${LAST_PID}
start_bg sender 15 "${NSTIGATOR}" devices --host 127.0.0.1 --port "${NSTIGATOR_PORT}"
wait_bg "${LAST_PID}" 0
wait_for_message receiver "first_instance_values(float64): 77.5" "${receiverPid}"
drain_and_stop "${receiverPid}"

expect_summary receiver "total payloads" "$(counter_of sender nstigator_devices_expected_total_payloads)"
expect_summary receiver "sensor payloads" "$(counter_of sender nstigator_devices_manifest_payloads)"
expect_summary receiver "timeseries payloads" "$(counter_of sender nstigator_devices_timeseries_payloads)"
expect_summary receiver "invalid payloads" 0

# The composite manifest names every shared sensor ID once per device.
expect_lines receiver "SensorManifest: $(counter_of sender nstigator_devices_full_manifest_sensors) sensor(s)"
for id in "${SHARED_IDS[@]}"; do
  expect_lines receiver "sensor_id=${id} device_urn=${FIRST_URN}" "sensor_id=${id} device_urn=${SECOND_URN}"
done
pass "PASS: the composite manifest keeps signed boundary sensor IDs apart by device URN"

# Each device's telemetry travels in its own timeseries, values identifying the device.
FIRST_TIMESERIES="Timeseries: 5 reading(s) device_urn=${FIRST_URN}"
SECOND_TIMESERIES="Timeseries: 4 reading(s) device_urn=${SECOND_URN}"
expect_lines receiver "${FIRST_TIMESERIES}" "${SECOND_TIMESERIES}"
# expect_timeseries_values HEADER VALUE...: require each value inside the block that HEADER opens.
expect_timeseries_values() {
  local header="$1" block value
  shift
  block=$(sed -n "/${header}/,/payload:/p" "$(log_of receiver)")
  for value in "$@"; do
    grep -qF -- "first_instance_values(float64): ${value}" <<<"${block}" || die "missing ${value} under '${header}'"
  done
  return 0
}
expect_timeseries_values "${FIRST_TIMESERIES}" 10.5 13.5
expect_timeseries_values "${SECOND_TIMESERIES}" 20.5 23.5
pass "PASS: each device's readings arrive in a timeseries tagged with its URN"

# Interval readings carry their uniform interval instead of per-value offsets.
expect_lines receiver "first_instance_values(float64): 1.25, 2.25, 3.25" "first_instance_interval_ms: 250"
pass "PASS: interval-mode readings carry interval_ms"

# DispatchSensorManifest sends only the late sensor, and only for its device.
partial=$(grep -A1 -F "SensorManifest: 1 sensor(s)" "$(log_of receiver)" | tail -1)
[[ "${partial}" == *"sensor_id=0x00000007 device_urn=${SECOND_URN}"* ]] || die "partial manifest held '${partial}'"
pass "PASS: DispatchSensorManifest announces only the requested sensor"

# After RemoveDevice the manifest and telemetry name only the remaining device.
final_manifest=$(sed -n "/SensorManifest: $(counter_of sender nstigator_devices_final_manifest_sensors) sensor(s)/,/payload:/p" "$(log_of receiver)")
[[ -n "${final_manifest}" ]] || die "missing the manifest sent after RemoveDevice"
if grep -qF "${FIRST_URN}" <<<"${final_manifest}"; then
  die "the manifest after RemoveDevice still names the removed device"
fi
grep -qF "sensor_id=0x00000007 device_urn=${SECOND_URN}" <<<"${final_manifest}" || die "the manifest after RemoveDevice lost the late sensor"
[[ $(count_lines receiver "device_urn=${FIRST_URN}") -eq $((${#SHARED_IDS[@]} + 2)) ]] || die "the removed device appeared after RemoveDevice"
expect_lines receiver "Timeseries: 1 reading(s) device_urn=${SECOND_URN}"
pass "PASS: RemoveDevice drops the device from later manifests and telemetry"
