#!/usr/bin/env bash
# SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES. All rights reserved.
# SPDX-License-Identifier: Apache-2.0

set -euo pipefail
SCRIPT_DIR=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
# shellcheck source=/dev/null
source "${SCRIPT_DIR}/common.sh"

SEPARATOR="================================"

summary "${SEPARATOR}"
summary "Running All E2E tests"
summary "${SEPARATOR}"
summary ""

if command -v fuser >/dev/null 2>&1 && fuser "${NSTIGATOR_PORT}/udp" 2>/dev/null; then
  fuser -k "${NSTIGATOR_PORT}/udp" 2>/dev/null || true
  # Wait for port to be released with timeout
  for i in {1..10}; do
    if ! fuser "${NSTIGATOR_PORT}/udp" 2>/dev/null; then
      break
    fi
    sleep 0.1
  done
fi

failed=0
shopt -s nullglob
for t in "${SCRIPT_DIR}"/test_*.sh; do
  summary "==== $(basename "${t}") ===="
  if command -v fuser >/dev/null 2>&1; then
    fuser -k "${NSTIGATOR_PORT}/udp" 2>/dev/null || true
    sleep 0.3
  fi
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
