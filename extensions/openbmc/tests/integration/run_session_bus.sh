#!/bin/sh
# SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES. All rights reserved.
# SPDX-License-Identifier: Apache-2.0
# Integration: the real daemon on a private session bus with a fake settings
# service hosting the channel objects (telemetry, actuation and ingress under
# the root path; fake_settings.py "split"). Checks the published object against
# contract.json (the participant interface and nothing else), then unreadable
# settings at start -> enable with no certificate
# authority (Failed/InvalidConfiguration) -> the Truststore appears with a CA
# (fake_truststore.py) -> port change -> burst -> failed read retried ->
# idempotent write -> ingress port busy (Failed/IngressUnavailable, clears on
# the retry) -> Transport UDP and QUICDatagram not supported -> QUIC stream with
# actuation -> CA installed and deleted, the last CA deleted and installed
# again, failed reads, three CAs, rotation, replace -> telemetry off -> both
# off -> SIGTERM -> a retired extra_ca_file line and no Truststore configured in
# fresh daemons -> the ingress object winning over gateway.conf and handing back
# -> a fresh daemon against a settings service without a telemetry object
# (fake_settings.py "no-telemetry"): a failed read, nothing applied, retried,
# read when the object appears -> the client certificate in a fresh daemon:
# none, installed, written again, replaced, deleted.
# The state is read through the participant interface: State (Stopped, Running,
# Failed), Reason and Connected; the interface has no method and no other
# property. The egress URI and the runner's reason are read from the daemon's
# log (journal); each new trust bundle is a new instance, counted by the
# runner's "ready: egress" journal line. Exit 77 = skipped (tools missing).
# Usage: run_session_bus.sh /path/to/nst-gateway-openbmc /path/to/contract.json [EMULATOR...]
# Any further arguments prefix the daemon command (CMAKE_CROSSCOMPILING_EMULATOR).
set -eu
DAEMON=$1
CONTRACT=$2
shift 2
HERE=$(cd "$(dirname "$0")" && pwd)
for tool in dbus-run-session busctl python3 openssl; do
    command -v "$tool" >/dev/null 2>&1 || { echo "skip: $tool not found"; exit 77; }
done
python3 -c "import dbus, dbus.mainloop.glib, gi" 2>/dev/null || { echo "skip: python3-dbus / gi not available"; exit 77; }

if [ -z "${NST_IN_SESSION:-}" ]; then
    export NST_IN_SESSION=1
    exec dbus-run-session -- "$0" "$DAEMON" "$CONTRACT" "$@"
fi

NS=$(python3 -c 'import json,sys;c=json.load(open(sys.argv[1]));print(c["dbus"]["namespace"])' "$CONTRACT")
IFACE=$(python3 -c 'import json,sys;c=json.load(open(sys.argv[1]));print(c["dbus"]["interface"])' "$CONTRACT")
OBJ=$(python3 -c 'import json,sys;c=json.load(open(sys.argv[1]));print(c["dbus"]["default_path"])' "$CONTRACT")
SETTINGS_BUS=xyz.openbmc_project.Settings
SETTINGS_PATH=/xyz/openbmc_project/telemetry/nst
SETTINGS_IFACE=xyz.openbmc_project.Telemetry.Nst
# the channel objects hang under the root path and interface (gateway.conf keys) with fixed suffixes
T_PATH=$SETTINGS_PATH/telemetry; T_IFACE=$SETTINGS_IFACE.Telemetry
A_PATH=$SETTINGS_PATH/actuation; A_IFACE=$SETTINGS_IFACE.Actuation
I_PATH=$SETTINGS_PATH/ingress;   I_IFACE=$SETTINGS_IFACE.Ingress
TRUST_BUS=test.nst.Truststore
TRUST_PATH=/test/nst/truststore
TMP=$(mktemp -d)
# Cleanup runs on EXIT and kills only what was started; an early failure must
# still remove the directory. A SIGINT or SIGTERM to this shell (dash does not
# run the EXIT trap for a signal) exits through it with the conventional code.
trap 'for p in "${FAKE:-}" "${TFAKE:-}" "${DPID:-}" "${NPID:-}" "${HOLD:-}"; do [ -n "$p" ] && kill "$p" 2>/dev/null || true; done; rm -rf "$TMP"' EXIT
trap 'exit 130' INT
trap 'exit 143' TERM

# A private notification socket stands in for systemd, so READY=1 and
# STOPPING=1 are asserted, not assumed (the unit is Type=notify). The socket
# lives in the abstract namespace ("@name", as sd_notify reads it): its name
# never exceeds sun_path, whatever TMPDIR is, and nothing is left on disk.
NOTIFY_NAME="nst-gateway-test-$$-$(date +%s)"
export NOTIFY_SOCKET="@$NOTIFY_NAME"
# The helper polls with a timeout and leaves when its parent (this shell) is
# gone, so a SIGKILL of the test (CTest timeout) does not orphan a process
# blocked in recv().
python3 - "$NOTIFY_NAME" "$TMP/notify.log" "$TMP/notify.ready" <<'PY' &
import os, socket, sys
parent = os.getppid()
s = socket.socket(socket.AF_UNIX, socket.SOCK_DGRAM)
s.bind("\0" + sys.argv[1])
s.settimeout(0.2)
open(sys.argv[3], "w").close()
with open(sys.argv[2], "a", buffering=1) as out:
    while os.getppid() == parent:
        try:
            data = s.recv(4096).decode(errors="replace")
        except socket.timeout:
            continue
        out.write(data.replace("\n", " ").strip() + "\n")
PY
NPID=$!
for _ in $(seq 1 50); do [ -e "$TMP/notify.ready" ] && break; sleep 0.1; done
[ -e "$TMP/notify.ready" ] || { echo "notify socket not created"; exit 1; }

python3 "$HERE/fake_settings.py" "$SETTINGS_BUS" "$SETTINGS_PATH" "$SETTINGS_IFACE" split > "$TMP/fake.log" 2>&1 &
FAKE=$!
for _ in $(seq 1 20); do grep -q ready "$TMP/fake.log" 2>/dev/null && break; sleep 0.3; done
grep -q ready "$TMP/fake.log" || { cat "$TMP/fake.log"; echo "fake settings did not start"; exit 1; }

cat > "$TMP/gateway.conf" <<CONF
bus = session
udp_bind = 127.0.0.1
udp_port = 47771
truststore_busname = $TRUST_BUS
truststore_path = $TRUST_PATH
bundle_dir = $TMP/run
log_level = debug
CONF
# Three throwaway certificate authorities for the Truststore steps.
for n in 1 2 3; do
    openssl req -x509 -newkey ec -pkeyopt ec_paramgen_curve:prime256v1 -nodes -days 1 -subj "/CN=nst-test-ca-$n" \
        -keyout "$TMP/ca$n.key" -out "$TMP/ca$n.pem" >/dev/null 2>&1 || { echo "openssl could not create a test CA"; exit 1; }
