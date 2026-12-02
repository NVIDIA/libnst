#!/usr/bin/env python3
# SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES. All rights reserved.
# SPDX-License-Identifier: Apache-2.0
"""Check that contract.json is well formed: required sections, the participant
interface as the one published interface (five properties, no method) with its
state mapping, valid D-Bus signatures, a version of the form MAJOR.MINOR, the settings objects and their
properties exactly those of the interfaces. Usage: contract_schema_test.py contract.json"""
import json
import re
import sys

VERSION = re.compile(r"^\d+\.\d+$")
BASIC = set("ybnqiuxtdsogh")


def _parse_one(sig, i):
    """Parse one complete D-Bus type starting at sig[i]; return the index after it or -1."""
    if i >= len(sig):
        return -1
    c = sig[i]
    if c in BASIC or c == "v":
        return i + 1
    if c == "a":
        if i + 1 < len(sig) and sig[i + 1] == "{":
            # dict entry: exactly two types, the key basic, then '}'
            j = i + 2
            if j >= len(sig) or sig[j] not in BASIC:
                return -1
            j = _parse_one(sig, j + 1)
            if j < 0 or j >= len(sig) or sig[j] != "}":
                return -1
            return j + 1
        return _parse_one(sig, i + 1)
    if c == "(":
        j = i + 1
        if j < len(sig) and sig[j] == ")":
            return -1  # empty struct
        while j < len(sig) and sig[j] != ")":
            j = _parse_one(sig, j)
            if j < 0:
                return -1
        return j + 1 if j < len(sig) else -1
    return -1


def valid_signature(sig):
    """True when sig is exactly one complete D-Bus type with balanced containers."""
    return bool(sig) and _parse_one(sig, 0) == len(sig)


# The validator is itself checked on every run: accepted and rejected forms.
for ok in ("s", "q", "t", "b", "a(uu)", "a{sv}", "av", "aas", "a(sa{sv})", "(ii)"):
    assert valid_signature(ok), ok
for bad in ("", "a(uu", "auu)", "auu", "a{vs}", "a{s}", "()", "ss", "x)", "a"):
    assert not valid_signature(bad), bad

with open(sys.argv[1]) as f:
    c = json.load(f)
problems = []

for key in ("contract_version", "dbus", "participant", "state_mapping", "settings", "truststore", "config"):
    if key not in c:
        problems.append(f"missing section {key}")
for gone in ("states", "properties"):
    if gone in c:
        problems.append(f"section {gone} belongs to the retired Gateway1 interface; the daemon publishes the participant interface only")
if problems:
    sys.exit("\n".join(problems))

IFACE = re.compile(r"^([A-Za-z_][A-Za-z0-9_]*\.)+[A-Za-z_][A-Za-z0-9_]*$")
if not VERSION.match(c["contract_version"]):
    problems.append(f"contract_version {c['contract_version']!r} is not MAJOR.MINOR")
for key in ("namespace", "interface", "default_path"):
    if not c["dbus"].get(key):
        problems.append(f"dbus.{key} missing")
if not c["dbus"]["default_path"].startswith("/"):
    problems.append("dbus.default_path must be an object path")
if not IFACE.match(c["dbus"].get("interface", "")):
    problems.append(f"dbus.interface {c['dbus'].get('interface')!r} is not a D-Bus interface name")

# The participant section: the one interface the daemon publishes, in the PDI's vocabulary. The interface name is
# fixed by phosphor-dbus-interfaces, so the contract must carry this spelling, not merely the same spelling twice.
PARTICIPANT_INTERFACE = "com.nvidia.Telemetry.Nst.Participant"
PARTICIPANT_STATES = {"Stopped", "Running", "Failed"}
PARTICIPANT_REASONS = {"None", "Disabled", "SettingsNotRead", "LibraryNotReady", "InvalidConfiguration", "TransportNotAllowed", "IngressUnavailable", "LibraryLost"}
# The five properties of the interface, named in the participant note so the contract text and the wire agree.
PARTICIPANT_PROPERTIES = ("Name", "Role", "State", "Reason", "Connected")
RETIRED_WORDS = ("Message", "Generation", "Apply(")  # dropped from the interface; a note that still names them is stale
RUNNER_STATES = ["Stopped", "Starting", "Ready", "Degraded"]  # the runner's internal names (runner/desired_state.hpp)
pa = c["participant"]
for key in ("interface", "source", "path", "name", "role", "note"):
    if not pa.get(key):
        problems.append(f"participant.{key} missing")
