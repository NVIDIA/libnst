<!--
SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES. All rights reserved.
SPDX-License-Identifier: Apache-2.0
-->

# api_demo

## Purpose

`api_demo` is a small C++ sample publisher that exercises the libnst C++ API
(`nst_api.h`). It registers a handful of sensors (power, temperature, fan),
then dispatches a manifest followed by timeseries, snapshot, and raw payload
traffic over UDP. Use it as a runnable reference for how to drive the C++ API
and as a traffic source when validating a listener such as
[`nstener`](../../tools/nstener/README.md).

## Links against

- `nst` (the libnst shared library)
- `fmt::fmt` (header-only formatting)

## Build

```bash
cmake --build . --target api_demo
```

The executable is produced at `examples/api_demo` inside the build tree.

## Usage

```text
api_demo [--host|-h <host>] [--port|-p <port>] [--system-uuid UUID]
```

With no arguments it sends to `127.0.0.1:9091`. Provide `--host` / `--port`
(in pairs) to target a different destination; pass the matching values to your
listener so it binds where `api_demo` sends.

`--system-uuid` enables one type 3 aggregate per telemetry dispatch. It accepts
canonical UUID text (`xxxxxxxx-xxxx-xxxx-xxxx-xxxxxxxxxxxx`), with either case
of hexadecimal digits and no UUID version restriction. The demo converts text
into 16 bytes in standard UUID byte order; this conversion belongs to callers,
not the library. Empty, malformed, duplicate, and missing values are rejected.
Without this option, generated telemetry remains type 1; an all-zero UUID enables
type 3. Raw payloads and type 2 manifests retain their existing behavior.

```bash
nstener --host 127.0.0.1 --port 9091
api_demo --host 127.0.0.1 --port 9091 \
    --system-uuid 00112233-4455-6677-8899-aabbccddeeff
```

The C++ demo uses `SetConfig(SYSTEM_UUID, std::optional<SystemUUID>{uuid})`.
An empty optional disables aggregation; configuration values are copied. The
latest configuration applies to buffered telemetry at its next dispatch without
resetting the deadline.