done
prop() { busctl --user get-property "$NS" "$OBJ" "$IFACE" "$1" | sed 's/^[^ ]* //' | tr -d '"'; }
state() { prop State | sed 's/.*\.//'; }    # the enum member: Stopped, Running, Failed
reason() { prop Reason | sed 's/.*\.//'; }  # the enum member: None, Disabled, SettingsNotRead, ...
# The egress URI is not a participant property: the runner's "ready: egress quic://..." journal line names it.
egress() { grep -oE 'ready: egress quic://[^ :,]+:[0-9]+' "$TMP/daemon.log" 2>/dev/null | tail -n 1 | sed 's/^ready: egress //'; }
# The runner's reason for a stop or a failure is journal text too ("stopped: <reason>", "start: <detail>").
runner_said() { grep -q -- "$1" "$TMP/daemon.log" 2>/dev/null; }
expect() { s=$(state); [ "$s" = "$1" ] || { echo "expected State $1, got $s ($(reason))"; cat "$TMP/daemon.log"; exit 1; }; echo "State = $s, Reason $(reason), Connected $(prop Connected) ($2)"; }
expect_reason() { r=$(reason); [ "$r" = "$1" ] || { echo "expected Reason $1, got $r"; cat "$TMP/daemon.log"; exit 1; }; }
wait_state() { for _ in $(seq 1 50); do [ "$(state)" = "$1" ] && return 0; sleep 0.1; done; return 1; }
wait_reason() { for _ in $(seq 1 "${2:-50}"); do [ "$(reason)" = "$1" ] && return 0; sleep 0.1; done; return 1; }
wait_egress() { for _ in $(seq 1 50); do [ "$(state)" = Running ] && [ "$(egress)" = "$1" ] && return 0; sleep 0.1; done; return 1; }
# The interface carries no method: a call must be refused as unknown.
expect_no_method() { out=$(busctl --user call "$NS" "$OBJ" "$IFACE" "$1" 2>&1) && { echo "method $1 must not exist on the participant interface"; exit 1; }; echo "$out" | grep -q "UnknownMethod\|Unknown method" || { echo "method $1: expected UnknownMethod, got: $out"; exit 1; }; }
# A write in the vocabulary of the two switches, routed to the channel object that holds it: the egress and its
# switch on the telemetry object, ActuationEnabled as the actuation object's Enabled.
set_setting() {
    case "$1" in
    ActuationEnabled) shift; busctl --user set-property "$SETTINGS_BUS" "$A_PATH" "$A_IFACE" Enabled "$@" ;;
    *) busctl --user set-property "$SETTINGS_BUS" "$T_PATH" "$T_IFACE" "$@" ;;
    esac
}
set_ingress() { busctl --user set-property "$SETTINGS_BUS" "$I_PATH" "$I_IFACE" "$@"; }
# test-only controls of fake_settings.py (FailGetAll, Invalidate, SetMany), on the telemetry object
fake_call() { busctl --user call "$SETTINGS_BUS" "$T_PATH" org.nst.test.FakeSettings "$@"; }
notified() { grep -q "$1" "$TMP/notify.log" 2>/dev/null; }

# 0. startup with a settings object that cannot be read: the first two GetAll fail (the startup read and the one a
#    signal triggers). The daemon stays Stopped/SettingsNotRead, sends no READY=1, and never applies the partial
#    snapshot a PropertiesChanged carries before the first complete read; the retry timer (2 s; the second failure,
#    while that retry is pending, does not push it back) reads it in the end.
fake_call FailGetAll u 2
"$@" "$DAEMON" "$TMP/gateway.conf" > "$TMP/daemon.log" 2>&1 &
DPID=$!
for _ in $(seq 1 30); do busctl --user get-property "$NS" "$OBJ" "$IFACE" State >/dev/null 2>&1 && break; sleep 0.2; done
expect Stopped "startup, settings object not readable"; expect_reason SettingsNotRead
for _ in $(seq 1 30); do runner_said "settings object unavailable" && break; sleep 0.1; done
runner_said "settings object unavailable" || { echo "the journal should say the settings object is unavailable"; cat "$TMP/daemon.log"; exit 1; }
runner_said "GetAll on $T_PATH" || { echo "the failed read should name the telemetry object"; cat "$TMP/daemon.log"; exit 1; }
[ "$(prop Name)" = "gateway" ] || { echo "Name should be gateway, got $(prop Name)"; exit 1; }
[ "$(prop Connected)" = false ] || { echo "Connected should be false while Stopped"; exit 1; }
# the retired names are gone from the wire: no Message, no Generation, no Apply()
busctl --user get-property "$NS" "$OBJ" "$IFACE" Message >/dev/null 2>&1 && { echo "property Message must not exist"; exit 1; }
busctl --user get-property "$NS" "$OBJ" "$IFACE" Generation >/dev/null 2>&1 && { echo "property Generation must not exist"; exit 1; }
expect_no_method Apply
echo "wire shape: five properties, no Message, no Generation, no Apply()"
set_setting Enabled b true  # a signal with one property, before any complete read
for _ in $(seq 1 30); do grep -q "settings changed before the first complete read" "$TMP/daemon.log" 2>/dev/null && break; sleep 0.1; done
grep -q "settings changed before the first complete read" "$TMP/daemon.log" || { echo "the signal before the first read did not trigger a GetAll"; cat "$TMP/daemon.log"; exit 1; }
sleep 0.5 # longer than the settle time: a partial apply would have published Stopped and READY=1 by now
expect Stopped "signal before the first complete read: kept, not applied"; expect_reason SettingsNotRead
notified "READY=1" && { echo "READY=1 sent before any complete settings read"; cat "$TMP/daemon.log"; cat "$TMP/notify.log"; exit 1; }
for _ in $(seq 1 100); do notified "READY=1" && break; sleep 0.1; done
notified "READY=1" || { echo "daemon did not send READY=1 to NOTIFY_SOCKET after the read retry"; cat "$TMP/daemon.log"; cat "$TMP/notify.log" 2>/dev/null; exit 1; }
echo "systemd READY=1 received after the retried read"
# Enabled true with no Address is a stored configuration that cannot run: Failed/InvalidConfiguration; the reason is journal text
expect Failed "first complete read: Enabled true, no Address"; expect_reason InvalidConfiguration
runner_said "Address is empty" || { echo "the journal should carry the runner's reason (Address is empty)"; cat "$TMP/daemon.log"; exit 1; }
python3 "$HERE/../contract/conformance.py" "$CONTRACT" "$NS" "$OBJ" --session

