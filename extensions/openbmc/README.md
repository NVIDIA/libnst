<!--
SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES. All rights reserved.
SPDX-License-Identifier: Apache-2.0
-->
# OpenBMC extension of the NST gateway

`nst-gateway-openbmc` is one daemon around one `libnst_gateway` instance.
It reads the NST settings objects on D-Bus, turns them into one `Desired` value,
creates, configures, starts and stops the gateway instance on a worker thread,
and publishes the instance's state on D-Bus, through the one interface every
NST participant has in common, and to systemd. It knows nothing
about Redfish, satellite controllers or vendors; it is the same on every
OpenBMC machine. This file is its documentation and its contract with the
BMC; the section "Contracts with the BMC" collects everything the daemon
expects from, or promises to, the OpenBMC services.

## Glossary

| term | meaning in this file |
| --- | --- |
| settle | Wait for the bus to be quiet before acting. A `PropertiesChanged` applied in place and a usable `GetAll` reply each re-arm a 300 ms one-shot timer (`Daemon::kSettleUsec`, `main.cpp:49`); a signal that triggers a new `GetAll` does not. The apply runs once when the timer fires (`schedule_apply`, `on_settle`). The BMC's Redfish layer (bmcweb) writes one Redfish PATCH as several property writes; settling makes them one apply. |
| wedge | A daemon that is alive but never acts again, ignoring SIGTERM until systemd's SIGKILL. The cause this daemon guards against: a worker thread constructed before the condition variable it waits on (`gateway_runner.hpp:185-190`). |
| eventfd | The one-way wake-up from the runner's worker to the loop thread. The worker writes `1` after every state change (`GatewayRunner::signal_host`); the loop reads it (`on_wake` in `main.cpp`) and publishes a snapshot. |
| runner state | The runner's internal lifecycle names `Stopped`, `Starting`, `Ready`, `Degraded` (`runner/desired_state.hpp`). They appear in the journal and in the systemd `STATUS=` line, never on D-Bus; the bus shows the participant vocabulary, see "The participant interface". |
| ThreadSanitizer (TSan) | The compiler's data-race detector (`-fsanitize=thread`). The runner suite runs under it in a second build directory; see "Running natively". |
| one endpoint | The design rule that the TCP actuation ingress uses the telemetry ingress address and port number; there is no second address. See "One endpoint". |
| independent switches | The design rule that `Enabled` and `ActuationEnabled` are independent: the instance runs when either is true, and with telemetry off it carries actuation only. |
| QUIC stream only | The design rule that this gateway has one egress, the QUIC stream (TLS 1.3 to the operator's CA): the BMC sits on the customer network, reachable by other systems, and a UDP egress would carry device telemetry unauthenticated and unencrypted; the QUIC datagram mode is not offered either. |
| PDI | phosphor-dbus-interfaces, the OpenBMC repository of D-Bus interface definitions. The settings interface `xyz.openbmc_project.Telemetry.Nst` is one of them, and so is the participant interface `com.nvidia.Telemetry.Nst.Participant` the daemon publishes; this README defines what the daemon reads and publishes under "Contracts with the BMC". |
| NST specification | Release 1.5; sections 5.1, 9.5 and 19 define the one endpoint, section 15.1 the settings property names. |

## How the pieces connect

<!-- markdownlint-disable MD013 -->
```text
 the BMC's Redfish layer (PATCH)
     │ Set (one property write per PATCH property)
     ▼
 xyz.openbmc_project.Settings, one object per NST channel under the root path (settings_path, settings_interface):
   <root>/telemetry  (<interface>.Telemetry)  Enabled, Address, Port, Transport   ─┐ STORE the NST configuration,
   <root>/actuation  (<interface>.Actuation)  Enabled                               ├ persisted across reboots;
   <root>/ingress    (<interface>.Ingress)    Address, Port (gateway's BMC only)   ─┘ the daemon reads and follows them
     │ PropertiesChanged (per property, the interface names the object), GetAll chain replies,
     │ NameOwnerChanged(arg0 = settings bus name)
     ▼
 ┌───────────────────────── loop thread (sd-event, main.cpp) ─────────────────────────┐
 │ on_settings_changed / on_settings_reply / on_truststore_changed → settle 300 ms →  │
 │ apply_settings(): derive(settings, gateway.conf constants) → Desired;              │
 │   request_truststore() → on_truststore_reply → write_trust_bundle() → runner->apply │
 │ on_wake(): runner->snapshot() → Participant (PropertiesChanged) + sd_notify STATUS  │
 │            READY=1 once, WATCHDOG=1 while busy_for() ≤ 10 s, retry timer 2..30 s   │
 └──────────────┬─────────────────────────────────────────────────▲───────────────────┘
                │ command queue (_pending, _pending_stop)        │ eventfd
                ▼                                                │
 ┌──────── worker thread (GatewayRunner::worker_main) ───────────┴───────────────────┐
 │ handle_command: stop_instance → create → configure → start → Ready                │
 │                 or Stopped(reason) / Degraded(library detail)                      │
 │ handle_instance_ended: destroy → Degraded                                          │
 └──────────────▲────────────────────────────────────────────────────────────────────┘
                │ _instance_ended
 ┌──────── wait thread ──────────┐
 │ nst_gateway_wait(gateway)    │   returns when the instance's workers end
 └───────────────────────────────┘

 libnst_gateway instance:  UDP ingress on the ingress object's Address:Port, else udp_bind:udp_port  ◀── producers
                            TCP ingress, same address and port (actuation Enabled)  ◀── producers
                            QUIC stream egress (the only egress)  ──▶ collector (Address:Port)
```
<!-- markdownlint-enable MD013 -->

## Contracts with the BMC

Everything the daemon expects from, or promises to, the OpenBMC services,
in one place. The other sections explain the mechanics; this one is the
agreement. Names and types come from `contract.json`; the generated tables
under "Settings handling", "What the daemon publishes" and "Configuration
file" are the normative lists.

### The settings objects: the store of the NST configuration

- **Where.** Bus name `xyz.openbmc_project.Settings` (`settings_busname`),
  one object per NST channel under the root path `settings_path`
  (`/xyz/openbmc_project/telemetry/nst`) with interfaces named after the
  root interface `settings_interface` (`xyz.openbmc_project.Telemetry.Nst`
  by contract default, `com.nvidia.Telemetry.Nst` on the NVIDIA images):
  `<root>/telemetry` with `<interface>.Telemetry` and `<root>/actuation`
  with `<interface>.Actuation` on every Manager, `<root>/ingress` with
  `<interface>.Ingress` on the BMC that hosts the gateway. The root path
  itself hosts no object the daemon reads.
- **What they hold.** The settings service stores and persists the
  operator's NST configuration across reboots. Redfish writes land there;
  the daemon keeps no configuration of its own, it only reads these objects
  and follows their changes. What the daemon reads (any other property is
  skipped):

  | object | property | type | meaning for the daemon |
  | --- | --- | --- | --- |
  | telemetry | `Enabled` | `b` | forward telemetry; the instance runs when this or the actuation object's `Enabled` is true |
  | telemetry | `Address` | `s` | collector host (IPv4, IPv6 or DNS name); empty while a switch is on = `Failed`, Reason `InvalidConfiguration` (journal: "no collector endpoint configured"); a value that is not a host name or IP address reads the same |
  | telemetry | `Port` | `q` | collector port; 0 = 9095 |
  | telemetry | `Transport` | `s` | enum `<interface>.Telemetry.Transport.{UDP,QUICStream,QUICDatagram}` (the daemon reads the tail after the last dot); `QUICStream` is the only egress this gateway implements, the other values read `Failed`, Reason `TransportNotAllowed`, the named transport in the journal |
  | actuation | `Enabled` | `b` | open the TCP actuation ingress on the telemetry ingress address and port; nothing else of the actuation object is read (its `Address` and `Port` are the producers' destination, which on the BMC is this gateway's ingress) |
  | ingress | `Address`, `Port` | `s`, `q` | the bind of both ingresses; a non-empty `Address` wins over `gateway.conf` `udp_bind`, a non-zero `Port` over `udp_port`; the journal names the source that won (`ingress <address>:<port> from ...`); an `Address` that is not a host name or IP address reads `Failed`, Reason `InvalidConfiguration` while a switch is on |

  The BMC's Redfish layer maps the Redfish `TelemetryEndpoint` URI onto
  `Address`, `Port` and `Transport`; the daemon never sees a URI. A property
  with another name, or one of these with another type, is skipped.
  `gateway.conf` (below) holds platform constants, never operator state.
- **What the platform provides.** An OpenBMC platform supplies four things:
  the interface definitions `<interface>.Telemetry`, `<interface>.Actuation`
  and `<interface>.Ingress` in its phosphor-dbus-interfaces (with the
  `Transport` and `Protocol` enums); settings-manager objects at the paths
  above that implement them, carry defaults (both switches false, `Address`
  empty) and persist every write across reboots; a Redfish layer that
  writes the objects (one `Set` per property) and maps the Redfish
  `TelemetryEndpoint` URI onto `Address`, `Port` and `Transport`; and, when
  its names differ from the defaults, the `settings_busname`,
  `settings_path` and `settings_interface` keys of `gateway.conf`. Another
  stack provides the same values through its own configuration store (see
  "Porting guide").
- **How they are read.** One read is a chain of `GetAll` calls on
  `org.freedesktop.DBus.Properties`: the telemetry object, the actuation
  object, the ingress object; an ingress object whose `GetAll` fails with
  `UnknownObject`, `UnknownInterface`, `UnknownMethod` or `UnknownProperty`
  is a Manager without one (the ingress comes from `gateway.conf`); any
  other error reply, a missing telemetry or actuation object included,
  fails the read, which is retried with backoff: before the first complete
  read the daemon reports `Stopped`/`SettingsNotRead` until the objects
  appear; after the first complete read the last applied settings and the
  reported state stay as they are. The
  chain runs at start, on every retry after a failed read (2 s doubling to 30 s),
  and whenever `NameOwnerChanged` says the settings bus name gained an owner
  (the service restarted or came up after the daemon). One
  `PropertiesChanged` match covers the root path and its children; the
  signal's interface names the object, and its values are applied in place,
  one signal per property write. An invalidated property, a signal during a
  read in flight, or a signal before the first complete read triggers a new
  chain; a signal of another interface under the root path (the root
  interface `<interface>` itself included) or of an object's interface on
  another path is ignored and starts nothing; one carrying the current
  values is a change like any other. The signal lands in a copy
  that becomes the daemon's snapshot only when it is applied, so what the
  settle timer derives is always a complete snapshot. Nothing is applied
  before the first complete chain, and nothing waits for the bus on the
  loop thread.
- **Transport policy.** The QUIC-stream-only rule in `derive()` is enforced
  in code, as a security requirement, whatever policy property the interface
  may carry; a planned `AllowedTransports` property is described under "Open
  items".

### What a PATCH means, and where progress is reported

A Redfish PATCH on the NST resource completes when the settings are
stored, not when the gateway has applied them and not when the collector
connection exists; the PATCH reply does not mean streaming is up. The
gateway reports its own progress on the participant interface (below):
after the settle time `State` goes `Stopped` with Reason `LibraryNotReady`
while the instance is created, then `Running`: the library accepted the
configuration and the ingress socket is bound. The collector connection is
established asynchronously by the library and shows as `Connected`
(sampled every second while the instance runs, statistics build only);
`Running` with `Connected` false means the egress is being retried. An
instance that is not up is `Failed`, never `Running`: Reason
`IngressUnavailable` when the ingress cannot be bound, `LibraryLost` when
the instance ended on its own, `InvalidConfiguration` for any other
create, configure or start refusal; the daemon retries by itself and all
three clear to `Running` when a retry succeeds, the user changes nothing;
the library's detail is in the journal. What a client can wait for, per PATCH
kind: a switch turned on from `Stopped` or `Failed`: `State` `Running`
(through `Stopped`/`LibraryNotReady`); both switches off: `State`
`Stopped`, Reason `Disabled`; a stored configuration that cannot run:
`State` `Failed` with the Reason; a PATCH that changes nothing: nothing
moves, nothing to wait for. A changed endpoint while the gateway is
already `Running` cannot be followed on the bus: the instance is destroyed
and recreated after the settle time, `State` may pass through
`Stopped`/`LibraryNotReady` or stay `Running` when the recreate completes
within one loop turn, and the participant carries no per-apply marker
(contract 3.0 dropped `Generation`), so `Running` is not a completion
signal for that case; the journal's ready line names the egress that is
live. The egress URI and the runner's detail are journal text, not
properties. Details under "Settle and retry". Producers on a satellite
controller follow their own configuration, not this interface.

### When the collector is not there

Two cases, as the code behaves today (`runner/gateway_runner.cpp`,
`main.cpp`, the library's `src/network/network_transport_quic.cpp`):

| case | what happens | what the participant interface shows |
| --- | --- | --- |
| (a) the connection never comes up: wrong address, name not resolvable, collector down, CA not trusted (TLS fails) | `nst_gateway_start` succeeds once the ingress sockets are bound; the library's connect loop retries by itself with a backoff of 100 ms doubling to 5 s (`INITIAL_RECONNECT_DELAY`, `MAXIMUM_RECONNECT_DELAY`) until a settings change destroys the instance or the collector appears. Producers keep sending; while no connection is ready their payloads are dropped and counted (statistics build); the library queues sends only on a connection that exists, up to 4 MiB per connection, and drops beyond that. Only a start that fails (ingress bind busy, a CA file the library cannot load, create or configure error) is `Degraded`; the daemon then retries with its own backoff of 2 s doubling to 30 s and on the next settings change | `Running`, `Connected` false (statistics build); the library's "failed ... retrying" lines in the journal at info. A collector certificate that does not chain to the trust bundle (wrong or missing CA) shows as `Running`, `Connected` false; at info the journal names no reason (MsQuic ends the handshake, logged at debug as `QUIC transport shutdown with 0x<status> on host:port`). A start failure (the runner's `Degraded`): `Failed`, the library's detail in the journal; Reason `IngressUnavailable` when that detail is a bind failure of the ingress, `InvalidConfiguration` otherwise; cleared to `Running` by the daemon's retry |
| (b) the connection existed and is lost: collector restart, network loss | Handled inside the library. No keep-alive is configured, so MsQuic notices the dead peer after its disconnect timeout (16 s, the MsQuic default; the idle timeout is 30 s), closes the connection and the same connect loop re-establishes it. On every connect and reconnect the library sends its cached sensor manifest, then replays the actuation announcements, so a restarted collector can name values at once. Payloads that arrive while no connection is ready are dropped and counted, and whatever was queued on the lost connection (up to 4 MiB) goes with it. The daemon is never restarted for a dead collector and the stored settings do not change | `State` stays `Running`; only `Connected` moves (true to false and back), and only in the statistics build. Until the library offers a peer-loss signal, case (b) is visible on the bus through `Connected` alone |

### What the daemon owns on the bus

- **Bus name and object.** `xyz.openbmc_project.Telemetry.NstGateway`
  (placeholder, see "Open asks") at
  `/xyz/openbmc_project/telemetry/nst_gateway`; both are configuration
  keys. The object carries one interface of the daemon's own, the common
  participant interface `com.nvidia.Telemetry.Nst.Participant` of
  phosphor-dbus-interfaces, and nothing else; the interface name is fixed,
  not a key. The name is requested asynchronously, after the interface is
  registered; a refusal ends the daemon with exit 1.
- **Bus policy.** `data/xyz.openbmc_project.Telemetry.NstGateway.conf`,
  installed under `dbus-1/system.d`, grants ownership of the default name to
  root and lets every client read the object. A platform that overrides
  `dbus_busname` installs a matching policy file.
- **The published state.** The five participant properties `Name`,
  `Role`, `State`, `Reason` and `Connected`, no method (section "The
  participant interface"), with `PropertiesChanged` for `State`, `Reason`
  and `Connected` whenever one of them moved; `Name` and `Role` are
  constant and never announced. The contract version is in
  `contract.json`, not on the bus. The rule: any
  change to what the daemon publishes, to the state mapping, to a settings
  property the daemon reads or to a configuration key changes
  `contract.json` and bumps `contract_version` in the same change
  (`scripts/check_contract_version.sh`).
- **D-Bus only.** The daemon publishes its state on D-Bus and nowhere else;
  the runner's own state names and reasons go to the journal and the
  systemd `STATUS=` line. Rendering the participant for operators is the
  platform's job and not part of this daemon.

### systemd

`Type=notify`. `READY=1` once, when the first configuration has been
applied (the participant is `Running`, `Stopped` with Reason `Disabled`, or
`Failed`), never merely when the bus name is owned; `TimeoutStartSec=60` turns a
daemon that never gets
there into a restart. `WATCHDOG=1` at half of `WatchdogSec=30` while the
worker has been inside one library call for at most 10 s; beyond that the
daemon exits 1 by itself. `STATUS=<runner state>: <endpoint or error>` on
every change, in the runner's own names. `STOPPING=1` on SIGTERM or SIGINT, then
at most 2 s for the worker
(`GatewayRunner::kStopDeadline`), exit 0; `TimeoutStopSec=10` is the
backstop. `Restart=always`, `RestartSec=2`, `StartLimitIntervalSec=0`: every
exit but `systemctl stop` is a restart. The unit orders itself
`After=network.target dbus.service xyz.openbmc_project.Settings.service
phosphor-certificate-manager@nvidiaTlsClientTrust.service
phosphor-certificate-manager@nvidiaNstClient.service` and
`Wants=xyz.openbmc_project.Settings.service`; that ordering is a
convenience, not a requirement: the daemon reads the settings objects
whenever the settings service appears on the bus (`NameOwnerChanged`) and
stays `Stopped`, Reason `SettingsNotRead`, without `READY=1` until it has.
The client store's unit creates the directory the client certificate
watch needs (see "Client certificate"). Details under "systemd".

### The configuration file

`/etc/nst/gateway.conf`, key=value, every key optional, platform constants
only (table under "Configuration file"): where the settings objects live
(`settings_busname`, `settings_path`, `settings_interface`), what the daemon
owns (`dbus_busname`, `dbus_path`), where it listens
(`udp_bind`, `udp_port`, `udp_rcvbuf`), the QUIC egress constants
(`quic_server_name`, `client_cert_file`, `client_key_file`; there is no
mode or transport key, the QUIC stream is the only egress), the trust input
(`truststore_busname` and `truststore_path` name the Truststore,
`bundle_dir`), `bus` and `log_level`. An unknown
key, a duplicate key, an empty value for a key with a non-empty default or
a wrong type is a startup error; a missing file means defaults.

### Trust input

The trust input is the Truststore named by `truststore_busname` and
`truststore_path`: the certificate manager's authority objects, which an
operator manages over Redfish, and the only trust source. Their
certificates are written to one PEM file, the CA for the QUIC egress; the
daemon watches the Truststore and rebuilds on a change. With no certificate
authority the gateway does not start (`Failed`, Reason
`InvalidConfiguration`). Details under "Settings handling", "Trust".

### Network

- **Ingress.** The daemon binds the ingress object's `Address` and `Port`
  when they are set (non-empty, non-zero), `gateway.conf` `udp_bind` and
  `udp_port` otherwise, field by field, for UDP telemetry and, with the
  actuation object's `Enabled`, the same address and port number over TCP.
  The platform picks an address its producers can reach (a satellite
  controller behind the BMC reaches the BMC's internal interface, not
  `127.0.0.1`); an `Address` that is not a host name or IP address reads
  `Failed`, Reason `InvalidConfiguration` while a switch is on.
- **Egress.** The QUIC stream only (glossary: "QUIC stream only"): one
  outbound QUIC connection over UDP to `Address:Port`, TLS 1.3, one
  bidirectional stream carrying telemetry out and actuation requests in.
  The library resolves a DNS name in `Address` on its own connect thread,
  never on the daemon's loop, and retries resolution with the same backoff
  as a failed connect. The collector's certificate is validated against
  the trust bundle (see "Trust"), for the name in `Address` unless
  `quic_server_name` overrides it; `client_cert_file` and `client_key_file`
  name the client certificate a collector may request (mutual TLS, see
  "Client certificate"). The daemon implements no other egress; a settings
  `Transport` other than `QUICStream` reads `Failed`, Reason
  `TransportNotAllowed` (the journal: "egress transport X is not supported
  on this gateway; QUICStream only"). Outbound only; the collector never
  connects to the BMC.

## What must be in place before the daemon starts

One row per start-up dependency: who provides it, what the daemon does when
it is missing, and the journal line to look for. Three outcomes exist: the
daemon exits 1 with a line naming the problem (systemd restarts it every
2 s, `Restart=always`, until the problem is fixed); it stays `Stopped`
with Reason `SettingsNotRead`, without `READY=1`, and waits; or it comes up
retrying by itself: `Failed`, Reason `IngressUnavailable` while the ingress
cannot be bound, `Failed`, Reason `InvalidConfiguration` for any other
create, configure or start refusal, the detail in the journal; the retry
clears both to `Running`. A missing collector is not a start dependency.

| dependency | provided by | when missing or wrong | journal line |
| --- | --- | --- | --- |
| `/etc/nst/gateway.conf` (or the path given as argument): a readable regular file with known keys and valid values | the platform package | absent (`ENOENT`) means defaults (`load_config_file`, `inputs/config_file.cpp:209-210`); anything else unusable (unknown or duplicate key, bad value, unreadable, not a regular file, over 1 MiB) exits 1 before the bus is opened (`main.cpp:404`); the retired key `dbus_interface` is accepted and ignored with a warning | `config /etc/nst/gateway.conf: line N: unknown key 'quic_mode'` and the like; `config: key 'dbus_interface' is retired since contract 2.0 and ignored`; see the upgrade note under "Configuration file" |
| the files `gateway.conf` names: `client_cert_file`, `client_key_file` | the platform (on NVIDIA BMCs the certificate manager's NST client store) | no certificate file means no client certificate: the gateway connects with server authentication only. Any other file goes to the library, which loads it when the instance is configured and started, so a file it cannot use is a start failure: `Failed`, Reason `InvalidConfiguration`, retried every 2 s doubling to 30 s, on the next settings change and on the next change of the file (`gateway_runner.cpp:398`, `:410`); `Running` once a retry finds the file usable. See "Client certificate" | `no client certificate at <path>: server authentication only`; `client certificate: ...`; `configure failed: set_quic_tls: ...` or `start: ...` with the library's detail |
| the Truststore (`truststore_busname` at `truststore_path`, an ObjectManager with `xyz.openbmc_project.Certs.Certificate` objects) | the certificate manager | read when a QUIC instance is to start and again on every certificate install, delete or replace. A failed read (service absent or restarting, no ObjectManager, D-Bus error or timeout) never stops a running gateway: it keeps its last trust bundle and stays `Running`. With no trust set yet (first start, a start after the settings stopped it, or after a read found no certificate authority) the gateway does not start and the reason names the unavailable Truststore. Every failed read is retried with the backoff (2 s doubling to 30 s, then every 30 s, no limit), also while `Running`, and again when the service appears (`NameOwnerChanged`); see "Trust" | with a trust set: `Truststore ... unavailable: ...; keeping the trust bundle ...`; without one: `not started: Truststore ... unavailable: ...` |
| `bundle_dir` / `RuntimeDirectory=nst` | the unit | the trust bundle is written there; unusable is `Failed`, Reason `InvalidConfiguration`, the reason in the journal, retried (see "Trust") | `not started: trust bundle: bundle_dir ...` |
| `libnst_gateway` and the MsQuic and OpenSSL it links | the image | the dynamic loader fails before `main`, exit 127, systemd restarts | `error while loading shared libraries: libnst_gateway.so...` (from the loader, not the daemon) |
| the system bus | dbus-daemon | exits 1 (`main.cpp:431`); a connection lost later also exits 1 (`on_disconnected`) | `cannot connect to the system bus: ...`; later `bus connection lost; exiting for systemd to restart the unit` |
| the bus policy granting the daemon its name (`data/xyz.openbmc_project.Telemetry.NstGateway.conf`, or one for an overridden `dbus_busname`) | the platform package | the bus refuses the name: exits 1 without ever sending `READY=1` (`BusName::on_name_reply`, `main.cpp`); a non-default name is warned about at start | `request_name <busname>: ...` with the bus's reason; `dbus_busname '...' differs from the contract default ...` |
| the settings service owning its bus name, with the object and the five properties | the platform's settings manager | stays `Stopped`, Reason `SettingsNotRead`, sends no `READY=1`, re-reads on the retry timer (2 s doubling to 30 s) and at once when the service gains its name (`NameOwnerChanged`, `main.cpp:299`); with `TimeoutStartSec=60` a service that never appears makes the start time out and restart. An object without the five properties reads as "both switches off": `Stopped`, Reason `Disabled`, `READY=1` sent | `startup: GetAll requested` (debug), then `settings object unavailable: GetAll on /xyz/openbmc_project/telemetry/nst: ...; not configured yet` (warning), `settings service appeared: GetAll requested` (debug) |
| the ingress address (`udp_bind`) present on an interface and `udp_port` free (UDP, and TCP when `ActuationEnabled`) | the platform's network configuration | the library's bind fails when the instance starts: `Failed`, Reason `IngressUnavailable`, `Connected` false (the only start failure the participant reports as its own; `ingress_unavailable`, `outputs/participant_iface.cpp`), retried every 2 s doubling to 30 s and on the next settings change (`gateway_runner.cpp:410`); the Reason clears by itself when the retry binds the port | `start: failed to bind UDP <address>: ...` or `start: failed to bind TCP <address>: ...` (the library's `socket.cpp` text with the errno text, e.g. `Address already in use`, `Cannot assign requested address`) |
| the collector at `Address:Port` | the operator | not a start dependency: `Running`, `Connected` false until it answers, the library connects in the background and retries 100 ms doubling to 5 s (see "When the collector is not there") | `library: ... failed ...; retrying` (info) |
| `NOTIFY_SOCKET` and `WATCHDOG_USEC` | systemd (`Type=notify`, `WatchdogSec=30`) | outside systemd `sd_notify` is a no-op and `sd_watchdog_enabled` returns 0: no watchdog timer and no stall check (`outputs/systemd_notify.cpp:20-25`, `main.cpp:515`); the daemon runs the same otherwise, which is how the native tests run it with a private notify socket | none |
| the unit's `After=`/`Wants=` lines | the unit | conveniences for ordering; the daemon waits for the settings service and for the Truststore itself (rows above: `NameOwnerChanged` and the retry timer), so a late or missing certificate manager needs no restart, but until the Truststore answers QUIC egress has no certificate authority and is `Failed`, Reason `InvalidConfiguration`; the directory of `client_cert_file` must exist when the daemon starts, or the client certificate is not watched | `client certificate watch on <dir>: ...; a change applies at the next settings change or daemon start` |

## Threads

The daemon has three threads of its own; the library's ingress and egress
workers are the library's.

| thread | runs | waits on |
| --- | --- | --- |
| loop (`main`) | the sd-event loop: bus replies and signals, the settle timer, the retry timer, the watchdog timer, SIGTERM/SIGINT, the runner's eventfd | nothing but the loop. Every bus call is asynchronous (`request_settings` uses `sd_bus_call_method_async`; the bus name is requested with `sd_bus_request_name_async`, `outputs/dbus_iface.cpp:108`) |
| worker (`GatewayRunner::worker_main`) | stop, destroy, create, configure, name resolution, bind and start of the library instance (`handle_command`, `handle_instance_ended`) | the command queue (`_queue_cv`) |
| wait (`gateway_runner.cpp:418-428`) | `nst_gateway_wait()` on the live instance; on return it sets `_instance_ended` and wakes the worker | the library |

The worker reports each state change through the eventfd; the loop copies
the reported state into the façade as one snapshot taken under one lock
(`GatewayRunner::snapshot`, `Daemon::publish_state`).

Two facts keep the daemon threads safe, and both are tested:

1. `std::thread _worker` is the last data member of `GatewayRunner`
   (`gateway_runner.hpp:190`): the constructor starts it in the initializer
   list, so every mutex, condition variable and flag it touches exists
   before the thread does and outlives it. With the thread declared first,
   the worker could park on a not-yet-constructed condition variable and
   lose every later notify: the wedge. Test: "an apply right after
   construction always reaches the worker"; the runner suite runs clean
   under ThreadSanitizer.
2. The worker records the start of every library call in an atomic
   (`Busy`, `gateway_runner.hpp:149-155`); `busy_for()` reads it. When a
   watchdog is configured, `on_watchdog` (`main.cpp:336-363`) skips the ping
   and exits 1 when the worker has been inside one call for more than
   `kWorkerStallLimit` (10 s, `main.cpp:54`). Test: "busy_for() measures the
   time inside a library call and is zero otherwise".

The only blocking wait is at teardown, after the loop has ended:
`GatewayRunner::stop()` drops an apply still queued (the stop is final:
nothing starts the gateway again after it returns; the worker also takes no
queued apply once the destructor has set `_quit`) and waits at most
`kStopDeadline` (2 s) for the worker to confirm the stop. If it does not,
`main.cpp:545-550` logs "worker stuck",
flushes and closes the bus and calls `std::_Exit(1)` without destroying the
runner; systemd restarts the unit. The runner's destructor always joins the
worker, which captures `this`; it is never detached, so after a failed
`stop()` the destructor would wait as long as the library does, which is
why the daemon leaves through `std::_Exit` instead. Tests: "stop() gives up
after the deadline when the worker is stuck in the library" (the destructor
returns only after the stuck call ended), "stop() returns at once when the
worker is responsive".

## Lifecycle

What the bus shows is the participant vocabulary: `State` `Stopped`,
`Running` or `Failed`, a `Reason` while not `Running`, and `Connected`.
The runner underneath keeps four internal names (`Stopped`, `Starting`, `Ready`,
`Degraded`, `runner/desired_state.hpp`)
for the journal and the systemd `STATUS=` line; the table under "The
participant interface" maps each of them, with the configuration it carries,
onto the participant values. This section describes the lifecycle as a
client sees it.

| participant | meaning |
| --- | --- |
| `Stopped`, `SettingsNotRead` | The initial value, from the moment the object is on the bus: no settings reply has been applied yet. The journal says why the settings object cannot be read. |
| `Stopped`, `LibraryNotReady` | A configuration is applied and the runner is creating, configuring and starting the instance; sockets not yet bound. Short-lived. |
| `Stopped`, `Disabled` | No instance runs because the settings say so: both `Enabled` and `ActuationEnabled` are false. |
| `Running` | The library accepted the configuration and the ingress socket is bound; workers run, producers may send. Only the runner's `Ready` reads so. `Connected` says whether the egress to the collector is up (statistics build); false while `Running` means the egress is being retried by the library, for a connection that never came up or was lost. A collector that is not there never changes `State`. The egress URI and the library's detail are in the journal. |
| `Failed`, `IngressUnavailable` | The instance could not start because an ingress socket could not be bound (the port is taken, the address is not on an interface). The daemon retries by itself (2 s doubling to 30 s) and on the next settings change; the Reason clears to `Running` when a retry binds the port, the user changes nothing. The library's text is in the journal. |
| `Failed`, `LibraryLost` | The instance was up and ended on its own (the runner's `gateway workers ended` text in the journal). The daemon retries by itself (2 s doubling to 30 s); the Reason clears to `Running` when a start succeeds, the user changes nothing. |
| `Failed`, `TransportNotAllowed` | The stored `Transport` is not `QUICStream`, the only egress of this gateway; nothing starts. The journal names the transport. Only a settings change leaves it. |
| `Failed`, `InvalidConfiguration` | Two sources. From `derive`: the stored configuration cannot be started as it is, no `Address` while a switch is on, or an `Address` that is not a host name or IP address (`derive` refuses what the library's URI parser would refuse); only a settings change leaves it. From the runner (`Degraded`): the library refused create, configure or start for another reason than a bind (a CA file it cannot load, a URI it rejects), or the trust bundle for QUIC egress could not be written, or the Truststore could not be read before any trust set was in use, or QUIC egress has no certificate authority (no certificate in the Truststore, or no Truststore configured) (`Desired::fault`); the daemon retries by itself, except for no certificate authority, which only a Truststore or configuration change clears, and the Reason clears to `Running` when a start succeeds. The journal says which. |

Transitions (`GatewayRunner::handle_command`, `handle_instance_ended`,
`Daemon::publish_state`, `ParticipantView::update`):

<!-- markdownlint-disable MD013 -->
```text
 Stopped/SettingsNotRead ── first usable settings reply ──▶ settle 300 ms ──▶ derive
                                                                               │
   ┌──── both switches off ────────────────────────────────────────────────────┤
   ▼                                                                           │ a switch on, QUIC endpoint
 Stopped/Disabled                                                              ▼
                                                            Stopped/LibraryNotReady ── create, configure, start OK ──▶ Running (Connected follows the library)
   ┌──── Transport not QUICStream / no endpoint / unparsable Address ──┐        │                                         │ instance ended on its own ──▶ Failed/LibraryLost
   ▼                                                                  │        ├── start failed: ingress bind ───────────▶ Failed/IngressUnavailable
 Failed/TransportNotAllowed or Failed/InvalidConfiguration            │        └── create / configure / other start failure ─▶ Failed/InvalidConfiguration
                                                                      │                                   all three: retry timer 2 s → 30 s ──▶ start again
 every settings change (settle 300 ms), from any state ──────────────┴─▶ derive again (a running instance is destroyed and recreated)
```
<!-- markdownlint-enable MD013 -->

`Stopped`/`Disabled`, `Failed`/`TransportNotAllowed` and the
`Failed`/`InvalidConfiguration` that `derive` produces leave only on a
settings change; the three `Failed` reasons of a `Degraded` runner
(`IngressUnavailable`, `LibraryLost`, the runner's `InvalidConfiguration`)
leave on the retry timer or a settings change; a `Degraded` runner is never
`Running`; `Running` leaves on a settings change
(through `LibraryNotReady` to `Running` again, or straight to
`Stopped`/`Failed` when the new settings say so).

Every change stops and destroys the instance and creates a new one: the C
API configures before start and has no reconfigure. During that
reconfiguration the runner publishes no intermediate stop
(`stop_instance(false)`, `gateway_runner.cpp:374`): the next value follows
at once. A host stop (`GatewayRunner::stop`, used at teardown) is the
runner's "stopped by the daemon", so a `Stopped` runner never carries an
empty error text in the journal. Tests: "a reconfiguration publishes no
transient Stopped with an empty LastError", "a stop clears the previous
failure text" (runner suite, in the runner's own terms).

Before the first settings reply the runner has no error of its own;
`publish_state` (`main.cpp`) supplies "settings not read yet", or
"settings object unavailable: ..." when the read failed, for the journal and
the `STATUS=` line while the participant reads `Stopped`/`SettingsNotRead`.
A failed read is never applied (`on_settings_reply`) and is retried with
backoff. Every non-OK status from `nst_gateway_start`, `INVALID_STATE`
included, is a start failure: the runner is `Degraded` with the library's
detail (`error_detail`) behind its `start:` prefix and retried; the
participant reads `Failed`/`IngressUnavailable` when that detail is the
library's bind failure text (`failed to bind UDP ...` or `failed to bind
TCP ...`, `ingress_unavailable`), `Failed`/`InvalidConfiguration` for any
other detail, and `Failed`/`LibraryLost` when the instance ended on its own
(`gateway workers ended: ...`, `library_lost`). A running value is "already
applied" only while an instance exists (`same_instance`,
`gateway_runner.cpp:367`): after a stop, the same settings start a new one.

The switch combinations, the settle timer and the retry timer are
described once under "Settings handling".

## Settings handling

### The settings objects

Three objects hosted by the settings service under the root path, one per
channel (`settings_objects`, `inputs/settings_source.cpp`: the telemetry,
actuation and ingress objects, interfaces `<settings_interface>.Telemetry`,
`.Actuation`, `.Ingress`). The daemon reads them as one chain of `GetAll` calls
(`request_full_read`, `request_stage`, `on_settings_reply`): telemetry,
then actuation, then ingress, each reply parsed into the pending snapshot
(`parse_object_reply`), and the complete snapshot replaces the last one
only at the end. An ingress object whose `GetAll` fails with
`UnknownObject`, `UnknownInterface`, `UnknownMethod` or `UnknownProperty`
(`object_absent_error`) ends the chain with the ingress from
`gateway.conf`; any other error reply, a telemetry or actuation object
absent the same way included, fails the read, which is retried
(`Stopped`/`SettingsNotRead` before the first complete read; after it the
last applied settings and the reported state stay as they are). The
chain runs at start, on a retry,
and when the settings service appears on the bus
(`on_name_owner_changed`). A `PropertiesChanged` signal of any of the
objects (one match on the root path namespace; the interface in the signal
names the object) is applied in place from the values it carries
(`apply_properties_changed`); an invalidated property, an unreadable
signal, or a signal while a `GetAll` is still in flight triggers a new
chain and cancels the pending one (`on_settings_changed`,
`request_full_read`); a signal of another interface under the root path
(the root interface itself included), or of an object's interface on
another path than that object's (the path in the signal must be the
object's), is ignored: it neither cancels a
read nor re-arms the settle timer (a signal carrying the current values is
a settings change like any other: an idempotent write re-applies and
re-reads the Truststore, step 4e of the integration test relies on it).
The signal is applied to a copy of the snapshot, and the copy replaces the
daemon's snapshot only when the signal is applied, never when it triggers a
chain. Starting a chain also suspends a settle timer already armed
(`request_full_read`): the snapshot it would derive is one the bus has
moved past, so the apply waits for the complete snapshot, whose reply
re-arms the timer; a chain that fails leaves the last applied configuration
running until the retried chain completes. A `GetAll` that cannot be sent is retried
with the same backoff as a failed reply (`request_stage`). Until the first
complete chain, nothing is applied: a signal that arrives while the startup
or retry read has failed triggers a new chain, which reads its values with
everything else, and a snapshot made of signal values alone is never
derived or published
(`on_settings_changed`), so a single `Enabled` write cannot turn into
`Stopped` "no collector endpoint configured" and `READY=1` before the
objects were ever read. Tests: integration steps 0, 2d' and 8;
"settings_objects: the channel objects derive from gateway.conf's root
path and interface", "parse_object_reply merges each channel object into
the snapshot by its own meaning", "apply_properties_changed tells the
channel objects apart by the interface", "object_absent_error: the four
errors of a missing object or interface, nothing else".

The objects carry the properties below (what the platform provides, and
the Redfish mapping onto them, is under "Contracts with the BMC"); `derive`
builds the collector URI from the telemetry object's `Address`, `Port` and
`Transport` and the ingress from the ingress object's `Address` and `Port`
when set, `gateway.conf` otherwise (`inputs/settings_source.cpp`). A
property with another name, or one of these names with another type, is
skipped.

<!-- BEGIN GENERATED settings -->
| object | property | type | meaning |
| --- | --- | --- | --- |
| `<settings_path>/telemetry` `<settings_interface>.Telemetry` (every Manager) | `Enabled` | `b` | Forward telemetry when true. The instance runs when this or the actuation object's Enabled is true; with both false it is stopped. |
| `<settings_path>/telemetry` `<settings_interface>.Telemetry` (every Manager) | `Address` | `s` | Collector host: an IPv4 or IPv6 address or a DNS name. Empty means no collector is configured (Failed, InvalidConfiguration while a switch is on). |
| `<settings_path>/telemetry` `<settings_interface>.Telemetry` (every Manager) | `Port` | `q` | Collector port. 0 selects the default, 9095. |
| `<settings_path>/telemetry` `<settings_interface>.Telemetry` (every Manager) | `Transport` | `s` | Egress profile, enum `<interface>.Telemetry.Transport.{UDP,QUICStream,QUICDatagram}`; the daemon reads the tail after the last dot. Only QUICStream is supported by this gateway (the BMC sits on the customer network, so its egress is TLS 1.3 to the operator's CA); UDP and QUICDatagram read Failed, Reason TransportNotAllowed while a switch is on and Address is set (both switches off read Stopped/Disabled, an empty Address reads Failed/InvalidConfiguration, whatever the Transport) (the journal: `egress transport <value> is not supported on this gateway; QUICStream only`). |
| `<settings_path>/telemetry` `<settings_interface>.Telemetry` (every Manager) | `AllowedTransports` | `as` | The transports the platform allows; not read by the daemon, whose QUICStream-only rule is enforced in code. |
| `<settings_path>/actuation` `<settings_interface>.Actuation` (every Manager) | `Enabled` | `b` | Open the TCP actuation ingress on the telemetry ingress address and port (same address, same port number, TCP instead of UDP) on the QUIC stream. Default false when absent. The daemon reads nothing else of this object: on the BMC its Address and Port name the gateway's own ingress, which the ingress object (or gateway.conf) defines. |
| `<settings_path>/actuation` `<settings_interface>.Actuation` (every Manager) | `Address` | `s` | Not read by the daemon (the producers' actuation destination). |
| `<settings_path>/actuation` `<settings_interface>.Actuation` (every Manager) | `Port` | `q` | Not read by the daemon. |
| `<settings_path>/actuation` `<settings_interface>.Actuation` (every Manager) | `Transport` | `s` | Not read by the daemon (enum `<interface>.Actuation.Transport.{TCP,QUICStream}`; the gateway's actuation ingress is TCP). |
| `<settings_path>/actuation` `<settings_interface>.Actuation` (every Manager) | `AllowedTransports` | `as` | Not read by the daemon. |
| `<settings_path>/ingress` `<settings_interface>.Ingress` (the BMC that hosts the gateway; absent elsewhere) | `Address` | `s` | Bind address of the UDP telemetry ingress and the TCP actuation ingress: an IPv4 or IPv6 address or a host name, by the rules the telemetry Address follows. Non-empty wins over gateway.conf udp_bind; empty, or no ingress object, keeps udp_bind; a value that is not a host name or IP address reads Failed, InvalidConfiguration while a switch is on. The journal names the source that won. |
| `<settings_path>/ingress` `<settings_interface>.Ingress` (the BMC that hosts the gateway; absent elsewhere) | `Port` | `q` | Port number of both ingresses. Non-zero wins over gateway.conf udp_port; 0, or no ingress object, keeps udp_port. |
| `<settings_path>/ingress` `<settings_interface>.Ingress` (the BMC that hosts the gateway; absent elsewhere) | `TelemetryProtocol` | `s` | Not read by the daemon (enum `<interface>.Ingress.Protocol.{UDP,TCP}`; the telemetry ingress is UDP). |
| `<settings_path>/ingress` `<settings_interface>.Ingress` (the BMC that hosts the gateway; absent elsewhere) | `ActuationProtocol` | `s` | Not read by the daemon (the actuation ingress is TCP). |
<!-- END GENERATED settings -->

### From settings to a gateway configuration (`derive`)

| condition | result |
| --- | --- |
| `Enabled` and `ActuationEnabled` both false or absent | `Stopped`, Reason `Disabled` (journal: "stopped: Enabled and ActuationEnabled are false"); no instance |
| `Address` empty or absent while a switch is on | `Failed`, Reason `InvalidConfiguration` (journal: "no collector endpoint configured (Address is empty)") |
| `Address` not a host name or IP address (a blank, a lone bracket, a path or query character, an IPv6 literal that does not parse) while a switch is on and `Transport` is `QUICStream` | `Failed`, Reason `InvalidConfiguration` (journal: "collector endpoint cannot be parsed (Address '...' is not a host name or IP address)"); nothing is started and nothing is retried. `derive` refuses what the library's URI parser (`libnst/src/common/uri.cpp`) would refuse, so a bad address is a configuration error and not a start failure |
| `Port` 0 or absent | the default port 9095 |
| ingress object `Address` not a host name or IP address (the same rules, brackets included) while a switch is on | `Failed`, Reason `InvalidConfiguration` (journal: "ingress address cannot be parsed (ingress object Address '...' is not a host name or IP address)"); an IPv6 literal, bracketed or not, binds as the bare address |
| `Address` an IPv6 literal | bracketed in the URI (`quic://[fd00::2]:9095`) |
| `Transport` anything but `QUICStream`: `UDP` (also when absent), `QUICDatagram`, an unknown value | when either switch is on and `Address` is not empty: nothing is started, `Failed`, Reason `TransportNotAllowed` (journal: "egress transport `<value>` is not supported on this gateway; QUICStream only"). The rows above come first: both switches off reads `Stopped`/`Disabled`, an empty `Address` with a switch on reads `Failed`/`InvalidConfiguration`, whatever the `Transport`. The QUIC stream is the only egress this gateway implements (glossary: "QUIC stream only"). The interface keeps its three `Transport` values for other platforms |
| `Transport` `QUICStream` | the QUIC stream egress `quic://Address:Port` (`nst_gateway_set_quic_mode` stream, always); `ActuationEnabled` true opens the TCP actuation ingress on the same stream (see "One endpoint") |
| `Enabled` false, `ActuationEnabled` true | an actuation-only instance: the QUIC stream and the TCP ingress are up, no UDP telemetry ingress is added (`configure`, `gateway_runner.cpp:325-331`), so nothing is forwarded; the ready line says `telemetry muted (Enabled is false)` |
| QUIC egress | the Truststore is read first and the trust bundle is passed as the trust root (`nst_gateway_set_quic_tls`); no certificate authority is `Failed`, Reason `InvalidConfiguration`; see "Trust" |

The two switches are independent (glossary: "independent switches").
Toggling either while the other is on is a different `Desired`, so the
instance is recreated (the C API cannot add or remove an input on a running
instance). Tests: "derive: the switches are independent",
"derive: disabled, no address, Transport UDP not supported", "derive: the
Transport enum: QUICStream runs, anything else is not supported", "derive:
Address and Port make the collector URI", integration steps 3, 5 and 6. There is
no `quic_mode` or transport key in `gateway.conf`: the daemon has no other
egress to select.

### One endpoint

The NST specification (5.1, 9.5, 19) defines one endpoint and no actuation
address. The daemon listens for telemetry over UDP on the ingress object's
`Address` and `Port` when they are set (non-empty, non-zero), on
`gateway.conf` `udp_bind:udp_port` otherwise, field by field; `derive`
names the source in `Desired::ingress_source` and `apply_settings` logs
`ingress <address>:<port> from ...` whenever it changes. The source names
what the bind is: an `Address` the URI parser refuses is not taken, so the
line credits `gateway.conf` and names the refused `Address` (`... not a
host name or IP address, not taken`) while the participant reads
`Failed`/`InvalidConfiguration`. When the actuation
switch is on the TCP actuation ingress is opened on the same address and
port number (`Desired::tcp_bind`, `Desired::tcp_port`,
`runner/desired_state.hpp`; `configure`, `gateway_runner.cpp:332-343`).
UDP and TCP ports are distinct sockets, so nothing collides. There are no
separate actuation keys or properties. An IPv6 bind address is bracketed
in the TCP URI. Tests: `tests/inputs/desired_state_test.cpp` (three
cases), "derive: the ingress object wins over gateway.conf when it has a
value", runner: "QUIC egress with actuation sets mode, TLS and the TCP
ingress", "an IPv6 ingress address is bracketed in the TCP actuation URI",
integration steps 2d' and 4.

### Settle and retry

- **Settle.** A `PropertiesChanged` applied in place and every usable
  `GetAll` reply re-arm a one-shot timer of `kSettleUsec` = 300 ms
  (`schedule_apply`, `main.cpp:158-177`); a signal that triggers a new
  `GetAll` instead (invalidated property, read in flight, no complete read
  yet) does not arm it, its reply will. `apply_settings` runs once when it
  fires, on the
  complete snapshot. A Redfish PATCH that the BMC's Redfish layer writes
  as several properties is one apply.
  Test: integration step 2b (three property writes emitted back to back
  by one call to the fake settings service, so the burst never straddles
  the settle time).
- **Retry.** One timer serves two cases (`arm_retry`, `on_retry`,
  `main.cpp:104-134`): a `GetAll` that failed (not sent, or an error
  reply; `read_due`, set whether or not a snapshot was applied before,
  cleared by the next usable reply), and an instance whose start failed
  or that died (the runner's `Degraded`: the participant reads `Failed`,
  Reason `IngressUnavailable` for a bind failure of the ingress,
  `LibraryLost` for an instance that ended, `InvalidConfiguration`
  otherwise; never `Running`).
  It starts at `kRetryMinUsec` = 2 s and doubles to `kRetryMaxUsec` = 30 s;
  a settled instance, a `Stopped`/`Disabled`, a
  `Failed`/`TransportNotAllowed` or a `derive`-made `Failed`/`InvalidConfiguration`
  participant resets it (`publish_state`) unless a read is still owed.
  The timer retries a `Degraded` runner. While it starts the instance,
  the participant may briefly show `Stopped`/`LibraryNotReady` before
  reporting `Running` on success or `Failed` again on failure. The runner
  suite and integration step 2e cover recovery after a bind failure. A
  running instance whose later `GetAll` failed gets a new read before
  applying the settings again. Integration step 2c covers this read retry
  after an invalidated property.
  The runner also retries on the next apply whatever the state: a failed
  runner never treats a value as "already applied"
  (`handle_command`, `gateway_runner.cpp:363-372`). Test: "Degraded retries
  on the next apply" (runner suite).
- **Announcements.** `PropertiesChanged` carries `State`, `Reason` and
  `Connected` once per change of any of them (`ParticipantView::update`,
  `ParticipantInterface::refresh`) and nothing when nothing visible changed
  (an idempotent write or a repeated PATCH on a settled instance). A retry
  can announce `Stopped`/`LibraryNotReady` and then `Failed` again, even
  when the failure reason is the same.
  What a client waits for after a PATCH depends on the kind of PATCH: a
  switch turned on from `Stopped` or `Failed`: `State` `Running` (a start
  that failed is `Failed` with `IngressUnavailable`, `LibraryLost` or
  `InvalidConfiguration`, under retry, never `Running`); both switches off:
  `State` `Stopped`, Reason
  `Disabled`; a stored configuration that cannot run: `State` `Failed` with
  the Reason; a PATCH that changes nothing: nothing moves, nothing to wait
  for; a changed endpoint while already `Running`: no completion signal on
  the bus (see "What a PATCH means"), the journal names the live egress. Tests:
  "participant view reports a change only when State, Reason or
  Connected moved"; integration steps 2d (idempotent write: the instance is
  kept) and 6 (both switches off: `Stopped`/`Disabled`).

### Trust

The trust root for the QUIC egress comes from the Truststore: the
certificate manager's authority objects that an operator manages over
Redfish (for example DMTF `SecurityPolicy` TLS/Client/TrustedCertificates),
named by the `truststore_busname` and `truststore_path` keys. They have no
default: the Redfish truststore that authorises logins to the BMC is not a
store for the collector, so a platform names its own store (on NVIDIA BMCs
the certificate manager's `nvidiaTlsClientTrust` instance). Without them there
is no Truststore to read or watch, and the daemon logs a warning at start.

- **Read.** `apply_settings` sends `ObjectManager.GetManagedObjects` to the
  Truststore and returns (`request_truststore`); nothing waits on the loop
  thread. The reply (`on_truststore_reply`, `parse_truststore_reply`) keeps
  every object under the path that carries
  `xyz.openbmc_project.Certs.Certificate` with a non-empty
  `CertificateString`. A newer apply cancels a read still in flight.
- **Bundle.** `write_trust_bundle` concatenates the certificates in
  object-path order and writes `bundle_dir/trust-<content hash>.pem`
  (mode 0644, written to a temporary file and renamed). An unchanged trust
  set yields the same path, so the runner keeps the running instance; a
  changed one is a new path and the instance is recreated with it. An
  existing file of that name is used only when its bytes are the same (the
  name is a 64-bit FNV hash, not collision resistant), and rewritten
  otherwise. Older bundles (only files named `trust-<16 hex digits>.pem`)
  are removed, except those the runner may still read: every bundle handed
  to it since it last finished all queued applies, so a start in progress
  keeps its file. The same removal runs when the store becomes empty, and
  on the wake the runner sends once it has finished every apply it was
  handed (only the current bundle stays), which covers a deletion or a stop
  by the settings that came while the runner was busy. The Truststore is
  the only trust
  source: there is no extra CA file and no fallback to the system roots.
- **Decision.** `decide_trust` (`inputs/trust_bundle`) turns one read
  into what the daemon applies: run on the bundle, keep the bundle in use
  after a failed read, or do not start with a reason. `finish_trust` in
  `main.cpp` only applies it.
- **No certificate authority.** With no certificate in the Truststore the
  gateway does not start: `Failed`, Reason `InvalidConfiguration`, the
  journal and the `STATUS=` line say "no certificate authority for the
  quic:// collector: …". The state clears by itself when a certificate is
  installed (see "Watch"); it is not retried on the backoff timer, since
  only a Truststore change can clear it, and the runner logs it at error
  once and at debug on repeats. Without `truststore_busname` and
  `truststore_path` the same holds and the reason says "no Truststore
  configured", logged on every start attempt. While the first read is
  pending the `STATUS=` line says "reading the Truststore".
- **Watch.** `InterfacesAdded` and `InterfacesRemoved` from the
  Truststore's ObjectManager (certificate installed or deleted),
  `PropertiesChanged` of `CertificateString` (certificate replaced) and the
  Truststore service appearing (`NameOwnerChanged`) re-apply through the
  settle timer (`on_truststore_changed`). The certificate manager does not
  need to restart this daemon.
- **Failures.** What happens when the Truststore cannot be read (service
  absent or restarting, no ObjectManager at the path, a D-Bus error or
  timeout):
  - A running gateway keeps running. It stays `Running` on the trust set
    it has, telemetry keeps flowing, and the daemon logs "keeping the trust
    bundle". A failed read never stops a running gateway or cuts its
    telemetry.
  - A gateway with no trust set yet (first start, a start after the
    settings stopped it, or after a read found no certificate authority)
    does not start: `Failed`, Reason `InvalidConfiguration`, and the reason
    names the cause, `Truststore <bus> <path> unavailable: <error>`, not
    an empty store.
  - The read is retried with the backoff (2 s doubling to 30 s, then
    every 30 s, with no limit) until one succeeds, also while `Running`.
    The first successful read applies the current trust set: unchanged
    keeps the connection, changed recreates the instance, none at all is
    `Failed`, Reason `InvalidConfiguration`. Until then, a CA deleted or
    replaced during the outage is still trusted.
  - A successful read that finds no usable certificate authority, and a
    stop by the settings, forget the last trust set, so a later failed
    read cannot start the gateway with a deleted CA.
  - A bundle that cannot be written (`bundle_dir` unusable) is the runner's
    `Degraded` (`Desired::fault`): `Failed`, Reason
    `InvalidConfiguration`, the reason in the journal and the `STATUS=`
    line, retried with the backoff.
- **Collector not verified.** A trust bundle that does not hold the CA of
  the collector's certificate (wrong CA installed, collector re-issued
  under another CA, CA expired) lets the gateway start but every TLS
  handshake fails. The library retries for ever, so the gateway stays
  `Running` with `Connected` false. For a CA missing from the bundle MsQuic
  ends the handshake in its own chain check, before libnst sees the
  certificate: the library logs
  `QUIC transport shutdown with 0x<status> on host:port`, which
  `library_log_level` keeps at debug, so at info the journal names no
  reason (seen on vr-nvl-bmc, 26 Nov 2026). The library's
  line "QUIC peer certificate does not chain to the configured CA on
  host:port" (info) comes only when MsQuic accepts the chain and libnst's
  own check of the configured CA refuses it; libnst's `test_quic.cpp`
  checks that wording.

Tests: `tests/inputs/trust_bundle_test.cpp` (parser on built messages,
writer on a temporary directory, every `decide_trust` outcome, the
asynchronous request), runner "desired.run=false with fault is Degraded
with the reason, stops a running instance, and retries" and "a fault
applied again with the same reason is logged at error once, then at
debug", config "the Truststore keys are checked at load", integration
steps 1a, 1b, 4 to 4g (install, failed read retried, delete, last CA
deleted and not re-read, Truststore gone, three CAs, rotation, replace,
CAs deleted while stopped) and 7 (a retired `extra_ca_file` line, no
Truststore configured).

### Client certificate

The QUIC egress presents a client certificate when the collector requests
one (mutual TLS); a collector that requests none gets none, whatever is
installed. `client_cert_file` and `client_key_file` name the files and have
no default. On NVIDIA BMCs both keys name the file of the certificate
manager's NST client store (`nvidiaNstClient`), which holds the certificate
and its key in one PEM file and does not exist until an identity is
installed over Redfish.

- **Read.** Every apply that runs an instance reads the files
  (`read_client_identity`, `inputs/client_identity`). No certificate file
  is no identity: both paths are cleared, the gateway connects with server
  authentication only, and the journal says "no client certificate at
  `<path>`: server authentication only". A file that is there goes to the
  library, with a content hash of both files in `Desired::client_identity`.
  One key set without the other, a key file missing next to the
  certificate, or a file that cannot be read goes on as well, so the
  library refuses it at start (`Failed`, Reason `InvalidConfiguration`,
  retried), and the journal says "client certificate: `<why>`".
- **Watch.** The directory of each file is watched with inotify
  (`sd_event_add_inotify`): the file written, renamed into place, created
  or deleted re-applies through the settle timer
  (`on_client_file_changed`). The same content keeps the running
  instance; new content, or no file any more, recreates it, so a
  certificate installed, replaced or deleted applies at once, as a
  Truststore change does. Other files in the directory are ignored (the
  certificate manager keeps the key of a pending CSR next to the store
  file). A directory that cannot be watched is a warning at start; a
  change then applies at the next settings change or daemon start.
- **Private key.** The daemon reads the key only to hash it: it is not
  copied, logged or published.

Tests: `tests/inputs/client_identity_test.cpp` (no file, one file holding
both, the fingerprint following the content, what goes on to be refused),
runner "new client certificate content recreates the instance; the same
content keeps it", integration step 9 (no file, installed, written again
with the same bytes, replaced, deleted).

## What the daemon publishes

<!-- BEGIN GENERATED version -->
| contract version | bus name | interface | default object path |
| --- | --- | --- | --- |
| 3.4 | xyz.openbmc_project.Telemetry.NstGateway (placeholder) | `com.nvidia.Telemetry.Nst.Participant` | /xyz/openbmc_project/telemetry/nst_gateway |
<!-- END GENERATED version -->

Contract history: 1.0, the first published contract (the gateway-specific
`Gateway1` interface); 1.1, the `ConfigGeneration` wait rule per PATCH kind,
the settings block reduced to the five properties of the interface, the QUIC
stream as the only egress (`EgressTransport` always `QUICStream`, the
`quic_mode` key removed); 1.2, the common participant interface added next to
`Gateway1` and `EgressConnected` sampled live; 2.0, the gateway publishes the
participant interface only: `Gateway1` retired with its properties, states
and the `dbus_interface` key, the state mapping is the published contract,
the gateway-only facts (ingress, egress, the runner's names) stay in the
journal and the `STATUS=` line, counters follow later as a shared statistics
interface; 3.0, the participant interface trimmed to five properties:
`Message`, `Generation` and the method `Apply()` are dropped (the egress URI
and the runner's detail are journal text, a settings change is applied on
the settings object's `PropertiesChanged` alone), `Name` and `Role` are
constant and never announced, `Running` is defined as "configuration
accepted by the library and ingress bound", and the Reason
`IngressUnavailable` is added for a start whose ingress cannot be bound.
Dropping properties and a method is a change a client can notice, hence
the major step, as in 2.0; 3.1, QUIC egress trusts the Truststore, which
has no default store (`truststore_busname` and `truststore_path` are empty
unless the platform sets them): the trust bundle is written under
`bundle_dir` and rebuilt when a certificate is installed, replaced or
deleted, and a bundle that cannot be written is `Failed`, Reason
`InvalidConfiguration`, as is QUIC egress with no certificate authority;
the Truststore is the only trust source and `extra_ca_file` is retired;
3.2, the settings are one object per channel under the root path and
interface `gateway.conf` names (`settings_path`, `settings_interface`):
`<settings_path>/telemetry` with `<settings_interface>.Telemetry` and
`<settings_path>/actuation` with `<settings_interface>.Actuation` on every
Manager, `<settings_path>/ingress` with `<settings_interface>.Ingress` on
the BMC that hosts the gateway; the daemon reads them as one chain and
applies the complete snapshot, follows a `PropertiesChanged` of any of them
by its interface, and reads the root object itself, now the deprecated
single object of an image built before the split, only when the telemetry
object is absent; the ingress object's `Address` and `Port` win over
`udp_bind` and `udp_port` field by field when set, and the journal names
the source that won. Nothing the daemon publishes changes, hence the minor
step; 3.3, the deprecated root object is no longer read: its interface is
removed from phosphor-dbus-interfaces, so a telemetry object that is absent
is a failed read like any other error reply (the read is retried with
backoff; before the first complete read the daemon reports
`SettingsNotRead` until the objects appear, after it the last applied
settings and the reported state stay as they are) and a `PropertiesChanged`
of the root interface on the
root path is another interface under the root, ignored. Nothing the daemon
publishes changes, hence the minor step; 3.4, `client_cert_file` and
`client_key_file` may name a file that is not there yet, such as a
certificate manager client store before an identity is installed: no
certificate file means no client certificate (server authentication only)
instead of a start failure, and the files are watched, so new content
recreates the instance as a Truststore change does. Nothing the daemon
publishes changes, hence the minor step.

Any change to what the daemon publishes, to the state mapping, to a settings
property it reads, or to a configuration key is a change of `contract.json`
and bumps `contract_version` in the same commit
(`scripts/check_contract_version.sh` enforces it). The tables between
`BEGIN GENERATED` and `END GENERATED` markers come from `contract.json`
through `scripts/gen_contract.py`; the build generates `contract.hpp` from
the same file, so the code reads the interface name, the Name and the Role
from the contract.

One object on the bus name and path below (both are configuration keys; the
default bus name is the placeholder). The installed bus policy
(`data/xyz.openbmc_project.Telemetry.NstGateway.conf`) grants ownership of
the default name only: a platform that overrides `dbus_busname` installs a
matching policy file under `dbus-1/system.d` as well, or the daemon exits 1
when the bus refuses the name (`BusName::on_name_reply`, `main.cpp`),
without ever sending `READY=1`; it warns at startup when the name differs
from the default. The participant vtable is registered first and the name
is requested afterwards, asynchronously, so the object is complete when the
name arrives. `READY=1` is sent later, when the first configuration has been
applied (see "systemd").

### The participant interface

The daemon serves `com.nvidia.Telemetry.Nst.Participant`
(phosphor-dbus-interfaces,
`yaml/com/nvidia/Telemetry/Nst/Participant.interface.yaml`) on its object
and nothing else: the one interface every NST participant publishes, the
gateway and each producer alike, so a reader can find all of them by this
name alone and compose one status view without knowing the gateway or the
producers (`outputs/participant_iface.cpp`). The vtable is registered
before the bus name is requested, so the object is complete (`Stopped`,
`SettingsNotRead`) the moment the daemon's well-known name is owned; a
reader that finds participants through the object mapper sees this one
once that name is owned, since the mapper lists objects by their owning
well-known name, and not before. The interface name, the Name and the Role are
the `participant` section of
`contract.json`; the generated `contract.hpp` carries them as
`kParticipantInterface`, `kParticipantName` and `kParticipantRole`, and the
code reads them from there.

<!-- BEGIN GENERATED participant -->
| interface | source | object | Name | Role | note |
| --- | --- | --- | --- | --- | --- |
| `com.nvidia.Telemetry.Nst.Participant` | phosphor-dbus-interfaces yaml/com/nvidia/Telemetry/Nst/Participant.interface.yaml | the object at dbus.default_path, the only interface the daemon serves there | `gateway` | `Gateway` | The common read-out every NST participant publishes, found by the interface name alone: the five read-only properties Name, Role, State, Reason and Connected, and no method. Name and Role are constant; State, Reason and Connected announce their changes. Running means the library accepted the configuration and the ingress socket is bound; Connected says whether the egress to the collector is up (false while Running: the egress is being retried). An instance that is not up (the runner's Degraded) is Failed, never Running, with a Reason that clears by itself on the runner's retry. The gateway-specific facts (ingress, egress, the runner's own state names and failure text) are in the journal and in the systemd STATUS line; counters come later as a shared statistics interface. |
<!-- END GENERATED participant -->

Five read-only properties and no method, all in the PDI's vocabulary:

| Property | Value here |
| --- | --- |
| `Name` | `gateway` (constant, never in a change signal) |
| `Role` | `Gateway` (constant, never in a change signal; on the wire `com.nvidia.Telemetry.Nst.Participant.Role.Gateway`) |
| `State` | `Stopped`, `Running` or `Failed` (`participant_state`): the runner's `Stopped` is `Stopped`, or `Failed` when the stored configuration cannot be started as it is (`Desired::malformed`); the runner's `Starting` is `Stopped`; the runner's `Ready` is `Running`: the library accepted the configuration and the ingress socket is bound, whether or not the egress to the collector is up; the runner's `Degraded` (the instance is not up: create, configure or start refused, or it ended; the runner retries by itself) is `Failed`, never `Running`. |
| `Reason` | why the participant is `Stopped` or `Failed`, `None` while `Running` (`participant_reason`). `Stopped`: `Disabled` (both switches off), `SettingsNotRead` (no settings reply applied yet), `LibraryNotReady` (an applied configuration whose instance the runner is still creating). `Failed` over a `Degraded` runner (`degraded_reason`, from the runner's failure text; all three clear by themselves to `Running` on the runner's retry, the user changes nothing): `IngressUnavailable` (the start failed because an ingress socket could not be bound), `LibraryLost` (the instance ended on its own, the runner's `gateway workers ended:` text), `InvalidConfiguration` (any other create, configure or start refusal). `Failed` over a `Stopped` runner (`derive`): `TransportNotAllowed` (the stored Transport is not the QUIC stream), `InvalidConfiguration` (no endpoint while a switch is on, or an Address that is not a host name or IP address). |
| `Connected` | whether the egress to the collector is up, live: while the instance runs the host samples the library's connection counters every second (`Daemon::arm_link_poll`) and `Connected` follows it; `false` while `Running` means the egress is being retried; `false` in every other state. Always false in a build without library statistics. |

`IngressUnavailable` is recognised from the runner's failure text
(`ingress_unavailable`, `outputs/participant_iface.cpp`): the runner's
`start:` prefix for a failed `nst_gateway_start` followed by the library's
bind failure text from `libnst/src/network/socket.cpp`, `failed to bind
UDP <address>` for the telemetry ingress or `failed to bind TCP <address>`
for the actuation ingress, then the errno text. `LibraryLost` is recognised
the same way (`library_lost`) from the runner's `gateway workers ended:`
prefix (`handle_instance_ended`); any other `Degraded` detail (a create,
configure or start refusal) is `InvalidConfiguration`. Only a `Degraded`
runner reads any of the three, and a `Degraded` runner never reads
`Running`. Text matching is a stand-in until the library reports distinct
status codes (asked of the NST team, "Open asks"). The runner's own retry
of a `Degraded` start is unchanged, so the Reason clears without any action
when the port is free again or the next start succeeds.

The mapping row by row, from the runner's internal state and the `Desired`
the inputs layer derived (the table is generated from the `state_mapping`
list of `contract.json`; the code in `participant_iface.cpp` implements it
and the unit test `tests/outputs/participant_iface_test.cpp` checks it; the
runner state is what the journal and the `STATUS=` line show):

<!-- BEGIN GENERATED participant_states -->
| runner state (journal) | condition | Participant State | Reason | Connected |
| --- | --- | --- | --- | --- |
| `Starting` | no settings reply applied yet (the runner's reason: settings not read yet, or the read problem) | `Stopped` | `SettingsNotRead` | false |
| `Starting` | a configuration is applied and the runner is creating its instance | `Stopped` | `LibraryNotReady` | false |
| `Stopped` | both Enabled and ActuationEnabled false (Desired::run false, not malformed) | `Stopped` | `Disabled` | false |
| `Stopped` | Desired::malformed with Desired::transport_not_allowed (Transport is not QUICStream) | `Failed` | `TransportNotAllowed` | false |
| `Stopped` | Desired::malformed otherwise (no endpoint while a switch is on, or an Address that is not a host name or IP address) | `Failed` | `InvalidConfiguration` | false |
| `Ready` | the library accepted the configuration and the ingress is bound, workers running; the collector connection may or may not be up | `Running` | `None` | the library's connection sample, every second |
| `Degraded` | the start failed because an ingress socket could not be bound (the runner's detail starts with 'start: failed to bind UDP' or 'start: failed to bind TCP'); the runner retries by itself (2 s doubling to 30 s) and clears it to Running when a retry binds the port, the user changes nothing | `Failed` | `IngressUnavailable` | false |
| `Degraded` | the instance ended on its own (the runner's detail starts with 'gateway workers ended: '); the runner retries by itself (2 s doubling to 30 s) and clears it to Running when a start succeeds, the user changes nothing | `Failed` | `LibraryLost` | false |
| `Degraded` | any other create, configure or start refusal (a URI the library rejects), or no certificate authority for QUIC egress (no certificate in the Truststore, no Truststore configured, or a Truststore that cannot be read before any trust set is in use), or a trust bundle that cannot be written (Desired::fault; the runner's detail starts with 'no certificate authority for the quic:// collector: ', 'Truststore ' or 'trust bundle: '); a store that was read and holds no certificate authority, or no Truststore configured, waits for a Truststore or configuration change, anything else is retried by the runner (2 s doubling to 30 s), also on the next settings change and the next Truststore change, and clears to Running when a start succeeds | `Failed` | `InvalidConfiguration` | false |
<!-- END GENERATED participant_states -->

`PropertiesChanged` (`org.freedesktop.DBus.Properties`) carries `State`,
`Reason` and `Connected` whenever one of them moved
(`ParticipantInterface::refresh`) and is not emitted otherwise; `Name` and
`Role` are constant (`SD_BUS_VTABLE_PROPERTY_CONST`) and never in it.

The interface has no method. A settings change is applied on the settings
object's `PropertiesChanged` (after the settle time) and on the daemon's own
retry timer; there is no trigger to call and nothing a client can do on this
object but read it. The settings objects are the only input.

What is not on the bus any more, and where it went: the ingress address and
port, the egress URI and transport, the runner's state names and the
configuration counter were the `Gateway1` properties of contract 1.x; the
operator line `Message`, the change counter `Generation` and the trigger
`Apply()` were on the participant in contract 2.0. The egress URI, the
ingress and the runner's names and failure text are in the journal
("ready: egress quic://... udp ingress ...", "stopped: ...", "start: ...")
and the systemd `STATUS=` line; the connection state is `Connected`; a
change is announced by `PropertiesChanged` of `State`, `Reason` or
`Connected`. Frame and drop counters were never on the bus; they come later
as a shared statistics interface, together with the connection-state query
asked of the library.

## Configuration file

`/etc/nst/gateway.conf` (or the path given as the only argument), key=value,
`#` comments. Every key is optional. These keys are not NST settings: they
say where the settings live, where the daemon listens, and where it
publishes.

The loader (`load_config_file`, `inputs/config_file.cpp`) reports each of
these as a startup error `line N: ...` naming the key: an unknown key (a
retired key of an earlier contract, listed below, is the one exception:
accepted, ignored, warned about); a key given twice (there is no "last one
wins"); an empty value for a key whose
default below is not empty (only `truststore_busname`, `truststore_path`,
`quic_server_name`, `client_cert_file` and `client_key_file` may be
empty); a `truststore_busname` that is not a bus name or a
`truststore_path` that is not an object path; a value of the wrong
type. Only a missing directory entry (`ENOENT`) means "no file, defaults
apply". A parent that is not a directory, a dangling symlink, a directory,
a FIFO or device, a file the daemon may not read, or a file over 1 MiB is an
error, so the daemon never runs with defaults in place of a configuration
it was given. Tests: `tests/inputs/config_file_test.cpp`;
`tests/contract/gateway_conf_test.py` keeps `data/gateway.conf` equal to the
table. The ingress keys `udp_bind` and `udp_port` also bind the TCP
actuation ingress; see "One endpoint". There is no interface key: the
object carries the participant interface, whose name is fixed by
phosphor-dbus-interfaces.

<!-- BEGIN GENERATED config -->
| key | default | meaning |
| --- | --- | --- |
| `bus` | `system` | D-Bus bus for everything: system, or session for native tests. |
| `settings_busname` | `xyz.openbmc_project.Settings` | Service that hosts the settings objects. |
| `settings_path` | `/xyz/openbmc_project/telemetry/nst` | Root object path of the settings objects: `<settings_path>/telemetry`, `/actuation` and `/ingress`. |
| `settings_interface` | `xyz.openbmc_project.Telemetry.Nst` | Root interface of the settings objects: `<settings_interface>.Telemetry`, `.Actuation` and `.Ingress`. The production root is com.nvidia.Telemetry.Nst. |
| `truststore_busname` | (empty) | Certificate manager service holding the authority certificates the QUIC egress trusts. No default: the platform names its store; empty means no Truststore. |
| `truststore_path` | (empty) | Root path of the store's certificate objects. No default, set together with truststore_busname. |
| `bundle_dir` | `/run/nst` | Directory for the generated trust bundle. |
| `dbus_busname` | `<namespace>` | Bus name the daemon owns; defaults to the namespace (placeholder, see dbus.namespace_note). |
| `dbus_path` | `/xyz/openbmc_project/telemetry/nst_gateway` | Object path the daemon publishes; it carries the participant interface and nothing else. |
| `udp_bind` | `0.0.0.0` | Bind address for UDP telemetry ingress when the settings ingress object has no Address; the TCP actuation ingress binds the same address. |
| `udp_port` | `10001` | UDP telemetry ingress port when the settings ingress object has no Port; the TCP actuation ingress uses the same port number. |
| `udp_rcvbuf` | `0` | SO_RCVBUF request for UDP ingress sockets; 0 keeps the system default. |
| `quic_server_name` | (empty) | SNI / certificate name override; empty uses the endpoint host. |
| `client_cert_file` | (empty) | Client certificate for mutual TLS (optional), presented when the collector requests one. It may be a file another service manages, such as a certificate manager client store: no file means no client certificate (server authentication only). The directory is watched; new content recreates the instance, the same content keeps it. |
| `client_key_file` | (empty) | Private key of client_cert_file, set together with it; the same path when one file holds the certificate and the key. |
| `log_level` | `info` | error, warning, info or debug. |
<!-- END GENERATED config -->

Upgrading: a `gateway.conf` from an image of contract 1.x may still set
`dbus_interface` (retired with `Gateway1` in 2.0). The daemon accepts the
line, ignores the value and logs one warning, so the installed file keeps
loading and the daemon does not restart in a loop on a file that worked
before; remove the line when the platform package is next updated. The
earlier `quic_mode` key (gone with the datagram egress) is an unknown key:
the daemon refuses the file and exits, and the supervisor restarts it until
the line is removed.

<!-- BEGIN GENERATED retired_config -->
| retired key | retired in contract | what the daemon does |
| --- | --- | --- |
| `dbus_interface` | 2.0 | Interface name of the retired Gateway1 interface. A gateway.conf from an earlier image may still set it: the daemon accepts the line, ignores the value and logs one warning naming the key as retired, so an installed file keeps loading across the upgrade. Remove the line; any other unknown key is still an error. |
| `extra_ca_file` | 3.1 | A PEM file trusted next to the Truststore. The Truststore named by truststore_busname and truststore_path is the only trust source since 3.1, so a CA cannot stay trusted after it is deleted over Redfish: a gateway.conf from an earlier image may still set the key; the daemon accepts the line, ignores the value and logs one warning naming the key as retired. Install the CA into the Truststore instead. |
<!-- END GENERATED retired_config -->

`truststore_busname` and `truststore_path` name the certificate store to
trust and have no default: a platform points both keys at the store that
keeps the collector's authorities. See "Trust" for how `bundle_dir` takes
part.

## systemd units

CMake generates `nst-gateway-openbmc.service` from
`data/nst-gateway-openbmc.service.in` with the configured executable and
configuration paths (quoted) and installs it to
`NST_OPENBMC_SYSTEMD_UNIT_DIR` (see "Build"). The unit and the code agree
on these points:

| unit | daemon |
| --- | --- |
| `Type=notify`, `TimeoutStartSec=60` | `READY=1` goes out once, when the first configuration has been applied (the participant reads `Running`, `Stopped`/`Disabled` or `Failed`; no longer `SettingsNotRead`), not when the bus name is owned (`publish_state`, `main.cpp`). A daemon that never gets there is a start timeout and is restarted. |
| `WatchdogSec=30` | `watchdog_interval_usec` (`outputs/systemd_notify.cpp:20-25`) reads `WATCHDOG_USEC` and pings at half of it. When a watchdog is configured, `on_watchdog` pings only while the worker has been inside one library call for at most 10 s (`kWorkerStallLimit`); beyond that it logs and exits 1 so systemd restarts the unit now rather than at the watchdog deadline. Without `WatchdogSec` there is no timer and no stall check. |
| `TimeoutStopSec=10` | On SIGTERM or SIGINT the daemon sends `STOPPING=1` and leaves the loop (`on_signal`); teardown waits at most 2 s for the worker (`GatewayRunner::stop`). `TimeoutStopSec` is the backstop for a hang in the bus close, not the normal stop time, which is under a second. |
| `Restart=always`, `RestartSec=2`, `StartLimitIntervalSec=0` | Exit code 0 on a clean stop. Exit 1 on a configuration or bus error at start, when the bus connection is lost (the daemon matches the connection's `Disconnected` signal, `on_disconnected`, `main.cpp:373-379`, and leaves through its normal teardown; there is no reconnect), when the bus refuses the name, when the worker does not confirm the stop within 2 s, and when the worker is stuck. Every one of those is a restart; an explicit `systemctl stop` is not. |
| `STATUS=` | `STATUS=<runner state>: <endpoint or error>` on every change (`publish_state`), in the runner's own names (`Stopped`, `Starting`, `Ready`, `Degraded`); the bus shows the participant vocabulary. |
| `RuntimeDirectory=nst` | `bundle_dir` defaults to `/run/nst`; the trust bundle `trust-<content hash>.pem` is written there (see "Trust"). |

The unit carries the usual hardening (`NoNewPrivileges`, an empty
`CapabilityBoundingSet`, `ProtectSystem=strict`, `ProtectHome`,
`PrivateTmp`, `ProtectKernel*`, `RestrictNamespaces`, `RestrictRealtime`,
`LockPersonality`, `SystemCallArchitectures=native`,
`RestrictAddressFamilies=AF_UNIX AF_INET AF_INET6 AF_NETLINK`); the ports
are above 1024, so no capability is needed. The daemon still runs as root
because the installed bus policy grants the bus name to root; a dedicated
service user is a follow-up together with the policy change. The hardening
set is not yet verified on a BMC image.

Logs go to stderr with `<N>` level prefixes, so journald records the level.
Messages from the library's diagnostic callback that contain `fail`, `error`,
`retry`, `refused`, `timed out`, `unreachable` or `rejected` are logged at
info (`library_log_level`, `gateway_runner.cpp:48-57`); its per-packet
chatter needs `log_level=debug`.

## Build

```bash
cmake -S libnst -B build -DNST_BUILD_OPENBMC_EXTENSION=ON
cmake --build build --target nst-gateway-openbmc
```

Dependencies, all from the build environment: `libsystemd` (sd-bus, sd-event,
sd-daemon), a C++17 compiler, Python 3 for the contract generator. No
sdbusplus, no phosphor-dbus-interfaces bindings: the interfaces are registered
by name, as entity-manager does, so the daemon builds outside an OpenBMC tree.
With `NST_ENABLE_STATISTICS=ON`, the participant's `Connected` is derived
from the connection counters (`egress_connected_locked`); without it the
property is always false.

Install directories for the unit and the bus policy are cache variables,
`NST_OPENBMC_SYSTEMD_UNIT_DIR` and `NST_OPENBMC_DBUS_POLICY_DIR`. Their
defaults come from the `systemd` and `dbus-1` pkg-config files when those
directories lie under `CMAKE_INSTALL_PREFIX` (the OpenBMC case, prefix `/usr`),
stored relative to the prefix so `DESTDIR` staging and the CPack archive work;
otherwise the conventional `lib/systemd/system` and `share/dbus-1/system.d`
under the prefix are used with a configure-time warning, and a native install
to `/usr/local` sets `-DNST_OPENBMC_DBUS_POLICY_DIR=/usr/share/dbus-1/system.d`
by hand because the system bus does not read `/usr/local/share`. A value
given on the command line is taken exactly as typed (the variables are
strings, so a relative value stays relative; check with
`grep NST_OPENBMC_ build/CMakeCache.txt`), and pkg-config is not consulted.
Under Yocto, `PKG_CONFIG_SYSROOT_DIR` is stripped from the pkg-config paths.
The `ExecStart` paths in the unit are the configure-time layout, like
`libnst.pc`.

## Running natively

```bash
cmake -S libnst -B build -DNST_BUILD_OPENBMC_EXTENSION=ON -DNST_ENABLE_TESTS=ON
cmake --build build
# 7 tests, about 25 s
ctest --test-dir build -R openbmc_extension --output-on-failure
```

The seven tests are listed in `tests/CMakeLists.txt`: three contract checks
(`contract_schema`, `contract_gateway_conf`, `contract_readme`), `inputs`,
`outputs`, `runner` and `integration`. The session-bus tests need
`dbus-run-session` and `busctl`; the integration test also needs Python 3
with `dbus` and `gi` (`run_session_bus.sh:18-21`); each skips with exit 77
when a tool is missing. For ThreadSanitizer configure a second build
directory with `-DCMAKE_CXX_FLAGS="-fsanitize=thread -g -O1"` and run
`nst_ext_runner_test` from it; the runner suite is expected clean.

`tests/integration/run_session_bus.sh` starts a private session bus, a fake
settings service hosting the channel objects
(`tests/integration/fake_settings.py`, "split") and the daemon with
`bus = session` and loopback ingress port 47771, with a private notify
socket standing in for systemd. It checks the published object against
`contract.json` (`tests/contract/conformance.py`: the participant interface
with its five properties and no method, Name and Role as in the contract,
no other interface of the daemon's own; `Message`, `Generation` and
`Apply()` absent from the wire), then, the state through the participant
interface and the egress URI and the runner's reasons through the daemon's
log: a telemetry settings object whose first two `GetAll` fail
(`Stopped`/`SettingsNotRead`, no `READY=1`, a signal before the first read
is not applied, the retry reads it; the first read, `Enabled` without an
`Address`, is `Failed`/`InvalidConfiguration`); enable on the QUIC stream
(`Running`, `Connected` false, the journal names the egress and the UDP
ingress); port change (new egress in the journal); a burst of three writes
(one apply: one "ready" line); a failed `GetAll` after an invalidation is
read again on the retry; an idempotent write (no new instance); the ingress
port held by another process while the instance is re-enabled
(`Failed`/`IngressUnavailable`, the library's `start: failed to bind UDP
127.0.0.1:47771` text in the journal; the port released: `Running` on the
daemon's retry alone); an `Address` that is not a host name or IP address
(`Failed`/`InvalidConfiguration`, "cannot be parsed" in the journal, a good
`Address` clears it); `Transport` `UDP` and `QUICDatagram` not supported
(`Failed`/`TransportNotAllowed`, the journal names the transport); QUIC
stream with actuation (`Running`, TCP ingress on 127.0.0.1:47771, no bundle
file written); telemetry off with actuation on (`Running`, "telemetry
muted"); both off (`Stopped`/`Disabled`); SIGTERM (exit 0 within 5 s,
`STOPPING=1`); fresh daemons with a retired `extra_ca_file` line and with
no Truststore configured; the ingress object winning over `gateway.conf`
and handing back; a fresh daemon against a settings service without a
telemetry object (`fake_settings.py` "no-telemetry": a failed read naming
the telemetry object, `Stopped`/`SettingsNotRead`, no `READY=1`, nothing
applied, retried after 2 s, and read once the service comes back with the
object).
`conformance.py` also works against a real BMC over `busctl --system`.

Tests mirror the layers:

```text
tests/
├── contract/      contract_schema_test.py (the file is well formed),
│                  gateway_conf_test.py (data/gateway.conf equals the table),
│                  conformance.py (live introspection: the participant
│                  object against contract.json)
├── runner/        fake_gateway_api (a fake C API, link-time substitution) and
│                  the state-machine tests; never the real library
├── inputs/        config_file_test (file loader, no bus), desired_state_test,
│                  settings_source_test (parsing and derive()),
│                  trust_bundle_test (GetManagedObjects parser, bundle writer);
│                  the [bus] cases open a private session bus and skip
│                  without one; no fake service
├── outputs/       the façade introspected against the generated constants
└── integration/   the real daemon on a private session bus with
                   fake_settings.py and fake_truststore.py
```

A change in a directory adds or changes tests in the matching `tests/`
directory; a change to `contract.json` must pass `conformance.py` against
the running daemon; no test outside `tests/integration/` opens a network
socket or links the real library. C++ tests use the repository's vendored
Catch2.

## Porting guide: this daemon on a partner BMC, OpenBMC or another stack

A partner's BMC either runs OpenBMC or another stack; the daemon serves
both, in two different ways.

**On OpenBMC.** Build the daemon as it is ("Build"), install the unit, the
bus policy file and `/etc/nst/gateway.conf` ("systemd", "Configuration
file"), and provide the settings objects ("Contracts with the BMC", "What
the platform provides": the interface definitions, persisted
settings-manager objects, the Redfish mapping).
Names that differ from the defaults (settings bus name, path or interface;
the daemon's own bus name or path) can be overridden in `gateway.conf`. The
ingress address and port in `gateway.conf` (`udp_bind`, `udp_port`) are the
fallback: a non-empty `Address` or non-zero `Port` on the ingress object
wins over them (`derive`), so on a BMC that hosts the ingress object the
bind is changed on that object, not in `gateway.conf`. The daemon's
Participant interface is fixed. A different `dbus_busname` needs a matching
policy file.

**On another stack.** Keep the runner and the contract, replace the two
thin layers that speak sd-bus and systemd, and rewrite the wiring in your
loop. The daemon is three layers in three directories. `CMakeLists.txt` declares
each layer's dependencies as link rules. One is enforced by the build:
`nst_gateway.h` is on no include path but the runner's
(`CMakeLists.txt:47-51`), so an `inputs/` or `outputs/` file that includes
it fails to compile. The others (no `inputs/` header in `outputs/`, no D-Bus
or systemd header in `runner/`) are not enforced by the final link of the
three libraries into one executable; they are checked from the includes.

| directory | what it holds | links | must never |
| --- | --- | --- | --- |
| `runner/` | `gateway_runner`: the state machine over the `libnst_gateway` C API; `desired_state.hpp`: the one value type shared with the inputs layer | `nst_gateway`, threads | include a D-Bus, systemd or file header; log directly (it receives a log sink) |
| `inputs/` | `config_file`: the key=value file; `settings_source`: the settings object to `Desired`; `trust_bundle`: the Truststore certificates to one PEM file, and the trust decision (`decide_trust`) | `libsystemd` (sd-bus), the generated contract header, `outputs/log` | include `nst_gateway.h` |
| `outputs/` | `dbus_iface`: the façade, built from the generated constants and fed by a plain view; `systemd_notify`; `log` | `libsystemd`, the generated contract header | include `nst_gateway.h` or anything from `inputs/` |
| `main.cpp` | wiring only: config, inputs, runner, outputs on one sd-event loop | all three | hold logic |

Two checks anyone can make from the includes alone: only `runner/`
includes `nst_gateway.h` and no other file names a library symbol; no file
includes a Redfish, HTTP or vendor header, and no string in the tree names a
satellite controller, an HMC or a vendor path.

Only one of the three layers depends on OpenBMC; the other two are the part
a BMC on another stack takes as is.

| layer | depends on | on another stack |
| --- | --- | --- |
| `runner/` | the `libnst_gateway` C API and the C++ standard library; nothing else | **take as is.** `runner/gateway_runner.cpp` is complete: create, configure, start, stop, the wait thread that notices an instance dying, the states `Stopped`, `Starting`, `Ready`, `Degraded`, the error text. It compiles on any Linux with the library and a C++17 compiler. Its only inputs are a `Desired` value and a log callback; its only outputs are the snapshot (its state, error text, applied value, egress connection flag), which the outputs layer maps onto the participant. |
| `runner/desired_state.hpp` | nothing | **take as is.** The value type your configuration source has to produce. Every field is something the C API needs; none is an OpenBMC concept. |
| `inputs/` | sd-bus for the settings object; the config-file parser depends on nothing | **replace** `settings_source` and `trust_bundle` with whatever your BMC uses for configuration and trust roots (a JSON file, your management agent, your certificate store). Each produces one thing: a `Desired` value, or a path to one PEM file. `config_file` is plain C++ and can stay. |
| `outputs/` | sd-bus for the bus name and the participant façade, `sd_notify` for systemd, stderr for the log | **replace** `dbus_iface`, `participant_iface` and `systemd_notify` with your IPC and your supervisor; publish the same five participant properties, with the state mapping of `contract.json`, over your transport so your management layer reads the same facts. The pure part of `participant_iface.cpp` (`participant_state`, `participant_reason`, `ingress_unavailable`, `ParticipantView::update`) can stay. `log` can stay. |
| `main.cpp` | sd-event | **rewrite in your loop.** It is wiring: read config, build inputs, create the runner, create outputs, settle configuration changes and call `runner.apply()`, watch the runner's `wake_fd()` and call `runner.on_wake()` then `snapshot()`, exit on SIGTERM. Any loop that can watch a file descriptor works. |
| `contract.json` | nothing | **keep.** The participant interface, its state mapping and what the daemon reads are the shared vocabulary between BMC stacks, whatever the transport; what the daemon expects from the platform around it is in one place, "Contracts with the BMC", and is not repeated here. A partner that publishes the same participant under a different IPC still implements this contract. |

The behaviour that is hard to get right (the ordering of configure and
start, the recreate-on-change rule forced by the C API, noticing a dead
instance, the state meanings, bounded teardown) lives in `runner/` and is
tested against a fake C API in `tests/runner/`. The parts that differ per
BMC, where configuration comes from and how state is shown, are the thin
ones. A port is two new files in `inputs/`, two in `outputs/` and a
`main.cpp`. What the daemon does not contain on any BMC: knowledge of
satellite controllers, Redfish, or vendor policy. Those stay in the
platform's own layer.

## Contributing

A change to anything the daemon publishes or reads, or to the state mapping, is
a contract change. Run
these steps from this directory, `libnst/extensions/openbmc/`:

1. edit `contract.json` and bump `contract_version`;
2. run `python3 scripts/gen_contract.py readme contract.json README.md` and
   commit the regenerated tables with the code (the header is generated at
   build time);
3. `scripts/check_contract_version.sh` must pass; `ctest` runs the README
   freshness check (`openbmc_extension_contract_readme`) and the live
   conformance test.

Prose outside the markers is edited by hand; the generated blocks are not.
Keep the daemon free of platform, vendor and Redfish knowledge; that belongs
to the platform layer. A change in a layer directory comes with its tests in
`tests/<layer>/`; a change that crosses a layer boundary (a new field in
`desired_state.hpp`, a new property) touches the contract and is agreed
between the NST team and the platform integrators.

## Open items

1. `AllowedTransports`. The settings interface is planned to gain an
   `AllowedTransports` property (an array of `Transport` values) that the
   machine's settings defaults set, not the operator: the platform's egress
   policy, `QUICStream` only on a BMC, UDP on a satellite controller. It
   exists so the Redfish layer can reject a non-allowed transport at PATCH
   time and so the policy is visible on the bus. Once the interface has it,
   `derive()` honours it; the QUIC-stream-only rule stays enforced in code
   either way, and when the property disagrees with that rule the rule wins
   and the participant reads `Failed`, `TransportNotAllowed`.

## Open asks to the NST team

1. A vendor-neutral D-Bus bus name for this daemon. `xyz.openbmc_project`
   is reserved for phosphor-dbus-interfaces and a vendor name is wrong for a
   generic daemon; the placeholder is marked in `contract.json`. The
   interface itself is the participant interface of phosphor-dbus-interfaces
   and is not affected.
2. A CI job that configures with `NST_BUILD_OPENBMC_EXTENSION=ON` and runs
   the `openbmc_extension` tests, so this directory is compiled upstream.
3. A connection-state query in the gateway C API that does not depend on
   statistics, so the participant's `Connected` is meaningful in every
   build, and a peer-loss signal so that a lost collector connection is
   visible beyond `Connected`. Frame and drop counters for a shared
   statistics interface belong to the same ask.
4. A distinct status code (or error class) from `nst_gateway_start` for an
   ingress that cannot be bound, so the participant's `IngressUnavailable`
   is derived from the code instead of the text of `socket.cpp`
   (`ingress_unavailable`, `outputs/participant_iface.cpp`).
