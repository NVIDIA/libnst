#!/bin/sh
# SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES. All rights reserved.
# SPDX-License-Identifier: Apache-2.0
# Fail if contract.json changed against a base revision without a contract_version change,
# or if the README tables are stale. Usage: check_contract_version.sh [BASE_REV]  (default origin/main)
set -eu
here=$(cd "$(dirname "$0")/.." && pwd)
base=${1:-origin/main}
rel=$(git -C "$here" rev-parse --show-prefix)
# The base must be a real commit: a shallow clone without it must fail loudly,
# not pass as "first introduction".
if ! git -C "$here" rev-parse --verify --quiet "$base^{commit}" >/dev/null; then
    echo "base revision '$base' is not available in this checkout (fetch it or pass another base)" >&2
    exit 2
fi
if git -C "$here" diff --quiet "$base" -- contract.json; then
    changed=0
else
    changed=1
fi
if [ "$changed" = 1 ]; then
    # No contract at the base (first introduction) counts as a version change.
    if git -C "$here" cat-file -e "$base:${rel}contract.json" 2>/dev/null; then
        old=$(git -C "$here" show "$base:${rel}contract.json" | python3 -c 'import json,sys;print(json.load(sys.stdin)["contract_version"])')
    else
        old=none
    fi
    new=$(python3 -c 'import json,sys;print(json.load(open(sys.argv[1]))["contract_version"])' "$here/contract.json")
    if [ "$old" = "$new" ]; then
        echo "contract.json changed but contract_version is still $new: bump it in the same change" >&2
        exit 1
    fi
fi
python3 "$here/scripts/gen_contract.py" check "$here/contract.json" "$here/README.md"
echo "contract check OK"