# 1. a collector address and port on the QUIC stream (Enabled is already true), with the Truststore CA of step 1b
#    -> Running: the library accepted the
#    configuration and the ingress is bound (the journal names the egress and the ingress). Transport, Address and
#    Port are three writes: the settle time makes them one apply. Nothing listens on the collector port: the library
#    connects in the background, the instance is Running with Connected false (the egress is retried).
set_setting Transport s "$T_IFACE.Transport.QUICStream"
set_setting Address s "127.0.0.1"
set_setting Port q 9
bundle() { grep -o "trust: $TMP/run/trust-[0-9a-f]*\.pem" "$TMP/daemon.log" | tail -n 1 | sed 's/^trust: //'; }
starts() { grep -c "ready: egress" "$TMP/daemon.log" 2>/dev/null || true; } # one line per instance the runner started
wait_started_after() { for _ in $(seq 1 50); do [ "$(starts)" -gt "$1" ] && [ "$(state)" = Running ] && return 0; sleep 0.1; done; return 1; }
no_ca() { grep -c "no certificate authority for the quic:// collector" "$TMP/daemon.log" 2>/dev/null || true; }
unavailable() { grep -c "not started: Truststore $TRUST_BUS $TRUST_PATH unavailable" "$TMP/daemon.log" 2>/dev/null || true; }
# 1a. no Truststore service yet -> no certificate authority for the collector: Failed/InvalidConfiguration (it
#     already was, for the missing Address), the reason names the unavailable Truststore, no bundle and no instance
for _ in $(seq 1 50); do [ "$(unavailable)" -gt 0 ] && break; sleep 0.1; done
[ "$(unavailable)" -gt 0 ] || { echo "the journal should name the unavailable Truststore"; cat "$TMP/daemon.log"; exit 1; }
expect Failed "QUIC collector with no certificate authority"; expect_reason InvalidConfiguration
[ "$(starts)" = 0 ] || { echo "no instance may start without a certificate authority"; cat "$TMP/daemon.log"; exit 1; }
[ "$(prop Connected)" = false ] || { echo "Connected should be false while Failed"; exit 1; }
ls "$TMP/run"/trust-*.pem >/dev/null 2>&1 && { echo "a trust bundle was written although no Truststore exists yet"; ls -la "$TMP/run"; exit 1; }
echo "no certificate authority: Failed/InvalidConfiguration"
# 1b. the Truststore appears with one CA -> re-applied from NameOwnerChanged: a bundle holding that CA, Running
python3 "$HERE/fake_truststore.py" "$TRUST_BUS" "$TRUST_PATH" "$TMP/ca1.pem" > "$TMP/trust.log" 2>&1 &
TFAKE=$!
for _ in $(seq 1 20); do grep -q ready "$TMP/trust.log" 2>/dev/null && break; sleep 0.3; done
grep -q ready "$TMP/trust.log" || { cat "$TMP/trust.log"; echo "fake truststore did not start"; exit 1; }
wait_egress "quic://127.0.0.1:9" || true
expect Running "after enable with a QUIC stream endpoint and the Truststore CA"; expect_reason None
B1=$(bundle)
[ -n "$B1" ] && cmp -s "$B1" "$TMP/ca1.pem" || { echo "trust bundle '$B1' does not hold exactly the installed CA"; cat "$TMP/daemon.log"; exit 1; }
echo "trust bundle $B1 holds the Truststore CA"
[ "$(egress)" = "quic://127.0.0.1:9" ] || { echo "the journal should name the egress quic://127.0.0.1:9, got '$(egress)'"; cat "$TMP/daemon.log"; exit 1; }
[ "$(prop Connected)" = false ] || { echo "Connected should be false with no collector listening"; exit 1; }
grep -q "udp ingress 127.0.0.1:47771" "$TMP/daemon.log" || { echo "daemon did not bind the UDP ingress 127.0.0.1:47771"; cat "$TMP/daemon.log"; exit 1; }
grep -q "ingress 127.0.0.1:47771 from gateway.conf" "$TMP/daemon.log" || { echo "the journal should say the ingress came from gateway.conf (the ingress object is at its defaults)"; cat "$TMP/daemon.log"; exit 1; }
grep -q "tcp ingress" "$TMP/daemon.log" && { echo "TCP actuation ingress opened although ActuationEnabled is false"; exit 1; }
ss -lun 2>/dev/null | grep -q ":47771 " && echo "udp 47771 bound" || echo "note: ss did not show the port (container?)"

# 2. endpoint change -> recreated: Running again with the new egress in the journal
set_setting Port q 19
# poll for the applied change (the ready line names the new endpoint), not a fixed sleep
wait_egress "quic://127.0.0.1:19" || true
expect Running "after endpoint change"
[ "$(egress)" = "quic://127.0.0.1:19" ] || { echo "egress wrong after change: '$(egress)'"; cat "$TMP/daemon.log"; exit 1; }

# 2b. several writes in quick succession (the Redfish layer turns one PATCH into N property writes) -> ONE apply
#     after the settle time: the daemon logs one apply and the last value wins. The three writes go through
#     one fake-service call so that no pause between them (three busctl processes) can exceed the settle time and
#     let an intermediate value apply; the fake emits one PropertiesChanged per write, back to back.
A0=$(grep -c "gateway: ready" "$TMP/daemon.log")
fake_call SetMany 'a{sv}' 3 Transport s "$T_IFACE.Transport.QUICStream" Address s "127.0.0.1" Port q 49
wait_egress "quic://127.0.0.1:49" || true
expect Running "after a burst of three endpoint writes"
sleep 0.5 # past the settle time: a second apply would have landed by now
A1=$(grep -c "gateway: ready" "$TMP/daemon.log")
[ "$A1" = $((A0 + 1)) ] || { echo "a burst of three writes must be one apply (ready lines $A0 -> $A1)"; cat "$TMP/daemon.log"; exit 1; }
[ "$(egress)" = "quic://127.0.0.1:49" ] || { echo "egress wrong after burst: '$(egress)'"; cat "$TMP/daemon.log"; exit 1; }
echo "burst of three writes applied once"

# 2c. a GetAll that fails AFTER a successful read is read again on the retry timer (2 s), not only re-applied:
#     the fake fails the next GetAll, then announces the port as invalidated (no value in the signal), which
#     makes the daemon ask for it; the failed read must not leave the Ready instance on the stale endpoint for good
fake_call FailGetAll u 1
fake_call Invalidate sv Port q 59
for _ in $(seq 1 30); do grep -q "keeping the last known settings" "$TMP/daemon.log" 2>/dev/null && break; sleep 0.1; done
grep -q "keeping the last known settings" "$TMP/daemon.log" || { echo "the failed GetAll after the invalidation was not logged"; cat "$TMP/daemon.log"; exit 1; }
[ "$(egress)" = "quic://127.0.0.1:49" ] || { echo "a failed read must keep the last known settings, got '$(egress)'"; exit 1; }
# the ready line is written before the runner reports Ready, so the wait takes State and egress together
for _ in $(seq 1 80); do [ "$(state)" = Running ] && [ "$(egress)" = "quic://127.0.0.1:59" ] && break; sleep 0.1; done
expect Running "after the read retry"
[ "$(egress)" = "quic://127.0.0.1:59" ] || { echo "the read was not retried after a failed GetAll (egress '$(egress)')"; cat "$TMP/daemon.log"; exit 1; }
echo "failed GetAll after a successful read: retried, new endpoint applied"

# 2d. an idempotent write (the same port again) changes nothing: State stays Running and the runner does not
#     recreate the instance (no new ready line)
R0=$(grep -c "gateway: ready" "$TMP/daemon.log")
set_setting Port q 59
sleep 0.6 # past the settle time: a wrongly counted apply would have landed
expect Running "after an idempotent write"
R1=$(grep -c "gateway: ready" "$TMP/daemon.log")
[ "$R1" = "$R0" ] || { echo "an idempotent write must not recreate the instance (ready lines $R0 -> $R1)"; cat "$TMP/daemon.log"; exit 1; }
echo "idempotent write: instance kept (ready lines $R0)"

