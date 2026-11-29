<!--
SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES. All rights reserved.
SPDX-License-Identifier: Apache-2.0
-->

# nstigator

## Purpose

`nstigator` is the traffic generator used by libnst's functional QA. It
drives the libnst C++ API in several modes (correctness, burst, throughput,
negative, latency, soak) and prints machine-readable counters (for example
`nstigator_expected_total_datagrams=...`) that the end-to-end scripts under
`scripts/qa/e2e/` assert against. It ships in the `libnst_qa` package
component alongside those scripts.

## Links against

- `nst` (the libnst shared library)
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
- `throughput` - run a timed burst with throughput (`--case 1..6`)
- `negative` - send malformed UDP probes
- `latency` - run a timed burst emitting `latency_send` lines
- `soak` - run a timed soak

Common options: `--host|-h <address>` (destination address, default
`127.0.0.1`), `--port|-p <port>`
(destination port, default `29437`, overridable via `NSTIGATOR_PORT`),
`--count`, `--case`, `--seconds`, `--rate`, and `--soak-manifest-every`. Run
`nstigator` with no arguments to print full usage.

Select UDP (the default) or TCP with `--transport udp|tcp`. TCP uses libnst's
container framing and waits up to five seconds for the initial handshake.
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
