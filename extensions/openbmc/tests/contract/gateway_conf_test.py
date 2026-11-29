#!/usr/bin/env python3
# SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES. All rights reserved.
# SPDX-License-Identifier: Apache-2.0
"""Check that data/gateway.conf lists exactly the contract's configuration keys
with their defaults, as commented "# key = default" lines, in the contract's
order. Usage: gateway_conf_test.py contract.json gateway.conf"""
import json
import re
import sys

KEY_LINE = re.compile(r"^# ([a-z][a-z0-9_]*) =(?: (.*))?$")

with open(sys.argv[1]) as f:
    contract = json.load(f)
# The contract writes the D-Bus defaults with the <namespace> placeholder.
ns = contract["dbus"]["namespace"]
expected = [(k["key"], k["default"].replace("<namespace>", ns)) for k in contract["config"]]
found = []
with open(sys.argv[2]) as f:
    for line in f:
        m = KEY_LINE.match(line.rstrip("\n"))
        if m:
            found.append((m.group(1), m.group(2) or ""))
problems = []
if [k for k, _ in found] != [k for k, _ in expected]:
    problems.append(f"keys in gateway.conf {[k for k, _ in found]} != contract {[k for k, _ in expected]}")
for (k, d), (fk, fd) in zip(expected, found):
    if k == fk and d != fd:
        problems.append(f"{k}: gateway.conf default {fd!r} != contract {d!r}")
if problems:
    sys.exit("\n".join(problems))
print(f"gateway.conf OK: {len(found)} keys match the contract")
