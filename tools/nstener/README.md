<!--
SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES. All rights reserved.
SPDX-License-Identifier: Apache-2.0
-->

# nstener

## Purpose

`nstener` is a small UDP, TCP, or QUIC listener that uses libnst's
`NetworkTransport` to handle `TEL` container framing and receive **NST
wire-format** payloads. It prints the **FlatBuffers** telemetry carried
inside them (`Timeseries`, `SensorManifest`, and raw payloads) to
standard output. `--transport quic` and its options exist only in a build
with `NST_ENABLE_QUIC=ON`, the default. Use it to inspect what another process
is actually sending on the wire without writing a custom listener or standing
up a full NST environment.

OCP (`42623`) type 1 payloads are verified as direct `Timeseries` roots, with
device identity in `device_uuidv8` and readings and snapshots in the same table.
OCP type 2 payloads are decoded as `SensorManifest`. NVIDIA (`5703`) type 3
payloads carry aggregates. Other IANA/type pairs are treated as raw payloads.

## Links against

- The tools build of `nst_network` and `nst_uri` (linked statically)
- `nst::schemas_cpp` (generated schema bindings and FlatBuffers runtime)
- `fmt::fmt` (header-only formatting)

## Build

```bash
cmake --build . --target nstener
```

The executable is produced at `tools/nstener` inside the build tree.

Nstener and its standalone transport always enable statistics and share one
statistics object. The summary is available regardless of
`NST_ENABLE_STATISTICS`, which defaults to `OFF` for libnst and
libnst_gateway.

## Usage

```text
nstener [--transport udp|tcp|quic] [--port|-p <port>]
       [--host|-b <bind_address>] [--connect]
       [--cert <file> --key <file>] [--ca <file>]
       [--server-name <name>] [--quic-mode datagram|stream]
       [--summary|-q] [--print-timestamps|-t]
```

`nstener` defaults to UDP on `0.0.0.0:9091`. Select TCP with
`--transport tcp`, or QUIC with `--transport quic`. A QUIC listener requires
`--cert` and `--key`. `--ca` makes the listener require a client
certificate. `--quic-mode` is `datagram` (the default) or `stream`.

`--connect` reverses the role for TCP and QUIC: `nstener` connects to a
publisher listening at `--host` and `--port` (for example libnst with
`tcp://...?listen`, or a gateway whose QUIC output listens) and reconnects
when it drops. With QUIC, `--ca` then verifies the server, `--cert` and `--key`
are an optional client certificate, and `--server-name` overrides the TLS
server name. The startup line reads `nstener connecting to` instead of
`nstener listening on`.

Each manifest `Sensor` line and each `Timeseries` line ends with
`device_urn=`, the 32 hex digits of the device's 16 wire bytes (the form
`actuate` prints), and instance arrays sent in interval mode add a
`first_instance_interval_ms:` line.
Missing or unknown transport values are rejected. TCP uses libnst's
container handshake and payload framing without TLS. Ports must be in
the range 1024-65535.
`--summary` suppresses per-payload output (counters are still tracked),
and `--print-timestamps` emits `latency_recv` lines for
timeseries payloads. Press **Ctrl-C** to stop; a summary of received traffic is
printed on exit.

For a TCP listener:

```bash
nstener --transport tcp --host 127.0.0.1 --port 9091
```

In another terminal, publish NVML telemetry to that TCP listener with
[`nstoscope`](../nstoscope/README.md):

```bash
nstoscope --endpoint tcp://127.0.0.1:9091
```

For UDP, omit `--transport tcp` from the listener command and use
`--endpoint udp://127.0.0.1:9091` for the publisher.

For a QUIC listener:

```bash
nstener --transport quic --host 127.0.0.1 --port 9091 \
    --cert server.pem --key server.key
```

The publisher connects to `quic://127.0.0.1:9091` and trusts that
certificate. Add `--quic-mode stream` on the listener to receive one
bidirectional stream instead of datagrams.

The summary retains these labels:

```text
summary:
  total datagrams:      267
  invalid datagrams:    0
  total payloads:       267
  invalid payloads:     0
  sensor payloads:      1
  timeseries payloads:  266
  aggregate payloads:   0
    window reading:    0
    instance reading:  266
    snapshot:          0
  raw payloads:         0
```

`total datagrams` counts every received UDP or QUIC datagram, including
rejected ones. For TCP, and for QUIC stream mode, it counts one accepted
container header per connection direction; each reconnect contributes
another count when its header is accepted. `invalid datagrams` counts
rejected UDP and QUIC datagrams. These are dropped before decoding.
`invalid payloads` counts schema validation failures in delivered
payloads.

See the top-level [README.md](../../README.md) for a worked `nstener` +
`api_demo` example.

## Type 3 aggregates

NVIDIA type 3 payloads are verified as `AggregateSystemReadings` before decoding.
The receiver prints each system identity and its nesting depth, then decodes
all `Timeseries` leaves using the same reading, window, snapshot, and latency
handlers as type 1. UUID vectors of 16 bytes are displayed in canonical text
form.

`total payloads` counts each wire payload record once. `aggregate payloads`
counts valid top-level aggregate wire payloads, excluding nested wrappers.
`timeseries payloads` counts valid direct timeseries and every timeseries leaf
inside aggregates. These categories overlap: adding timeseries and aggregate
counts does not give the wire payload total.

`window reading` counts every individual window entry across direct timeseries
and aggregate leaves. `instance reading` and `snapshot` retain their existing
per-timeseries counting rules, including aggregate leaves. Verification also
runs in `--summary` mode. Invalid aggregates are counted as invalid payloads
without partial child decoding.

To receive type 3 from either demo over UDP:

```bash
nstener --host 127.0.0.1 --port 9091
api_demo --host 127.0.0.1 --port 9091 \
    --system-uuid 00112233-4455-6677-8899-aabbccddeeff
```

Run the manual demo/receiver integration check with:

```bash
cmake --build build --target run_gateway_integration_test
```

The C++ integration suite exercises both C and C++ demos with aggregation
enabled and disabled, malformed UUID options, and decoding by the real receiver.
It uses `stdbuf` to capture receiver output and is excluded from default CTest.

The QUIC payload round trip forks `nstener` and is also excluded from default
CTest. Run it with:

```bash
cmake --build build --target run_nstener_quic_test
```
