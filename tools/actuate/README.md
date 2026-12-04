<!--
SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES. All rights reserved.
SPDX-License-Identifier: Apache-2.0
-->

# actuate

## Purpose

`actuate` is a minimal actuation controller for end-to-end checks of
the libnst actuation control channel, directly over TCP or through the gateway
over QUIC. It waits for an `ActuationAnnouncement`, prints the announced knobs,
then sends one `ActuationRequest` for knobs of one device and prints the
`ActuationResponse`, and one `QueryRequest` for the knobs to read back and
prints the `QueryResponse` with their values. The QUIC listener and
`--cert`/`--key` exist only in a build with `NST_ENABLE_QUIC=ON`, the default.

It ships in the `libnst_qa` package component, where
`scripts/qa/e2e/test_actuation.sh` drives it against `nstigator actuation`.
The `waiting for an actuation announcement` line is flushed immediately, so
scripts can wait for it before starting libnst.

## Links against

- `nst_network` and `nst_uri` (the libnst TCP transport, linked statically)
- `nst::schemas_cpp` (generated schema bindings and FlatBuffers runtime)
- `fmt::fmt` (header-only formatting)
- `msquic` (the QUIC listener for a gateway's stream output; only with
  `NST_ENABLE_QUIC=ON`)

## Usage

```bash
actuate <url> [--cert FILE --key FILE] [--device URN] \
  [--cpu LOCATOR=WATTS]... [--gpu LOCATOR=WATTS]... \
  [--query-cpu LOCATOR]... [--query-gpu LOCATOR]... [--request-id N]
```

- `url`: where to meet libnst, e.g. `tcp://:9100?listen` when libnst
  connects, or `tcp://127.0.0.1:9100` when libnst listens. With
  `quic://[host]:port`, `actuate` listens for gateways' QUIC stream output
  instead, through libnst's QUIC transport in stream mode; an empty host
  listens on every interface. Several gateways may connect; the request goes
  back on the stream of the gateway whose announcement it answers.
- `--cert` / `--key`: PEM server certificate and key, required for `quic://`.
  The gateway must trust the certificate, e.g. through `--quic-ca`.
- `--device`: device URN to actuate as 32 hex digits, as printed in the
  announcement; defaults to the device of the first announced knob. `actuate`
  waits until every device named here or in a `LOCATOR` has been announced,
  printing each announcement, as a gateway forwards those of every host.
- `--cpu` / `--gpu`: power limit in watts for the knob whose device locator is
  `LOCATOR`; repeat as needed. `LOCATOR` is `[URN/]UUID:INDEX` (URN and UUID
  as 32 hex digits, dashes ignored). A `URN/` prefix sets that knob's device
  instead of the default one; through a gateway, knobs of devices on different
  hosts are split between them and answered in one response. Through a gateway,
  an exact UUID/index match is kept. `UUID` alone sends index `4294967295`
  (unavailable); the gateway fills the index if that UUID names one knob of the
  requested type. For knobs
  sharing a UUID, use their full locator or `:INDEX` (an all-zero UUID is
  sent). With no knobs, `actuate` prints the announcement and exits.
- `--query-cpu` / `--query-gpu`: read the power limit of the knob at
  `LOCATOR`, with the same locator rules; repeat as needed. All queried knobs
  go in one query request (NVIDIA TypeID 2004), sent after the actuation
  response arrives, so one run can set a knob and read it back. Each value is
  printed with the full locator the host read it from.
- `--request-id`: request identifier echoed in the response (default `1`).
  When knobs are both set and queried, the query uses the next identifier.

It exits with `1` on bad arguments or errors and `2` when nothing arrives
within 30 seconds of each announcement or response wait, even if other traffic
continues arriving. A response whose status is not `Ok` is printed and still
exits with `0`. Requests are sent to the peer of the last announcement awaited,
which for a gateway is its one stream.

## Example

```bash
actuate 'tcp://:9100?listen' --device d97e0000020080008100000000000000 \
  --gpu a0a0a0a0a0a0a0a0a0a0a0a0a0a0a0a0:1=400 &
actuation_demo tcp://127.0.0.1:9100
```

Setting a knob and reading it back, with the other GPU knob for comparison;
the query prints `Ok 700 W` for index `0`, the demo's default, and `Ok 400 W`
for index `1`:

```bash
actuate 'tcp://:9100?listen' --device d97e0000020080008100000000000000 \
  --gpu a0a0a0a0a0a0a0a0a0a0a0a0a0a0a0a0:1=400 \
  --query-gpu a0a0a0a0a0a0a0a0a0a0a0a0a0a0a0a0:0 \
  --query-gpu a0a0a0a0a0a0a0a0a0a0a0a0a0a0a0a0:1 &
actuation_demo tcp://127.0.0.1:9100
```

Through the gateway, giving only the GPU index:

```bash
actuate quic://127.0.0.1:4433 --cert server.pem --key server.key \
  --device d97e0000020080008100000000000000 --gpu :1=400 &
gateway -o quic://127.0.0.1:4433 --quic-ca ca.pem \
  --tcp-input 'tcp://127.0.0.1:9100?listen' &
actuation_demo tcp://127.0.0.1:9100
```

One request for two hosts behind the gateway, which splits it and merges the
answers; the second demo uses device id `2`:

```bash
actuate quic://127.0.0.1:4433 --cert server.pem --key server.key \
  --cpu d97e0000010080008100000000000000/:0=100 \
  --gpu d97e0000020080008200000000000000/:1=200 &
gateway -o quic://127.0.0.1:4433 --quic-ca ca.pem \
  --tcp-input 'tcp://127.0.0.1:9100?listen' &
actuation_demo tcp://127.0.0.1:9100 &
actuation_demo tcp://127.0.0.1:9100 2
```

Queries take the same path: the gateway completes their locators, splits them
by host, and merges the values into one response, so replacing the knobs above
with `--query-cpu d97e0000010080008100000000000000/:0` and
`--query-gpu d97e0000020080008200000000000000/:1` reads both limits.
