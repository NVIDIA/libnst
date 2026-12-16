<!--
SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES. All rights reserved.
SPDX-License-Identifier: Apache-2.0
-->

# nstigator

## Purpose

`nstigator` is the traffic generator used by libnst's functional QA. It
drives the libnst C++ API in several modes (correctness, burst, throughput,
negative, latency, soak, devices, actuation, schema) and prints
machine-readable counters (for example `nstigator_expected_total_datagrams=...`)
that the end-to-end scripts under `scripts/qa/e2e/` assert against. It ships in
the `libnst_qa` package component alongside those scripts.

## Links against

- `nst` (the libnst shared library)
- `nst_uri` (percent-encoding of QUIC URI values, linked statically)
- `fmt::fmt` (header-only formatting)

## Build

```bash
cmake --build . --target nstigator
```

The executable is produced at `tools/nstigator` inside the build tree.

## Usage

```text
nstigator <mode> [options]
```

Modes:

- `correctness` - print a correctness summary
- `burst` - run a timed burst (optionally paced with `--rate` dispatches/s)
- `throughput` - run a timed burst with throughput (`--case 1..6`, optionally
  paced with `--rate` dispatches/s)
- `negative` - send malformed UDP probes
- `latency` - run a timed burst emitting `latency_send` lines (optionally
  paced with `--rate` dispatches/s)
- `soak` - run a timed soak
- `devices` - two devices sharing the signed sensor IDs `0`, `-1`,
  `INT32_MIN`, and `INT32_MAX`, an interval-mode reading, a partial manifest
  (`DispatchSensorManifest`) for a late sensor, and the manifest and telemetry
  after `RemoveDevice`
- `actuation` - register a CPU knob (UUID of sixteen `0xc0` bytes, index 0)
  and two GPU knobs (sixteen `0xa0` bytes, indexes 0 and 1) on device
  `(5703, 1, --device-id)`, connect the
  actuation channel to `tcp://host:port` (or listen with `--listen`), and print
  one `nstigator_actuation` line per requested knob until `--seconds` elapse or
  SIGINT/SIGTERM; positive watts succeed and others are `INVALID_VALUE`
- `schema` - load `--schema-db`, resolve `--instance`/`--sensor` (default
  `GPU_1`/`temp`) on the HMC device, and send its manifest and one reading

Common options: `--host|-h <address>` (destination address, default
`127.0.0.1`), `--port|-p <port>`
(destination port, default `29437`, overridable via `NSTIGATOR_PORT`),
`--count`, `--case`, `--seconds`, `--rate`, and `--soak-manifest-every`. Run
`nstigator` with no arguments to print full usage.

Select UDP (the default), TCP, or QUIC with `--transport udp|tcp|quic`. TCP uses
libnst's container framing; TCP and QUIC wait up to five seconds for the
initial connection. QUIC exists only in a build with `NST_ENABLE_QUIC=ON` and
takes `--ca` (the CA that verifies the server), `--cert` and `--key` (a client
certificate for mutual TLS), `--server-name`, and `--quic-mode
datagram|stream`, which are percent-encoded into the `quic://` URI. QUIC
datagram mode keeps the negotiated packet size instead of 10,240 bytes.

Other options:

- `--listen` makes TCP publishing (and the actuation channel) listen on
  `tcp://host:port?listen` for the peer to connect.
- `--system-uuid UUID` sets `SYSTEM_UUID`, so telemetry leaves as type 3
  aggregates.
- `--auto-send` (burst) enables `TELEMETRY_AUTO_SEND` (100 ms) and
  `MANIFEST_AUTO_SEND` (500 ms) instead of dispatching each value, and prints
  `nstigator_auto_send_values=`.
- `--continue-on-failure` (burst, soak) counts failed dispatches in
  `nstigator_failed_dispatches=` instead of exiting with status 2.

The `negative` mode requires UDP. Existing counter names remain unchanged,
but `*_datagrams` expectations count publishing dispatches, not TCP containers.
Compare them with nstener's datagram totals only for UDP. For TCP, validate
payload counts instead: nstener counts one container per accepted connection.

TCP burst, throughput, latency, and soak runs also refresh the manifest every
five seconds, checked at the next publishing iteration. A reconnected collector
therefore receives metadata on a later refresh; telemetry can arrive first.
Low publishing rates can delay the refresh beyond five seconds. These refreshes
are included in the printed metadata and dispatch totals. UDP retains its
explicit manifest cadence for repeatable datagram counts.

For example, start `nstener --transport tcp --port 29437`, then run
`nstigator burst --transport tcp --port 29437 --count 5`.