if not IFACE.match(pa.get("interface", "")):
    problems.append(f"participant.interface {pa.get('interface')!r} is not a D-Bus interface name")
if pa.get("interface") != PARTICIPANT_INTERFACE:
    problems.append(f"participant.interface {pa.get('interface')!r} is not the fixed {PARTICIPANT_INTERFACE}")
if pa.get("interface") != c["dbus"].get("interface"):
    problems.append("dbus.interface must be the participant interface: the daemon publishes nothing else")
if pa.get("name") != pa.get("name", "").lower() or " " in pa.get("name", ""):
    problems.append("participant.name must be a stable lower-case short name")
if pa.get("role") not in ("Gateway", "Producer"):
    problems.append(f"participant.role {pa.get('role')!r} is not Gateway or Producer")
if pa.get("role") == "Gateway" and pa.get("name") != "gateway":
    problems.append("participant.name of the gateway must be 'gateway'")
for prop in PARTICIPANT_PROPERTIES:
    if prop not in pa.get("note", ""):
        problems.append(f"participant.note must name the property {prop}")
for word in RETIRED_WORDS:
    if word in pa.get("note", ""):
        problems.append(f"participant.note names {word!r}, which is not on the interface")
if "no method" not in pa.get("note", ""):
    problems.append("participant.note must say the interface has no method")

mapping = c["state_mapping"]
if not mapping:
    problems.append("state_mapping must be non-empty")
for m in mapping:
    for key in ("runner_state", "condition", "participant_state", "reason", "connected"):
        if key not in m or m[key] in ("", None):
            problems.append(f"state_mapping row {m}: {key} missing")
    if "message" in m:
        problems.append(f"state_mapping row {m}: message is not a participant property any more")
    if m.get("runner_state") not in RUNNER_STATES:
        problems.append(f"state_mapping: runner_state {m.get('runner_state')!r} is not one of {RUNNER_STATES}")
    if m.get("participant_state") not in PARTICIPANT_STATES:
        problems.append(f"state_mapping: participant_state {m.get('participant_state')!r} is not one of {sorted(PARTICIPANT_STATES)}")
    if m.get("reason") not in PARTICIPANT_REASONS:
        problems.append(f"state_mapping: reason {m.get('reason')!r} is not in the Reason enum")
    if m.get("participant_state") == "Running" and m.get("reason") != "None":
        problems.append("state_mapping: Running must have reason None")
    if m.get("participant_state") != "Running" and m.get("reason") == "None":
        problems.append("state_mapping: only Running has reason None")
    if m.get("participant_state") != "Running" and m.get("connected") is not False:
        problems.append(f"state_mapping: {m.get('participant_state')} must have connected false")
mapped = {m["runner_state"] for m in mapping if "runner_state" in m}
for s in RUNNER_STATES:
    if s not in mapped:
        problems.append(f"state_mapping: no row for runner state {s}")
failed = {m["reason"] for m in mapping if m.get("participant_state") == "Failed"}
for required in ("InvalidConfiguration", "TransportNotAllowed"):
    if required not in failed:
        problems.append(f"state_mapping: no Failed row with reason {required} (Desired::malformed / transport_not_allowed)")
degraded = [m for m in mapping if m.get("runner_state") == "Degraded"]
if not any(m.get("participant_state") == "Failed" and m.get("reason") == "IngressUnavailable" for m in degraded):
    problems.append("state_mapping: no Degraded row reading Failed/IngressUnavailable (a start that could not bind the ingress)")
# A Degraded runner is never Running: every Degraded row is Failed with IngressUnavailable, LibraryLost or InvalidConfiguration
DEGRADED_REASONS = {"IngressUnavailable", "LibraryLost", "InvalidConfiguration"}
for m in degraded:
    if m.get("participant_state") != "Failed" or m.get("reason") not in DEGRADED_REASONS:
        problems.append(f"state_mapping: Degraded row {m.get('reason')!r} must read Failed with one of {sorted(DEGRADED_REASONS)}: a Degraded runner is never Running")
