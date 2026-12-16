#!/usr/bin/env bash
# SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES. All rights reserved.
# SPDX-License-Identifier: Apache-2.0

# Shared helpers for libnst QA E2E scripts.
set -euo pipefail

_LIBNST_QA_E2E_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"

if ! command -v yq >/dev/null 2>&1; then
  echo "error: yq is required to read qa-e2e-defaults.yaml (install: https://github.com/mikefarah/yq)" >&2
  exit 2
fi

NST_QA_CONFIG_FILE="${NST_QA_CONFIG:-}"
if [[ -z "${NST_QA_CONFIG_FILE}" ]]; then
  NST_QA_CONFIG_FILE="${_LIBNST_QA_E2E_DIR}/qa-e2e-defaults.yaml"
elif [[ "${NST_QA_CONFIG_FILE}" != /* ]]; then
  NST_QA_CONFIG_FILE="${_LIBNST_QA_E2E_DIR}/${NST_QA_CONFIG_FILE}"
fi

if [[ ! -f "${NST_QA_CONFIG_FILE}" ]]; then
  echo "error: QA config file not found: ${NST_QA_CONFIG_FILE}" >&2
  exit 2
fi

_zq_cfg_get() {
  local param_name="$1"
  yq -r ".$param_name" "${NST_QA_CONFIG_FILE}"
  return $?
}

# Apply YAML default only when the environment variable is unset (env wins).
_zq_export_if_unset() {
  local env_name="$1"
  local yaml_key="$2"
  declare -n _ref="$env_name"
  [[ -n "${!env_name+x}" ]] && return 0
  local val
  val=$(_zq_cfg_get "${yaml_key}")
  if [[ "${val}" == "null" ]]; then
    val=""
  fi
  _ref="${val}"
  export "${env_name}"
  return 0
}

_zq_require_port() {
  local name="$1"
  local value="$2"
  # Digit limit keeps oversized values from wrapping into range in shell arithmetic.
  if ! [[ "${value}" =~ ^[0-9]{1,5}$ ]] || ((10#${value} < 1 || 10#${value} > 65535)); then
    echo "error: ${name} must be a port in 1-65535, got '${value}'" >&2
    exit 2
  fi
  return 0
}

_zq_export_if_unset NSTIGATOR_PORT nstigator_port
_zq_require_port NSTIGATOR_PORT "${NSTIGATOR_PORT}"
_zq_export_if_unset NST_MIN_DATAGRAMS_PER_SEC nst_min_datagrams_per_sec
_zq_export_if_unset NST_THROUGHPUT_RATE nst_throughput_rate
_zq_export_if_unset NST_NSTENER_DRAIN_SECONDS nst_nstener_drain_seconds
_zq_export_if_unset NST_LOSS_COUNT nst_loss_count
_zq_export_if_unset NST_LATENCY_COUNT nst_latency_count
_zq_export_if_unset NST_LATENCY_RATE nst_latency_rate
_zq_export_if_unset NST_LATENCY_P99_NS nst_latency_p99_ns
_zq_export_if_unset NST_MAX_LATENCY_NS nst_max_latency_ns
_zq_export_if_unset NST_SOAK_SECONDS nst_soak_seconds
_zq_export_if_unset NST_SOAK_RATE nst_soak_rate
_zq_export_if_unset NST_SOAK_MANIFEST_EVERY nst_soak_manifest_every
_zq_export_if_unset NST_SOAK_MAX_RSS_KB nst_soak_max_rss_kb

# Derive a port from NSTIGATOR_PORT plus a YAML offset unless the environment sets it.
# A config file without the offset key (one copied from older defaults) gets DEFAULT_OFFSET.
_zq_export_port_if_unset() {
  local env_name="$1"
  local yaml_key="$2"
  local default_offset="$3"
  declare -n _port_ref="$env_name"
  if [[ -n "${!env_name+x}" ]]; then
    _zq_require_port "${env_name}" "${!env_name}"
    return 0
  fi
  local offset port
  offset=$(_zq_cfg_get "${yaml_key}")
  if [[ "${offset}" == "null" ]]; then
    offset="${default_offset}"
  fi
  if ! [[ "${offset}" =~ ^[0-9]{1,5}$ ]]; then
    echo "error: ${yaml_key} must be an integer from 0 to 99999, got '${offset}'" >&2
    exit 2
  fi
  port=$((10#${NSTIGATOR_PORT} + 10#${offset}))
  _zq_require_port "${env_name} (NSTIGATOR_PORT + ${yaml_key})" "${port}"
  _port_ref="${port}"
  export "${env_name}"
  return 0
}

_zq_export_port_if_unset NST_GATEWAY_UDP_PORT nst_gateway_udp_port_offset 1
_zq_export_port_if_unset NST_GATEWAY_TCP_PORT nst_gateway_tcp_port_offset 2
_zq_export_port_if_unset NST_QUIC_PORT nst_quic_port_offset 3
_zq_export_port_if_unset NST_ACTUATION_PORT nst_actuation_port_offset 4
NST_QA_PORTS=("${NSTIGATOR_PORT}" "${NST_GATEWAY_UDP_PORT}" "${NST_GATEWAY_TCP_PORT}" "${NST_QUIC_PORT}" "${NST_ACTUATION_PORT}")

# Binary names are fixed; optional NST_BIN_DIR prepends the directory.
NSTENER=nstener
NSTIGATOR=nstigator
GATEWAY=gateway
ACTUATE=actuate
if [[ -n "${NST_BIN_DIR:-}" ]]; then
  NSTENER="${NST_BIN_DIR%/}/nstener"
  NSTIGATOR="${NST_BIN_DIR%/}/nstigator"
  GATEWAY="${NST_BIN_DIR%/}/gateway"
  ACTUATE="${NST_BIN_DIR%/}/actuate"
  _bd="$(cd "${NST_BIN_DIR%/}" && pwd)"
  _lib_dir=""
  for _cand in "${_bd}/../lib" "${_bd}/.."; do
    if [[ -f "${_cand}/libnst.so.0" || -f "${_cand}/libnst.so" ]]; then
      _lib_dir="$(cd "${_cand}" && pwd)"
      break
    fi
  done
  if [[ -n "${_lib_dir}" ]]; then
    export LD_LIBRARY_PATH="${_lib_dir}${LD_LIBRARY_PATH:+:${LD_LIBRARY_PATH}}"
  fi
fi
export NSTENER NSTIGATOR GATEWAY ACTUATE

# Every process the QA scripts start inherits this marker, so run_all.sh can tell a
# leftover QA tool from a gateway or listener someone else runs on a QA port.
export NST_QA_RUN="${NST_QA_RUN:-$$}"

# Colors for QA E2E output (respect NO_COLOR; skip when stdout is not a TTY).
if [[ -z "${NO_COLOR:-}" ]] && [[ -t 1 ]]; then
  _NST_C_MAGENTA=$'\033[0;35m'
  _NST_C_GREEN=$'\033[0;32m'
  _NST_C_RED=$'\033[0;31m'
  _NST_C_GRAY=$'\033[0;90m'
  _NST_C_RESET=$'\033[0m'
else
  _NST_C_MAGENTA=
  _NST_C_GREEN=
  _NST_C_RED=
  _NST_C_GRAY=
  _NST_C_RESET=
fi

_zq_print() {
  local color="$1"
  local msg="$2"
  printf "%s%s%s\n" "${color}" "${msg}" "${_NST_C_RESET}"
  return 0
}
summary() { _zq_print "${_NST_C_MAGENTA}" "$*"; return 0; }
pass() { _zq_print "${_NST_C_GREEN}" "$*"; return 0; }
fail() { _zq_print "${_NST_C_RED}" "$*"; return 0; }
debug() { _zq_print "${_NST_C_GRAY}" "$*"; return 0; }

get_summary_int() {
  local key_sub="$1"
  local file="$2"
  grep "${key_sub}" "$file" 2>/dev/null | head -1 | awk '{print $NF}' | tr -d '\r' || true
  return $?
}

stop_nstener() {
  local zp=$1
  if [[ -z "${zp}" ]]; then
    return 0
  fi
  if kill -0 "$zp" 2>/dev/null; then
    if [[ -n "${NST_NSTENER_DRAIN_SECONDS:-}" ]]; then
      # Accept a positive integer or decimal (sleep supports fractional seconds,
      # e.g. the default 0.1); reject zero-valued and non-numeric input.
      if [[ "${NST_NSTENER_DRAIN_SECONDS}" =~ ^[0-9]+(\.[0-9]+)?$ ]] && ! [[ "${NST_NSTENER_DRAIN_SECONDS}" =~ ^0+(\.0+)?$ ]]; then
        sleep "${NST_NSTENER_DRAIN_SECONDS}"
      else
        debug "WARNING: skipping sleep for invalid NST_NSTENER_DRAIN_SECONDS='${NST_NSTENER_DRAIN_SECONDS}'"
      fi
    else
      debug "WARNING: skipping sleep because NST_NSTENER_DRAIN_SECONDS is not set"
    fi
    kill -INT "$zp" 2>/dev/null || true
    wait "$zp" 2>/dev/null || true
  fi
  sleep 0.3
  return 0
}

# ---------------------------------------------------------------------------
# Process harness for multi-process scripts. e2e_init NAME creates E2E_DIR for
# NAME.log files and reaps every start_bg process on exit.
# ---------------------------------------------------------------------------
E2E_NAME=""
E2E_DIR=""
E2E_PIDS=()
LAST_PID=""
BG_STATUS=0

e2e_init() {
  E2E_NAME="$1"
  E2E_DIR=$(mktemp -d)
  E2E_PIDS=()
  trap e2e_cleanup EXIT
  return 0
}

e2e_cleanup() {
  local pid
  for pid in "${E2E_PIDS[@]}"; do
    kill -INT "${pid}" 2>/dev/null || true
  done
  for pid in "${E2E_PIDS[@]}"; do
    wait "${pid}" 2>/dev/null || true
  done
  E2E_PIDS=()
  [[ -n "${E2E_DIR}" ]] && rm -rf "${E2E_DIR}"
  return 0
}

# Print every process log so a failed assertion carries its evidence.
die() {
  fail "FAIL: ${E2E_NAME}: $*"
  local file
  for file in "${E2E_DIR}"/*.log; do
    [[ -f "${file}" ]] || continue
    debug "---- $(basename "${file}") ----"
    cat "${file}"
  done
  exit 1
}

skip() {
  debug "SKIP: ${E2E_NAME}: $*"
  return 0
}

# start_bg LOG SECONDS COMMAND...: run COMMAND into E2E_DIR/LOG.log, bounded by
# timeout, which forwards SIGINT to it. Sets LAST_PID.
start_bg() {
  local name="$1" seconds="$2"
  shift 2
  : >"${E2E_DIR}/${name}.log"
  timeout --preserve-status --signal=INT --kill-after=2s "${seconds}s" "$@" >"${E2E_DIR}/${name}.log" 2>&1 &
  LAST_PID=$!
  E2E_PIDS+=("${LAST_PID}")
  return 0
}

# wait_bg PID EXPECTED: wait for a process to exit and require its exit status.
wait_bg() {
  local pid="$1" expected="$2" status=0
  wait "${pid}" || status=$?
  BG_STATUS=${status}
  if [[ "${status}" -ne "${expected}" ]]; then
    die "process ${pid} exited ${status}, expected ${expected}"
  fi
  return 0
}

# stop_bg PID [EXPECTED]: SIGINT a process and require its exit status (default 0).
stop_bg() {
  local pid="$1" expected="${2:-0}"
  kill -INT "${pid}" 2>/dev/null || true
  wait_bg "${pid}" "${expected}"
  return 0
}

log_of() {
  printf '%s/%s.log' "${E2E_DIR}" "$1"
  return 0
}

# wait_for_message LOG MESSAGE PID [SECONDS]: wait until LOG holds MESSAGE,
# failing early when PID exits first.
wait_for_message() {
  local file message pid seconds attempt
  file=$(log_of "$1")
  message="$2"
  pid="$3"
  seconds="${4:-5}"
  for ((attempt = 0; attempt < seconds * 20; ++attempt)); do
    if grep -qF -- "${message}" "${file}"; then
      return 0
    fi
    if ! kill -0 "${pid}" 2>/dev/null; then
      grep -qF -- "${message}" "${file}" && return 0
      break
    fi
    sleep 0.05
  done
  die "missing '${message}' in $(basename "${file}")"
}

# Let queued datagrams reach a receiver, then stop it and require a clean exit.
drain_and_stop() {
  sleep "${NST_NSTENER_DRAIN_SECONDS:-0.1}"
  stop_bg "$1"
  return 0
}

# Start nstener in the background as LOG and wait for it to bind or begin connecting.
start_nstener_bg() {
  local name="$1"
  shift
  start_bg "${name}" 60 "${NSTENER}" "$@"
  wait_for_message "${name}" "nstener " "${LAST_PID}"
  return 0
}

# Read a key=value counter printed by nstigator.
counter_of() {
  sed -n "s/^$2=//p" "$(log_of "$1")" | head -1
  return 0
}

# expect_summary LOG KEY EXPECTED: compare one nstener summary counter.
expect_summary() {
  local actual
  actual=$(get_summary_int "$2" "$(log_of "$1")")
  if [[ "${actual}" != "$3" ]]; then
    die "$1 $2: expected $3, got '${actual}'"
  fi
  return 0
}

# expect_summary_at_least LOG KEY MINIMUM
expect_summary_at_least() {
  local actual
  actual=$(get_summary_int "$2" "$(log_of "$1")")
  if ! [[ "${actual}" =~ ^[0-9]+$ ]] || ((actual < $3)); then
    die "$1 $2: expected at least $3, got '${actual}'"
  fi
  return 0
}

# expect_lines LOG NEEDLE...: require every fixed-string needle in LOG.
expect_lines() {
  local name="$1" needle
  shift
  for needle in "$@"; do
    grep -qF -- "${needle}" "$(log_of "${name}")" || die "missing '${needle}' in ${name}.log"
  done
  return 0
}

# Count LOG lines holding a fixed string.
count_lines() {
  grep -cF -- "$2" "$(log_of "$1")" || true
  return 0
}

require_tool() {
  command -v "$1" >/dev/null 2>&1 || die "$1 not found; set NST_BIN_DIR or PATH"
  return 0
}

# QUIC is compiled out when nstener does not offer it.
have_quic() {
  "${NSTENER}" --help 2>&1 | grep -qF 'udp|tcp|quic'
  return $?
}

have_ipv6_loopback() {
  [[ -r /proc/net/if_inet6 ]] && grep -q '^0\{31\}1 ' /proc/net/if_inet6
  return $?
}

# make_test_certs DIR: write ca.pem, server.{pem,key} for localhost and
# 127.0.0.1, client.{pem,key}, and an unrelated other-ca.pem. Returns 1 without openssl.
make_test_certs() {
  local dir="$1"
  command -v openssl >/dev/null 2>&1 || return 1
  mkdir -p "${dir}"
  # errexit is off inside a subshell tested by ||, so chain the steps; any failure (e.g.
  # OpenSSL 1.1 rejecting -copy_extensions) fails the function and callers skip.
  (
    cd "${dir}" &&
      openssl req -x509 -newkey rsa:2048 -nodes -keyout ca.key -out ca.pem -subj "/CN=NST QA CA" -days 1 &&
      openssl req -x509 -newkey rsa:2048 -nodes -keyout other-ca.key -out other-ca.pem -subj "/CN=NST QA Other CA" -days 1 &&
      openssl req -new -newkey rsa:2048 -nodes -keyout server.key -out server.csr -subj "/CN=localhost" \
        -addext "subjectAltName=DNS:localhost,IP:127.0.0.1" &&
      openssl x509 -req -in server.csr -CA ca.pem -CAkey ca.key -CAcreateserial -out server.pem -days 1 -copy_extensions copy &&
      openssl req -new -newkey rsa:2048 -nodes -keyout client.key -out client.csr -subj "/CN=nst-qa-client" &&
      openssl x509 -req -in client.csr -CA ca.pem -CAkey ca.key -CAcreateserial -out client.pem -days 1
  ) >"${dir}/openssl.out" 2>&1 || return 1
  return 0
}

# Percent-encode a URI query value, keeping only RFC 3986 unreserved bytes, as libnst does.
percent_encode() {
  local LC_ALL=C value="$1" out="" char i
  for ((i = 0; i < ${#value}; ++i)); do
    char="${value:i:1}"
    if [[ "${char}" == [A-Za-z0-9._~-] ]]; then
      out+="${char}"
    else
      out+=$(printf '%%%02X' "'${char}")
    fi
  done
  printf '%s' "${out}"
  return 0
}

# Little-endian hex of the low BYTES bytes of VALUE.
_le_hex() {
  local value="$1" bytes="$2" out="" i
  for ((i = 0; i < bytes; ++i)); do
    out+=$(printf '%02x' $(((value >> (8 * i)) & 0xff)))
  done
  printf '%s' "${out}"
  return 0
}

# device_urn_hex IANA SCHEMA DEVICE: the 32 hex digits nstener and actuate print
# for the DeviceURN libnst packs from AddDevice(IANA, SCHEMA, DEVICE).
device_urn_hex() {
  local iana="$1" schema="$2" device="$3"
  _le_hex "${iana}" 4
  _le_hex $((((schema >> 20) << 24) | 0x800000 | (schema & 0xfffff))) 4
  _le_hex $((((device >> 6) << 8) | 0x80 | (device & 0x3f))) 8
  return 0
}

# The IANA enterprise number nstigator registers its devices under (NVIDIA).
NST_QA_IANA_ID=5703

# Fill CORRECTNESS_HAYSTACK with the nstener lines that nstigator correctness must produce.
correctness_haystack() {
  CORRECTNESS_HAYSTACK=(
    "SensorManifest: 10 sensor(s)"
    "Timeseries: 10 reading(s)"
    "InstanceReadingsArrayInt16"
    "InstanceReadingsArrayUint16"
    "InstanceReadingsArrayInt32"
    "InstanceReadingsArrayUint32"
    "InstanceReadingsArrayInt64"
    "InstanceReadingsArrayUint64"
    "InstanceReadingsArrayFloat32"
    "InstanceReadingsArrayFloat64"
    "InstanceReadingsArrayByte"
    "InstanceReadingsArrayBool"
    "Snapshots: 1 snapshot(s)"
    "window (int16)"
    "window (uint16)"
    "iana_id=12345")
  local value v
  # Add the values for each sensor for all five dispatches.
  for value in {0..4}; do
    v=$((value - 1000))
    CORRECTNESS_HAYSTACK+=("value=int16:${v}")
    v=$((value + 3000))
    CORRECTNESS_HAYSTACK+=("value=uint16:${v}")
    v=$((value - 100000))
    CORRECTNESS_HAYSTACK+=("value=int32:${v}")
    v=$((value + 100000))
    CORRECTNESS_HAYSTACK+=("value=uint32:${v}")
    v="$((value + 1)).5"
    CORRECTNESS_HAYSTACK+=("value=float32:${v}")
    v="$((value + 200)).1"
    CORRECTNESS_HAYSTACK+=("value=float64:${v}")
    CORRECTNESS_HAYSTACK+=("first_instance_values(float64): ${v}")
    v=$((value + 100))
    CORRECTNESS_HAYSTACK+=("value=byte:${v}")
    v=$((value - 5000000000))
    CORRECTNESS_HAYSTACK+=("value=int64:${v}")
    v=$((value + 5000000000))
    CORRECTNESS_HAYSTACK+=("value=uint64:${v}")
  done
  # Add the values for the boolean sensors. (They repeat every-other dispatch.)
  for value in "true" "false"; do
    CORRECTNESS_HAYSTACK+=("value=bool:${value}")
  done
  return 0
}