# 2d'. the ingress object wins over gateway.conf when it has a value, field by field, and hands back when cleared:
#      Port 47772 on the object -> the instance is recreated on 127.0.0.1:47772 (address still gateway.conf's), the
#      journal names the mixed source; Address too -> both from the object; both cleared -> gateway.conf again, so the
#      steps below (which hold and expect port 47771) run as before
set_ingress Port q 47772
for _ in $(seq 1 50); do grep -q "udp ingress 127.0.0.1:47772" "$TMP/daemon.log" 2>/dev/null && [ "$(state)" = Running ] && break; sleep 0.1; done
expect Running "ingress port from the settings ingress object"
grep -q "udp ingress 127.0.0.1:47772" "$TMP/daemon.log" || { echo "the ingress object's Port must win over gateway.conf udp_port"; cat "$TMP/daemon.log"; exit 1; }
grep -q "ingress 127.0.0.1:47772 from address from gateway.conf, port from the settings ingress object" "$TMP/daemon.log" || { echo "the journal should name the source of each ingress field"; cat "$TMP/daemon.log"; exit 1; }
set_ingress Address s 127.0.0.1
for _ in $(seq 1 50); do grep -q "ingress 127.0.0.1:47772 from settings ingress object" "$TMP/daemon.log" 2>/dev/null && break; sleep 0.1; done
grep -q "ingress 127.0.0.1:47772 from settings ingress object" "$TMP/daemon.log" || { echo "with Address and Port set the ingress object is the source"; cat "$TMP/daemon.log"; exit 1; }
sleep 0.5 # the same bind twice is an idempotent write: no recreation is required, the state stays Running
expect Running "ingress address and port from the settings ingress object"
fake_ingress_reset() { busctl --user set-property "$SETTINGS_BUS" "$I_PATH" "$I_IFACE" Address s ""; busctl --user set-property "$SETTINGS_BUS" "$I_PATH" "$I_IFACE" Port q 0; }
G0=$(grep -c "ingress 127.0.0.1:47771 from gateway.conf" "$TMP/daemon.log")
U0=$(grep -c "udp ingress 127.0.0.1:47771" "$TMP/daemon.log") # binds on 47771 so far (steps 1, 2, 2b, 2c): the hand-back must add one
fake_ingress_reset
for _ in $(seq 1 50); do [ "$(grep -c "ingress 127.0.0.1:47771 from gateway.conf" "$TMP/daemon.log")" -gt "$G0" ] && [ "$(state)" = Running ] && break; sleep 0.1; done
expect Running "ingress object cleared: gateway.conf again"
[ "$(grep -c "ingress 127.0.0.1:47771 from gateway.conf" "$TMP/daemon.log")" -gt "$G0" ] || { echo "clearing the ingress object must hand the ingress back to gateway.conf"; cat "$TMP/daemon.log"; exit 1; }
# the journal line is written before the runner acts: the proof of the hand-back is a new bind on 47771
for _ in $(seq 1 50); do [ "$(grep -c "udp ingress 127.0.0.1:47771" "$TMP/daemon.log")" -gt "$U0" ] && break; sleep 0.1; done
[ "$(grep -c "udp ingress 127.0.0.1:47771" "$TMP/daemon.log")" -gt "$U0" ] || { echo "clearing the ingress object must re-bind the UDP ingress on 127.0.0.1:47771"; cat "$TMP/daemon.log"; exit 1; }
echo "ingress object: wins field by field, hands back to gateway.conf when cleared"

# 2e. the ingress port taken by another process: the library cannot bind, the start fails and the participant reads
#     Failed/IngressUnavailable (a failure of this participant, not of the egress). The runner retries by itself (2 s,
#     then 4 s); once the port is free again the retry binds it and the participant is Running with no Reason, and
#     nothing but the retry did that. The instance is stopped first (Enabled false) so another process can take the
#     port, then enabled again while the port is held.
set_setting Enabled b false
wait_state Stopped || true
expect Stopped "telemetry off before the port is taken"; expect_reason Disabled
python3 - 47771 "$TMP/port.held" <<'PY' &
import os, socket, sys, time
s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
s.bind(("127.0.0.1", int(sys.argv[1])))
open(sys.argv[2], "w").close()
parent = os.getppid()
while os.getppid() == parent and os.path.exists(sys.argv[2]):
    time.sleep(0.05)
PY
HOLD=$!
for _ in $(seq 1 50); do [ -e "$TMP/port.held" ] && break; sleep 0.1; done
[ -e "$TMP/port.held" ] || { echo "could not hold the ingress port"; exit 1; }
set_setting Enabled b true # the new instance cannot bind udp 127.0.0.1:47771
wait_reason IngressUnavailable 80 || true # the library retries a busy bind for about a second before it gives up
expect Failed "ingress port held by another process"; expect_reason IngressUnavailable
[ "$(prop Connected)" = false ] || { echo "Connected should be false while the ingress cannot be bound"; exit 1; }
runner_said "start: failed to bind UDP 127.0.0.1:47771" || { echo "the journal should carry the library's bind failure text"; cat "$TMP/daemon.log"; exit 1; }
rm -f "$TMP/port.held"; wait "$HOLD" 2>/dev/null || true # release the port; no settings change follows
HOLD=
for _ in $(seq 1 120); do [ "$(state)" = Running ] && break; sleep 0.1; done # the retry timer (2 s, then 4 s) re-applies
expect Running "ingress port free again: the runner's retry bound it"; expect_reason None
[ "$(egress)" = "quic://127.0.0.1:59" ] || { echo "the retried instance should carry the egress, got '$(egress)'"; cat "$TMP/daemon.log"; exit 1; }
echo "ingress busy: Failed/IngressUnavailable, cleared by the retry alone"

# 2f. an Address that is not a host name or IP address is a stored configuration that cannot run: Failed/
#     InvalidConfiguration at once, no start and no retry (the reason is journal text); a good Address clears it
set_setting Address s "bad host"
wait_state Failed || true
expect Failed "Address that is not a host name or IP address"; expect_reason InvalidConfiguration
runner_said "stopped: collector endpoint cannot be parsed" || { echo "the journal should say the endpoint cannot be parsed"; cat "$TMP/daemon.log"; exit 1; }
set_setting Address s "127.0.0.1"
wait_egress "quic://127.0.0.1:59" || true
expect Running "Address restored"; expect_reason None
echo "unparsable Address: Failed/InvalidConfiguration, cleared by the settings change"

# 3. Transport UDP is not an egress of this gateway, with or without actuation -> Failed/TransportNotAllowed, the
#    named reason in the journal; nothing starts
set_setting Transport s "$T_IFACE.Transport.UDP"
wait_state Failed || true
expect Failed "Transport UDP"; expect_reason TransportNotAllowed
runner_said "stopped: egress transport UDP is not supported on this gateway; QUICStream only" || { echo "the journal should name the unsupported transport"; cat "$TMP/daemon.log"; exit 1; }
[ "$(prop Connected)" = false ] || { echo "Connected should be false while Failed"; exit 1; }
set_setting ActuationEnabled b true # actuation does not change the answer
sleep 0.6
expect Failed "Transport UDP with ActuationEnabled"; expect_reason TransportNotAllowed
set_setting Transport s "$T_IFACE.Transport.QUICDatagram" # no datagram egress either
sleep 0.6
expect Failed "Transport QUICDatagram"; expect_reason TransportNotAllowed
runner_said "stopped: egress transport QUICDatagram is not supported on this gateway; QUICStream only" || { echo "the journal should name QUICDatagram"; cat "$TMP/daemon.log"; exit 1; }

