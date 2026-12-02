#!/usr/bin/env bash
# SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES. All rights reserved.
# SPDX-License-Identifier: Apache-2.0

set -euo pipefail
SCRIPT_DIR=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
# shellcheck source=/dev/null
source "${SCRIPT_DIR}/common.sh"

SEPARATOR="================================"

# Executables the QA scripts start; only these may be stopped when they hold a QA port.
QA_TOOLS=" nstener nstigator gateway actuate "

# A QA tool of this user that the QA scripts started (it inherited NST_QA_RUN from common.sh).
started_by_qa() {
  local pid="$1" name="$2"
  [[ -O "/proc/${pid}" && "${QA_TOOLS}" == *" ${name} "* ]] || return 1
  tr '\0' '\n' <"/proc/${pid}/environ" 2>/dev/null | grep -q '^NST_QA_RUN='
  return $?
}

# Stop leftover QA tools that still hold a QA port, UDP or TCP, so a stuck process
# cannot block the next test. Any other holder is reported, not killed.
free_qa_ports() {
  command -v fuser >/dev/null 2>&1 || return 0
  local port proto pid name i alive
  local stopped=()
  for port in "${NST_QA_PORTS[@]}"; do
    for proto in udp tcp; do
      for pid in $(fuser "${port}/${proto}" 2>/dev/null || true); do
        pid=${pid//[^0-9]/}
        [[ -n "${pid}" ]] || continue
        name=$(cat "/proc/${pid}/comm" 2>/dev/null) || continue
        if started_by_qa "${pid}" "${name}"; then
          kill -KILL "${pid}" 2>/dev/null && stopped+=("${pid}")
        else
          debug "WARNING: ${port}/${proto} is held by ${name} (pid ${pid}), which the QA scripts did not start; leaving it running"
        fi
      done
    done
  done
  # Wait for the stopped tools to exit with a timeout.
  for i in {1..10}; do
    alive=0
    for pid in "${stopped[@]}"; do
      kill -0 "${pid}" 2>/dev/null && alive=1
    done
    if [[ "${alive}" -eq 0 ]]; then
      break
    fi
    sleep 0.1
  done
  return 0
}

summary "${SEPARATOR}"
summary "Running All E2E tests"
summary "${SEPARATOR}"
summary ""

free_qa_ports

failed=0
shopt -s nullglob
for t in "${SCRIPT_DIR}"/test_*.sh; do
  summary "==== $(basename "${t}") ===="
  free_qa_ports
  if ! bash "${t}"; then
    failed=$((failed + 1))
  fi
done

if [[ "${failed}" -ne 0 ]]; then
  summary "${SEPARATOR}"
  fail "FAILED: ${failed} E2E test script(s)"
  summary "${SEPARATOR}"
  exit 1
fi
summary "${SEPARATOR}"
pass "All E2E tests passed."
summary "${SEPARATOR}"
