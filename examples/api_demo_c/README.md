<!--
SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES. All rights reserved.
SPDX-License-Identifier: Apache-2.0
-->

# api_demo_c

## Purpose

`api_demo_c` is the C counterpart to [`api_demo`](../api_demo/README.md). It
demonstrates driving libnst through the pure C API (`nst_c.h`) rather than
the C++ interface, and doubles as a compile/link check that the C headers are
self-contained under C99. It registers sensors and publishes manifest,
timeseries, and raw payload traffic over UDP.

## Links against

- `nst` (the libnst shared library; linked with the CXX linker)

## Build

```bash
cmake --build . --target api_demo_c
```

The executable is produced at `examples/api_demo_c` inside the build tree. It is
compiled as C99 (`C_STANDARD 99`) but linked with the C++ linker so it can pull
in the libnst runtime.

## Usage

```text
api_demo_c [--host|-h <host>] [--port|-p <port>] [--system-uuid UUID]
```

With no arguments it sends to `127.0.0.1:9091`. Provide `--host` / `--port` to
target a different destination.

`--system-uuid` enables one type 3 aggregate per telemetry dispatch. It accepts
canonical UUID text (`xxxxxxxx-xxxx-xxxx-xxxx-xxxxxxxxxxxx`), with either case
of hexadecimal digits and no UUID version restriction. The demo converts text
into 16 bytes in standard UUID byte order; this conversion belongs to callers,
not the library. Empty, malformed, duplicate, and missing values are rejected.
Without this option, generated telemetry remains type 1; an all-zero UUID enables
type 3. Raw payloads and type 2 manifests retain their existing behavior.

```bash
nstener --host 127.0.0.1 --port 9091
api_demo_c --host 127.0.0.1 --port 9091 \
    --system-uuid 00112233-4455-6677-8899-aabbccddeeff
```

The C demo calls `nst_config_set_system_uuid(nst, uuid)` with a pointer to
16 readable bytes, which the library copies exactly. NULL disables aggregation;
all-zero bytes enable it. Runtime changes apply to buffered telemetry at its next
dispatch without resetting the deadline. `nst_config_get_system_uuid`
requires a 16-byte writable buffer and an enabled output pointer; it zeroes
the buffer when disabled.