# 4. QUIC stream transport with actuation -> Ready, TCP ingress open, the Truststore CA from step 1b
set_setting Transport s "$T_IFACE.Transport.QUICStream"
set_setting Port q 4433
wait_egress "quic://127.0.0.1:4433" || true
expect Running "QUIC endpoint with actuation"; expect_reason None
[ "$(egress)" = "quic://127.0.0.1:4433" ] || { echo "the journal should name quic://127.0.0.1:4433, got '$(egress)'"; cat "$TMP/daemon.log"; exit 1; }
# No separate actuation address: the TCP ingress is the telemetry ingress address and port number.
grep -q "tcp ingress 127.0.0.1:47771" "$TMP/daemon.log" || { echo "daemon did not open the TCP actuation ingress on the telemetry ingress 127.0.0.1:47771"; cat "$TMP/daemon.log"; exit 1; }
ss -ltn 2>/dev/null | grep -q ":47771 " && echo "tcp 47771 bound" || echo "note: ss did not show the tcp port (container?)"
[ "$(bundle)" = "$B1" ] || { echo "the bundle should still be $B1, got $(bundle)"; exit 1; }
# 4b. a second CA installed -> InterfacesAdded -> a new bundle holding both, in object-path order. The first read
#     after the signal fails while the service keeps its name: the running bundle stays in use (Running), and the retry
#     timer (2 s) reads again, since no further signal or NameOwnerChanged would
G=$(starts)
KEPT=$(grep -c "keeping the trust bundle" "$TMP/daemon.log" || true)
busctl --user call "$TRUST_BUS" "$TRUST_PATH" test.nst.Truststore FailGetManagedObjects u 1
busctl --user call "$TRUST_BUS" "$TRUST_PATH" test.nst.Truststore Install s "$TMP/ca2.pem" >/dev/null
for _ in $(seq 1 30); do [ "$(grep -c "keeping the trust bundle" "$TMP/daemon.log" || true)" -gt "$KEPT" ] && break; sleep 0.1; done
[ "$(grep -c "keeping the trust bundle" "$TMP/daemon.log" || true)" -gt "$KEPT" ] || { echo "the failed read after the install did not keep the running bundle"; cat "$TMP/daemon.log"; exit 1; }
expect Running "Truststore read failed, running bundle kept"; expect_reason None
wait_started_after "$G" || { echo "no new instance after a CA was installed (read not retried)"; cat "$TMP/daemon.log"; exit 1; }
B2=$(bundle)
cat "$TMP/ca1.pem" "$TMP/ca2.pem" > "$TMP/both.pem"
[ "$B2" != "$B1" ] && cmp -s "$B2" "$TMP/both.pem" || { echo "trust bundle '$B2' does not hold both CAs"; cat "$TMP/daemon.log"; exit 1; }
echo "CA installed: trust bundle $B2 holds both"
# 4c. that CA deleted -> InterfacesRemoved -> the first set again: the same content-named file as in 1b
G=$(starts)
busctl --user call "$TRUST_BUS" "$TRUST_PATH" test.nst.Truststore Delete u 2
wait_started_after "$G" || { echo "no new instance after a CA was deleted"; cat "$TMP/daemon.log"; exit 1; }
[ "$(bundle)" = "$B1" ] || { echo "after the delete the bundle should be $B1 again, got $(bundle)"; exit 1; }
echo "CA deleted: back to $B1"
# 4d. the last CA deleted -> no certificate authority: Failed/InvalidConfiguration again, no instance; installed
#     again -> Running with the same bundle
N=$(no_ca)
busctl --user call "$TRUST_BUS" "$TRUST_PATH" test.nst.Truststore Delete u 1
wait_state Failed || true
expect Failed "last CA deleted"; expect_reason InvalidConfiguration
[ "$(no_ca)" -gt "$N" ] || { echo "the journal should name the missing certificate authority"; cat "$TMP/daemon.log"; exit 1; }
[ ! -e "$B1" ] || { echo "the deleted CA's bundle $B1 should be removed once the store is empty"; ls -la "$TMP/run"; exit 1; }
# an empty store is cleared by a Truststore change, not by the backoff: no read while it stays empty (the backoff
# would have retried at 2 s and 4 s)
READS=$(grep -c "GetManagedObjects requested" "$TMP/daemon.log" || true)
sleep 5
[ "$(grep -c "GetManagedObjects requested" "$TMP/daemon.log" || true)" = "$READS" ] || { echo "an empty Truststore must not be re-read on the backoff timer"; cat "$TMP/daemon.log"; exit 1; }
# 4e. the Truststore then goes away and a settings write (the same Port) makes the daemon read it -> the read fails:
#     the bundle of the deleted CA must not come back, the gateway stays Failed; the Truststore returns empty for the
#     next step. Without the write nothing is read: an empty store waits for a Truststore change.
UNAVAILABLE=$(grep -c "Truststore $TRUST_BUS $TRUST_PATH unavailable" "$TMP/daemon.log" || true)
KEPT=$(grep -c "keeping the trust bundle" "$TMP/daemon.log" || true)
kill "$TFAKE"
wait "$TFAKE" 2>/dev/null || true
set_setting Port q 4433
for _ in $(seq 1 50); do [ "$(grep -c "Truststore $TRUST_BUS $TRUST_PATH unavailable" "$TMP/daemon.log" || true)" -gt "$UNAVAILABLE" ] && break; sleep 0.1; done
[ "$(grep -c "Truststore $TRUST_BUS $TRUST_PATH unavailable" "$TMP/daemon.log" || true)" -gt "$UNAVAILABLE" ] || { echo "no Truststore read after the service went away"; cat "$TMP/daemon.log"; exit 1; }
sleep 0.5
expect Failed "Truststore gone after the last CA was deleted"; expect_reason InvalidConfiguration
[ "$(grep -c "keeping the trust bundle" "$TMP/daemon.log" || true)" -gt "$KEPT" ] && { echo "the deleted CA's bundle was applied again"; cat "$TMP/daemon.log"; exit 1; }
python3 "$HERE/fake_truststore.py" "$TRUST_BUS" "$TRUST_PATH" > "$TMP/trust.log" 2>&1 &
TFAKE=$!
for _ in $(seq 1 20); do grep -q ready "$TMP/trust.log" 2>/dev/null && break; sleep 0.3; done
grep -q ready "$TMP/trust.log" || { cat "$TMP/trust.log"; echo "fake truststore did not start again"; exit 1; }
G=$(starts)
[ ! -e "$B1" ] || { echo "the deleted CA's bundle $B1 should be gone once the store is empty"; ls -la "$TMP/run"; cat "$TMP/daemon.log"; exit 1; }
busctl --user call "$TRUST_BUS" "$TRUST_PATH" test.nst.Truststore Install s "$TMP/ca1.pem" >/dev/null
wait_started_after "$G" || true
expect Running "CA installed again"; expect_reason None
B3=$(bundle)
[ "$B3" = "$B1" ] && cmp -s "$B3" "$TMP/ca1.pem" || { echo "after the reinstall the bundle should be $B1 holding the CA again, got '$B3'"; cat "$TMP/daemon.log"; exit 1; }
# 4f. N certificates, rotation and replace on the new store (ca1 is object 1): two more CAs -> one bundle holding all
#     three in object-path order; the oldest deleted once the new ones are in (make before break) -> the other two,
#     Running throughout; one replaced in place (CertificateString changed, PropertiesChanged) -> its new content.
#     Every change is a new instance on the new bundle (one more "ready: egress" line), i.e. a new connection to the
#     collector
wait_bundle() { for _ in $(seq 1 60); do b=$(bundle); [ -n "$b" ] && cmp -s "$b" "$1" && [ "$(state)" = Running ] && return 0; sleep 0.1; done; return 1; }
G=$(starts)
busctl --user call "$TRUST_BUS" "$TRUST_PATH" test.nst.Truststore Install s "$TMP/ca2.pem" >/dev/null
busctl --user call "$TRUST_BUS" "$TRUST_PATH" test.nst.Truststore Install s "$TMP/ca3.pem" >/dev/null
cat "$TMP/ca1.pem" "$TMP/ca2.pem" "$TMP/ca3.pem" > "$TMP/three.pem"
wait_bundle "$TMP/three.pem" || { echo "the bundle should hold the three CAs in object-path order, got '$(bundle)'"; cat "$TMP/daemon.log"; exit 1; }
wait_started_after "$G" || { echo "no new instance for the three CAs"; cat "$TMP/daemon.log"; exit 1; }
echo "three CAs installed: one bundle $(bundle), new instance"
G=$(starts)
busctl --user call "$TRUST_BUS" "$TRUST_PATH" test.nst.Truststore Delete u 1
cat "$TMP/ca2.pem" "$TMP/ca3.pem" > "$TMP/rotated.pem"
wait_bundle "$TMP/rotated.pem" || { echo "after the oldest CA was deleted the bundle should hold the other two, got '$(bundle)'"; cat "$TMP/daemon.log"; exit 1; }
wait_started_after "$G" || { echo "no new instance after the oldest CA was deleted"; cat "$TMP/daemon.log"; exit 1; }
echo "rotation: oldest CA deleted, the new ones kept, new instance, Running"
G=$(starts)
busctl --user call "$TRUST_BUS" "$TRUST_PATH" test.nst.Truststore Replace us 2 "$TMP/ca1.pem"
cat "$TMP/ca1.pem" "$TMP/ca3.pem" > "$TMP/replaced.pem"
wait_bundle "$TMP/replaced.pem" || { echo "after a replace the bundle should hold the new content, got '$(bundle)'"; cat "$TMP/daemon.log"; exit 1; }
wait_started_after "$G" || { echo "no new instance after a replace"; cat "$TMP/daemon.log"; exit 1; }
echo "replace: CertificateString change rebuilt the bundle, new instance"
G=$(starts)
busctl --user call "$TRUST_BUS" "$TRUST_PATH" test.nst.Truststore Replace us 2 "$TMP/ca1.pem"
sleep 0.6 # past the settle time: a changed trust set would have started a new instance by now
[ "$(starts)" = "$G" ] || { echo "a replace with the same content must keep the running instance, starts $G -> $(starts)"; cat "$TMP/daemon.log"; exit 1; }
echo "replace with the same content: running instance kept"
# 4g. a change made while the gateway is stopped is not read: CAs deleted while Transport is UDP (Failed/
#     TransportNotAllowed, nothing runs), then the Truststore gone; the next start must not fall back to the trust set
#     from before the stop (Failed/InvalidConfiguration, never "keeping the trust bundle"), and comes up once the
#     Truststore is back with a CA
set_setting Transport s "$T_IFACE.Transport.UDP"
wait_reason TransportNotAllowed || true
expect Failed "Transport UDP before the CAs are deleted"; expect_reason TransportNotAllowed
busctl --user call "$TRUST_BUS" "$TRUST_PATH" test.nst.Truststore Delete u 2
busctl --user call "$TRUST_BUS" "$TRUST_PATH" test.nst.Truststore Delete u 3
KEPT=$(grep -c "keeping the trust bundle" "$TMP/daemon.log" || true)
kill "$TFAKE"
wait "$TFAKE" 2>/dev/null || true
N=$(unavailable)
set_setting Transport s "$T_IFACE.Transport.QUICStream"
for _ in $(seq 1 50); do [ "$(unavailable)" -gt "$N" ] && break; sleep 0.1; done
wait_reason InvalidConfiguration || true # the journal line comes before the Reason is published; State is Failed either way
expect Failed "started again with the Truststore gone and its CAs deleted while stopped"; expect_reason InvalidConfiguration
[ "$(grep -c "keeping the trust bundle" "$TMP/daemon.log" || true)" -gt "$KEPT" ] && { echo "the trust set from before the stop was used again"; cat "$TMP/daemon.log"; exit 1; }
[ "$(unavailable)" -gt "$N" ] || { echo "the journal should name the unavailable Truststore"; cat "$TMP/daemon.log"; exit 1; }
G=$(starts)
python3 "$HERE/fake_truststore.py" "$TRUST_BUS" "$TRUST_PATH" "$TMP/ca1.pem" > "$TMP/trust.log" 2>&1 &
TFAKE=$!
for _ in $(seq 1 20); do grep -q ready "$TMP/trust.log" 2>/dev/null && break; sleep 0.3; done
grep -q ready "$TMP/trust.log" || { cat "$TMP/trust.log"; echo "fake truststore did not start again"; exit 1; }
wait_started_after "$G" || true
expect Running "Truststore back with a CA"; expect_reason None
echo "CAs deleted while stopped: no fallback to the old trust set"

