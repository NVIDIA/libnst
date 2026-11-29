#!/usr/bin/env python3
# SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES. All rights reserved.
# SPDX-License-Identifier: Apache-2.0
"""Compare the live D-Bus object of a running daemon with contract.json.

Usage: conformance.py contract.json BUSNAME PATH [--session]
The object carries the participant interface (contract dbus.interface) and no
other interface of the daemon's own. Fails when one of the five participant
properties is missing, has another type, is extra, when the interface carries
a method (it has none), when Name or Role differ from the contract, or when
State is not one of the three."""
import argparse
import json
import subprocess
import sys
import xml.etree.ElementTree as ET

# The participant interface as phosphor-dbus-interfaces defines it: fixed, not read from the contract.
PARTICIPANT_PROPERTIES = {"Name": "s", "Role": "s", "State": "s", "Reason": "s", "Connected": "b"}
PARTICIPANT_METHODS = set()  # the interface has no method
PARTICIPANT_STATES = {"Stopped", "Running", "Failed"}
STANDARD_INTERFACES = {"org.freedesktop.DBus.Introspectable", "org.freedesktop.DBus.Peer", "org.freedesktop.DBus.Properties"}

parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
parser.add_argument("contract", help="path to contract.json")
parser.add_argument("busname")
parser.add_argument("path", help="object path")
parser.add_argument("--session", action="store_true", help="use the session bus (busctl --user)")
opts = parser.parse_args()
contract_path, busname, path = opts.contract, opts.busname, opts.path
flag = "--user" if opts.session else "--system"
with open(contract_path) as f:
    contract = json.load(f)
iface_name = contract["dbus"]["interface"]
pa = contract["participant"]


def get(prop):
    out = subprocess.check_output(["busctl", flag, "get-property", busname, path, iface_name, prop], text=True).split(None, 1)
    return out[1].strip().strip('"') if len(out) == 2 else ""


xml = subprocess.check_output(["busctl", flag, "introspect", "--xml-interface", busname, path], text=True)
root = ET.fromstring(xml)
live = {}
methods = set()
extra_interfaces = []
for iface in root.iter("interface"):
    name = iface.get("name")
    if name == iface_name:
        for prop in iface.iter("property"):
            live[prop.get("name")] = prop.get("type")
        for method in iface.iter("method"):
            methods.add(method.get("name"))
    elif name not in STANDARD_INTERFACES:
        extra_interfaces.append(name)
if not live:
    sys.exit(f"interface {iface_name} not found on {busname} {path}")
problems = []
for name, sig in PARTICIPANT_PROPERTIES.items():
    if name not in live:
        problems.append(f"missing property {name}")
    elif live[name] != sig:
        problems.append(f"{name}: live type {live[name]} != {sig}")
for name in live:
    if name not in PARTICIPANT_PROPERTIES:
        problems.append(f"extra property {name} not in the participant interface")
for name in PARTICIPANT_METHODS - methods:
    problems.append(f"missing method {name}()")
for name in methods - PARTICIPANT_METHODS:
    problems.append(f"extra method {name}() on the participant interface, which has no method")
for name in extra_interfaces:
    problems.append(f"extra interface {name} on the object: the daemon publishes the participant interface only")
if get("Name") != pa["name"]:
    problems.append(f"Name live {get('Name')!r} != contract {pa['name']!r}")
role_value = f"{iface_name}.Role.{pa['role']}"
if get("Role") != role_value:
    problems.append(f"Role live {get('Role')!r} != {role_value!r}")
# The complete wire value, qualified by the interface name, as for Role: a bare member or another interface's enum fails.
state = get("State")
state_values = {f"{iface_name}.State.{name}" for name in PARTICIPANT_STATES}
if state not in state_values:
    problems.append(f"State {state!r} is not one of {sorted(state_values)}")
if problems:
    print("\n".join(problems), file=sys.stderr)
    sys.exit(1)
print(f"conformance OK: {iface_name}, {len(live)} properties, no method, Name {pa['name']}, Role {pa['role']}, State {state}")