for required in DEGRADED_REASONS:
    if not any(m.get("reason") == required for m in degraded):
        problems.append(f"state_mapping: no Degraded row with reason {required}")
if any(m.get("runner_state") != "Degraded" and m.get("reason") == "LibraryLost" for m in mapping):
    problems.append("state_mapping: LibraryLost belongs to the runner's Degraded state only")
if any(m.get("runner_state") != "Degraded" and m.get("reason") == "IngressUnavailable" for m in mapping):
    problems.append("state_mapping: IngressUnavailable belongs to the runner's Degraded state only")

# The single root object of images built before the split is not read since 3.3 (its interface left
# phosphor-dbus-interfaces): the contract carries the channel objects only.
if "properties" in c["settings"]:
    problems.append("settings.properties describes the retired single root object; the daemon reads the channel objects only")
if "deprecated" in c["settings"].get("note", ""):
    problems.append("settings.note still describes the retired single root object")
# The channel objects: telemetry and actuation (every Manager) and ingress (the gateway's BMC), each under the root
# path and interface with a fixed suffix, with the properties of their phosphor-dbus-interfaces definitions.
OBJECTS = {
    "telemetry": ("/telemetry", ".Telemetry", ["Enabled", "Address", "Port", "Transport", "AllowedTransports"]),
    "actuation": ("/actuation", ".Actuation", ["Enabled", "Address", "Port", "Transport", "AllowedTransports"]),
    "ingress": ("/ingress", ".Ingress", ["Address", "Port", "TelemetryProtocol", "ActuationProtocol"]),
}
objects = c["settings"].get("objects", [])
onames = [o.get("name") for o in objects]
if onames != list(OBJECTS):
    problems.append(f"settings.objects {onames} are not {list(OBJECTS)}")
if not objects:
    problems.append("settings.objects missing")
for o in objects:
    exp = OBJECTS.get(o.get("name"))
    if not exp:
        continue
    if o.get("path_suffix") != exp[0] or o.get("interface_suffix") != exp[1]:
        problems.append(f"settings object {o['name']}: suffixes {o.get('path_suffix')!r} {o.get('interface_suffix')!r} are not {exp[0]!r} {exp[1]!r}")
    if not o.get("hosted"):
        problems.append(f"settings object {o['name']}: hosted missing")
    names = [p["name"] for p in o.get("properties", [])]
    if names != exp[2]:
        problems.append(f"settings object {o['name']}: properties {names} are not {exp[2]}")
    for p in o.get("properties", []):
        if not valid_signature(p.get("signature", "")) or not p.get("meaning"):
            problems.append(f"settings object {o['name']} property {p.get('name')}: bad signature or meaning missing")

keys = [k["key"] for k in c["config"]]
if len(keys) != len(set(keys)):
    problems.append("duplicate config keys")
# Retired keys: accepted and ignored by the parser; never also a live key, always with the contract they left in
for k in c.get("retired_config", []):
    if not re.match(r"^[a-z][a-z0-9_]*$", k.get("key", "")):
        problems.append(f"retired_config key {k.get('key')!r} is not snake_case")
    if k.get("key") in keys:
        problems.append(f"retired_config key {k.get('key')!r} is still a live config key")
    if not VERSION.match(k.get("retired_in", "")) or not k.get("meaning"):
        problems.append(f"retired_config key {k.get('key')}: retired_in (MAJOR.MINOR) or meaning missing")
if "dbus_interface" not in {k.get("key") for k in c.get("retired_config", [])}:
    problems.append("retired_config must list dbus_interface (retired with Gateway1 in 2.0, still in installed gateway.conf files)")
for k in c["config"]:
    if not re.match(r"^[a-z][a-z0-9_]*$", k["key"]):
        problems.append(f"config key {k['key']!r} is not snake_case")
    if "default" not in k or not k.get("meaning"):
        problems.append(f"config key {k['key']}: default or meaning missing")

if problems:
    sys.exit("\n".join(problems))
print(f"contract.json OK: version {c['contract_version']}, interface {pa['interface']} ({len(mapping)} mapping rows), {len(objects)} settings objects, {len(keys)} config keys")