# 5. telemetry off with actuation on -> actuation-only instance stays Ready (chapter 6: the switches are independent)
set_setting Enabled b false
for _ in $(seq 1 50); do grep -q "telemetry muted" "$TMP/daemon.log" 2>/dev/null && break; sleep 0.1; done
expect Running "telemetry off, actuation on: actuation-only instance"
grep -q "telemetry muted" "$TMP/daemon.log" || { echo "expected the 'telemetry muted' ready line"; cat "$TMP/daemon.log"; exit 1; }
[ -n "$(egress)" ] || { echo "the journal should still name the egress while actuation-only"; cat "$TMP/daemon.log"; exit 1; }
echo "actuation-only instance: telemetry muted, stream and TCP ingress up"

# 6. both switches off -> Stopped/Disabled, the reason naming both in the journal. Step 2e wrote the same line once
#    (Enabled off while ActuationEnabled was off), so only a line written after this write counts.
D0=$(grep -c "stopped: Enabled and ActuationEnabled are false" "$TMP/daemon.log")
set_setting ActuationEnabled b false
wait_state Stopped || true
expect Stopped "after both switches off"; expect_reason Disabled
# the runner is idle and nothing runs: no trust bundle is left behind (a stop by the settings is not read again)
for _ in $(seq 1 20); do ls "$TMP/run"/trust-*.pem >/dev/null 2>&1 || break; sleep 0.1; done
ls "$TMP/run"/trust-*.pem >/dev/null 2>&1 && { echo "a stop by the settings should remove the trust bundle once the runner is idle"; ls -la "$TMP/run"; exit 1; }
D1=$(grep -c "stopped: Enabled and ActuationEnabled are false" "$TMP/daemon.log")
[ "$D1" -gt "$D0" ] || { echo "the journal should name both switches for this stop (lines $D0 -> $D1)"; cat "$TMP/daemon.log"; exit 1; }
[ "$(prop Connected)" = false ] || { echo "Connected should be false while Stopped"; exit 1; }
echo "both switches off: Stopped/Disabled"

