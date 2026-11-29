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

_zq_export_if_unset NSTIGATOR_PORT nstigator_port
_zq_export_if_unset NST_MIN_DATAGRAMS_PER_SEC nst_min_datagrams_per_sec
_zq_export_if_unset NST_NSTENER_DRAIN_SECONDS nst_nstener_drain_seconds
_zq_export_if_unset NST_LOSS_COUNT nst_loss_count
_zq_export_if_unset NST_LATENCY_COUNT nst_latency_count
_zq_export_if_unset NST_MAX_LATENCY_NS nst_max_latency_ns
_zq_export_if_unset NST_SOAK_SECONDS nst_soak_seconds
_zq_export_if_unset NST_SOAK_RATE nst_soak_rate
_zq_export_if_unset NST_SOAK_MANIFEST_EVERY nst_soak_manifest_every
_zq_export_if_unset NST_SOAK_MAX_RSS_KB nst_soak_max_rss_kb

# Binary names are fixed; optional NST_BIN_DIR prepends the directory.
NSTENER=nstener
NSTIGATOR=nstigator
if [[ -n "${NST_BIN_DIR:-}" ]]; then
  NSTENER="${NST_BIN_DIR%/}/nstener"
  NSTIGATOR="${NST_BIN_DIR%/}/nstigator"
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
export NSTENER NSTIGATOR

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
