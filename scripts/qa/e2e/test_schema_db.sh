#!/usr/bin/env bash
# SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES. All rights reserved.
# SPDX-License-Identifier: Apache-2.0

# The shipped sensor schema database resolves a sensor by instance and name,
# and libnst streams it under the database's sensor ID and type.

set -euo pipefail
SCRIPT_DIR=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
# shellcheck source=/dev/null
source "${SCRIPT_DIR}/common.sh"

e2e_init schema_db

# NST_SCHEMA_DB overrides; otherwise use the install tree (share/libnst) or the source tree (schema_db).
database="${NST_SCHEMA_DB:-}"
if [[ -z "${database}" ]]; then
  for candidate in "${SCRIPT_DIR}/../../../nvidia-5703.bin" "${SCRIPT_DIR}/../../../schema_db/nvidia-5703.bin"; do
    if [[ -f "${candidate}" ]]; then
      database="${candidate}"
      break
    fi
  done
fi
[[ -f "${database}" ]] || die "nvidia-5703.bin not found; set NST_SCHEMA_DB"
# The authored JSON the database was compiled from gives the expected IDs and types independently of libnst.
DATABASE_JSON="${NST_SCHEMA_DB_JSON:-${database%.bin}.json}"
[[ -f "${DATABASE_JSON}" ]] || die "${DATABASE_JSON} not found; set NST_SCHEMA_DB_JSON"

schema_json() {
  yq -p json -o yaml "$1" "${DATABASE_JSON}"
  return 0
}

# expected_sensor INSTANCE SENSOR: print "ID TYPE" from the JSON as SensorIdBase + IdOffset
# and the SensorSpec type, resolving a child instance through its parent schema's ChildDevices.
# shortcut: one level of child instances, enough for the fixtures below; walk the '/' path for nested ones.
expected_sensor() {
  local base offset type
  export INSTANCE="$1" SENSOR="$2"
  export ROOT_SCHEMA COMPONENT SCHEMA SPEC
  ROOT_SCHEMA=$(schema_json '.Instances[0].SchemaId')
  if [[ -z "${INSTANCE}" ]]; then
    base=$(schema_json '.Instances[0].SensorIdBase')
    SCHEMA=${ROOT_SCHEMA}
  else
    base=$(schema_json '.Instances[0].ChildInstances[] | select(.InstanceId == strenv(INSTANCE)) | .SensorIdBase')
    COMPONENT=$(schema_json '.Instances[0].ChildInstances[] | select(.InstanceId == strenv(INSTANCE)) | .ComponentId')
    SCHEMA=$(schema_json '.DeviceSchemas[] | select(.Id == env(ROOT_SCHEMA)) | .ChildDevices[] | select(.Id == strenv(COMPONENT)) | .SchemaId')
  fi
  offset=$(schema_json '.DeviceSchemas[] | select(.Id == env(SCHEMA)) | .Sensors[] | select(.Name == strenv(SENSOR)) | .IdOffset')
  SPEC=$(schema_json '.DeviceSchemas[] | select(.Id == env(SCHEMA)) | .Sensors[] | select(.Name == strenv(SENSOR)) | .SensorSpec')
  type=$(schema_json '.SensorSpecs[] | select(.Id == env(SPEC)) | .Type')
  if ! [[ "${base}" =~ ^[0-9]+$ && "${offset}" =~ ^[0-9]+$ && -n "${type}" ]]; then
    die "${DATABASE_JSON} has no sensor '${SENSOR}' at instance '${INSTANCE}'"
  fi
  printf '0x%08x %s\n' $((base + offset)) "${type}"
  return 0
}

HMC_URN=$(device_urn_hex "${NST_QA_IANA_ID}" 393473 1)
# INSTANCE:SENSOR, where an empty instance selects the root device's own sensors.
for lookup in "GPU_1:temp" ":total_gpu_power"; do
  instance="${lookup%%:*}"
  sensor="${lookup#*:}"
  expectation=$(expected_sensor "${instance}" "${sensor}")
  read -r expectedId expectedType <<<"${expectation}"
  start_nstener_bg receiver --host 127.0.0.1 --port "${NSTIGATOR_PORT}"
  receiverPid=${LAST_PID}
  start_bg sender 15 "${NSTIGATOR}" schema --schema-db "${database}" --instance "${instance}" --sensor "${sensor}" \
    --host 127.0.0.1 --port "${NSTIGATOR_PORT}"
  wait_bg "${LAST_PID}" 0
  # libnst's resolution must match the authored mapping before its traffic is checked.
  sensorId=$(counter_of sender nstigator_schema_sensor_id)
  [[ "${sensorId}" == "${expectedId}" ]] || die "FindSensor resolved '${instance}/${sensor}' to '${sensorId}', expected ${expectedId}"
  wait_for_message receiver "Reading [0] sensor_id=${expectedId}" "${receiverPid}"
  drain_and_stop "${receiverPid}"
  expect_lines receiver "Sensor [0] sensor_id=${expectedId} device_urn=${HMC_URN}" "Timeseries: 1 reading(s) device_urn=${HMC_URN}" \
    "(InstanceReadingsArray${expectedType^})"
  expect_summary receiver "sensor payloads" 1
  expect_summary receiver "timeseries payloads" 1
  expect_summary receiver "invalid payloads" 0
  jsonBytes=$(counter_of sender nstigator_schema_manifest_json_bytes)
  if ! [[ "${jsonBytes}" =~ ^[1-9][0-9]*$ ]]; then
    die "the Redfish sensor manifest JSON is empty"
  fi
  pass "PASS: schema database resolves '${instance:-(root)}/${sensor}' to ${expectedType} sensor ${expectedId} and libnst streams it"
done

# An unknown sensor is reported instead of streaming an unresolved ID.
status=0
"${NSTIGATOR}" schema --schema-db "${database}" --instance GPU_1 --sensor no_such_sensor \
  --host 127.0.0.1 --port "${NSTIGATOR_PORT}" >"$(log_of unknown)" 2>&1 || status=$?
[[ "${status}" -ne 0 ]] || die "nstigator streamed an unknown schema sensor"
expect_lines unknown "no active sensor 'no_such_sensor' at instance 'GPU_1'"
pass "PASS: an unknown schema sensor is rejected"