kill -TERM "$DPID"
# Bounded shutdown: a daemon that ignores SIGTERM is a failed assertion, not
# a hung test. 5 s is far above the daemon's own teardown (it has nothing to drain).
SHUTDOWN_DEADLINE=50 # x 0.1 s
for _ in $(seq 1 $SHUTDOWN_DEADLINE); do kill -0 "$DPID" 2>/dev/null || break; sleep 0.1; done
if kill -0 "$DPID" 2>/dev/null; then
    kill -KILL "$DPID" 2>/dev/null || true
    echo "daemon still alive 5 s after SIGTERM"; cat "$TMP/daemon.log"; exit 1
fi
rc=0
wait "$DPID" || rc=$?
[ "$rc" = 0 ] && echo "daemon exited 0 on SIGTERM" || { echo "daemon exit code $rc"; cat "$TMP/daemon.log"; exit 1; }
for _ in $(seq 1 20); do notified "STOPPING=1" && break; sleep 0.1; done
notified "STOPPING=1" || { echo "daemon did not send STOPPING=1"; cat "$TMP/notify.log"; exit 1; }
echo "systemd STOPPING=1 received"

# 7. the Truststore is the only trust source, each case in a fresh daemon with no Truststore service: a gateway.conf
#    that still sets the retired extra_ca_file loads (one warning), the file is not trusted and the gateway is
#    Failed/InvalidConfiguration with the unavailable Truststore as the reason; with no Truststore configured at all
#    (no truststore_busname and truststore_path: there is no default store) the gateway is Failed/InvalidConfiguration
#    and every start attempt logs "no Truststore configured"
kill "$TFAKE"
wait "$TFAKE" 2>/dev/null || true
set_setting Enabled b true
restart_with() {
    sed -e "/^truststore_busname/d" -e "/^bundle_dir/d" "$TMP/gateway.conf" > "$TMP/gateway2.conf"
    printf 'truststore_busname = test.nst.NoTruststore\nbundle_dir = %s\n%s\n' "$TMP/run2" "$1" >> "$TMP/gateway2.conf"
}
stop_daemon() {
    kill -TERM "$DPID"
    for _ in $(seq 1 $SHUTDOWN_DEADLINE); do kill -0 "$DPID" 2>/dev/null || break; sleep 0.1; done
    kill -0 "$DPID" 2>/dev/null && { kill -KILL "$DPID" 2>/dev/null || true; echo "daemon still alive 5 s after SIGTERM"; exit 1; }
    wait "$DPID" 2>/dev/null || true
}
restart_with "extra_ca_file = $TMP/ca2.pem"
"$@" "$DAEMON" "$TMP/gateway2.conf" > "$TMP/daemon2.log" 2>&1 &
DPID=$!
for _ in $(seq 1 50); do grep -q "not started: Truststore test.nst.NoTruststore" "$TMP/daemon2.log" 2>/dev/null && break; sleep 0.1; done
grep -q "config: key 'extra_ca_file' is retired since contract 3.1 and ignored" "$TMP/daemon2.log" || { echo "a retired extra_ca_file line should load with a warning"; cat "$TMP/daemon2.log"; exit 1; }
grep -q "not started: Truststore test.nst.NoTruststore" "$TMP/daemon2.log" || { echo "the reason should name the unavailable Truststore"; cat "$TMP/daemon2.log"; exit 1; }
grep -q "trust: $TMP/ca2.pem" "$TMP/daemon2.log" && { echo "the retired extra_ca_file must not be trusted"; cat "$TMP/daemon2.log"; exit 1; }
wait_reason InvalidConfiguration || true
expect Failed "retired extra_ca_file, no Truststore service"; expect_reason InvalidConfiguration
echo "retired extra_ca_file: loaded with a warning, not trusted"
stop_daemon
sed -e "/^truststore_busname/d" -e "/^truststore_path/d" -e "/^bundle_dir/d" "$TMP/gateway.conf" > "$TMP/gateway2.conf"
printf 'bundle_dir = %s\n' "$TMP/run2" >> "$TMP/gateway2.conf"
"$@" "$DAEMON" "$TMP/gateway2.conf" > "$TMP/daemon4.log" 2>&1 &
DPID=$!
for _ in $(seq 1 50); do grep -q "not started: no certificate authority for the quic:// collector: no Truststore configured" "$TMP/daemon4.log" 2>/dev/null && break; sleep 0.1; done
grep -q "not started: no certificate authority for the quic:// collector: no Truststore configured" "$TMP/daemon4.log" || { echo "a start without a configured Truststore should log 'no Truststore configured'"; cat "$TMP/daemon4.log"; exit 1; }
grep -q "no Truststore configured (truststore_busname and truststore_path are not set in the configuration file)" "$TMP/daemon4.log" || { echo "the daemon should warn at start that no Truststore is configured"; cat "$TMP/daemon4.log"; exit 1; }
wait_reason InvalidConfiguration || true
expect Failed "no Truststore configured"; expect_reason InvalidConfiguration
echo "no Truststore configured: Failed/InvalidConfiguration, logged"
stop_daemon

# 8. a settings service without a telemetry object (the actuation and ingress objects only): the daemon's GetAll on
#    the telemetry object fails with an object-absent error (UnknownMethod from python-dbus for a path it does not
#    serve), which is a failed read like any other, not a reason to read another object: Stopped/SettingsNotRead, the journal names the telemetry object, the chain stops there, no
#    READY=1, nothing applied, and the read is retried (2 s); when the service comes back with the telemetry object
#    (NameOwnerChanged) the chain completes and the defaults derive to Stopped/Disabled with READY=1
kill "$FAKE"
wait "$FAKE" 2>/dev/null || true
python3 "$HERE/fake_settings.py" "$SETTINGS_BUS" "$SETTINGS_PATH" "$SETTINGS_IFACE" no-telemetry > "$TMP/fake-no-telemetry.log" 2>&1 &
FAKE=$!
for _ in $(seq 1 20); do grep -q ready "$TMP/fake-no-telemetry.log" 2>/dev/null && break; sleep 0.3; done
grep -q ready "$TMP/fake-no-telemetry.log" || { cat "$TMP/fake-no-telemetry.log"; echo "fake no-telemetry settings did not start"; exit 1; }
R0=$(grep -c "READY=1" "$TMP/notify.log" 2>/dev/null || true)
restart_with ""
"$@" "$DAEMON" "$TMP/gateway2.conf" > "$TMP/daemon5.log" 2>&1 &
DPID=$!
for _ in $(seq 1 50); do grep -q "settings object unavailable: GetAll on $T_PATH" "$TMP/daemon5.log" 2>/dev/null && break; sleep 0.1; done
grep -q "settings object unavailable: GetAll on $T_PATH" "$TMP/daemon5.log" || { echo "an absent telemetry object should be a failed read naming the telemetry object"; cat "$TMP/daemon5.log"; exit 1; }
grep -q "GetAll $SETTINGS_PATH requested" "$TMP/daemon5.log" && { echo "no object is read in place of the telemetry object"; cat "$TMP/daemon5.log"; exit 1; }
grep -q "GetAll $A_PATH requested" "$TMP/daemon5.log" && { echo "the chain must stop at the failed telemetry object"; cat "$TMP/daemon5.log"; exit 1; }
sleep 0.5 # longer than the settle time: an apply would have published a state and READY=1 by now
expect Stopped "no telemetry object: failed read, nothing applied"; expect_reason SettingsNotRead
[ "$(grep -c "READY=1" "$TMP/notify.log" 2>/dev/null || true)" = "$R0" ] || { echo "READY=1 sent without a complete settings read"; cat "$TMP/daemon5.log"; cat "$TMP/notify.log"; exit 1; }
# the retry timer (2 s) asks the telemetry object again, and fails again the same way
for _ in $(seq 1 40); do grep -q "retry: GetAll $T_PATH requested" "$TMP/daemon5.log" 2>/dev/null && break; sleep 0.1; done
grep -q "retry: GetAll $T_PATH requested" "$TMP/daemon5.log" || { echo "the failed read should be retried"; cat "$TMP/daemon5.log"; exit 1; }
[ "$(grep -c "settings object unavailable: GetAll on $T_PATH" "$TMP/daemon5.log")" -ge 2 ] || { for _ in $(seq 1 20); do [ "$(grep -c "settings object unavailable: GetAll on $T_PATH" "$TMP/daemon5.log")" -ge 2 ] && break; sleep 0.1; done; }
[ "$(grep -c "settings object unavailable: GetAll on $T_PATH" "$TMP/daemon5.log")" -ge 2 ] || { echo "the retried read should fail the same way while the object is absent"; cat "$TMP/daemon5.log"; exit 1; }
expect Stopped "retried while the telemetry object is absent"; expect_reason SettingsNotRead
# the service comes back with the telemetry object: NameOwnerChanged reads the chain, the defaults derive
kill "$FAKE"
wait "$FAKE" 2>/dev/null || true
python3 "$HERE/fake_settings.py" "$SETTINGS_BUS" "$SETTINGS_PATH" "$SETTINGS_IFACE" split > "$TMP/fake-split2.log" 2>&1 &
FAKE=$!
for _ in $(seq 1 20); do grep -q ready "$TMP/fake-split2.log" 2>/dev/null && break; sleep 0.3; done
grep -q ready "$TMP/fake-split2.log" || { cat "$TMP/fake-split2.log"; echo "fake split settings did not restart"; exit 1; }
wait_reason Disabled 80 || true
expect Stopped "the telemetry object appeared: the read completed"; expect_reason Disabled
for _ in $(seq 1 30); do [ "$(grep -c "READY=1" "$TMP/notify.log" 2>/dev/null || true)" != "$R0" ] && break; sleep 0.1; done
[ "$(grep -c "READY=1" "$TMP/notify.log" 2>/dev/null || true)" != "$R0" ] || { echo "READY=1 should follow the first complete read"; cat "$TMP/daemon5.log"; cat "$TMP/notify.log"; exit 1; }
echo "no telemetry object: failed read, nothing applied, retried, read once the object appeared"
stop_daemon

# 9. the client certificate (mutual TLS) in a fresh daemon whose client_cert_file and client_key_file both name one
#    file, as a certificate manager client store keeps the certificate and its key: no file -> Running with server
#    authentication only; the file installed -> a new instance presenting it; written again with the same bytes ->
#    the instance kept; replaced -> a new instance; deleted -> a new instance without a client certificate; another
#    file in the directory (the key of a pending CSR) -> nothing
python3 "$HERE/fake_truststore.py" "$TRUST_BUS" "$TRUST_PATH" "$TMP/ca1.pem" > "$TMP/trust9.log" 2>&1 &
TFAKE=$!
for _ in $(seq 1 20); do grep -q ready "$TMP/trust9.log" 2>/dev/null && break; sleep 0.3; done
grep -q ready "$TMP/trust9.log" || { cat "$TMP/trust9.log"; echo "fake truststore did not start for step 9"; exit 1; }
for n in 1 2; do
    openssl req -x509 -newkey ec -pkeyopt ec_paramgen_curve:prime256v1 -nodes -days 1 -subj "/CN=nst-test-client-$n" \
        -keyout "$TMP/client$n.key" -out "$TMP/client$n.crt" >/dev/null 2>&1 || { echo "openssl could not create a test client certificate"; exit 1; }
    cat "$TMP/client$n.crt" "$TMP/client$n.key" > "$TMP/client$n.pem"
done
mkdir -p "$TMP/client"
CLIENT=$TMP/client/client.pem
sed -e "/^bundle_dir/d" "$TMP/gateway.conf" > "$TMP/gateway3.conf"
printf 'bundle_dir = %s\nclient_cert_file = %s\nclient_key_file = %s\n' "$TMP/run3" "$CLIENT" "$CLIENT" >> "$TMP/gateway3.conf"
"$@" "$DAEMON" "$TMP/gateway3.conf" > "$TMP/daemon6.log" 2>&1 &
DPID=$!
starts9() { grep -c "ready: egress" "$TMP/daemon6.log" 2>/dev/null || true; }
said9() { grep -c -- "$1" "$TMP/daemon6.log" 2>/dev/null || true; }
wait_starts9() { for _ in $(seq 1 50); do [ "$(starts9)" -ge "$1" ] && [ "$(state)" = Running ] && return 0; sleep 0.1; done; return 1; }
for _ in $(seq 1 30); do busctl --user get-property "$NS" "$OBJ" "$IFACE" State >/dev/null 2>&1 && break; sleep 0.2; done
set_setting Transport s "$T_IFACE.Transport.QUICStream"
set_setting Address s "127.0.0.1"
set_setting Port q 9
set_setting Enabled b true
wait_starts9 1 || { echo "the gateway should start without a client certificate file"; cat "$TMP/daemon6.log"; exit 1; }
expect Running "no client certificate file: server authentication only"
[ "$(said9 "no client certificate at $CLIENT: server authentication only")" = 1 ] || { echo "the journal should say once that there is no client certificate"; cat "$TMP/daemon6.log"; exit 1; }
cp "$TMP/client1.pem" "$CLIENT"
wait_starts9 2 || { echo "an installed client certificate should recreate the instance"; cat "$TMP/daemon6.log"; exit 1; }
expect Running "client certificate installed"
[ "$(said9 "client certificate $CLIENT changed: presented when the collector requests one")" = 1 ] || { echo "the journal should name the installed client certificate"; cat "$TMP/daemon6.log"; exit 1; }
cp "$TMP/client1.pem" "$CLIENT"
sleep 1 # longer than the settle time: a recreate would have logged a new ready line by now
[ "$(starts9)" = 2 ] || { echo "the same bytes written again must keep the instance"; cat "$TMP/daemon6.log"; exit 1; }
cp "$TMP/client2.pem" "$CLIENT"
wait_starts9 3 || { echo "a replaced client certificate should recreate the instance"; cat "$TMP/daemon6.log"; exit 1; }
expect Running "client certificate replaced"
rm "$CLIENT"
wait_starts9 4 || { echo "a deleted client certificate should recreate the instance without one"; cat "$TMP/daemon6.log"; exit 1; }
expect Running "client certificate deleted: server authentication only"
[ "$(said9 "no client certificate at $CLIENT: server authentication only")" = 2 ] || { echo "the journal should say again that there is no client certificate"; cat "$TMP/daemon6.log"; exit 1; }
cp "$TMP/client1.key" "$TMP/client/privkey.pem"
sleep 1
[ "$(starts9)" = 4 ] || { echo "another file in the directory is not the client certificate"; cat "$TMP/daemon6.log"; exit 1; }
echo "client certificate: none, installed, kept on the same bytes, replaced, deleted, other files ignored"
stop_daemon
echo "integration: OK"
