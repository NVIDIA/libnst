<!--
SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES. All rights reserved.
SPDX-License-Identifier: Apache-2.0
-->

# actuation_demo

## Purpose

`actuation_demo` shows how an application exposes knobs through the libnst
actuation control channel (`nst_api.h`). It adds two devices: a CPU device
with one CPU power knob located by UUID `c0c0...c0` and index `0`, and a GPU
device with two GPU power knobs located by UUID `a0a0...a0` and indices `0`
and `1`. It keeps the
actuation channel connected until Enter is pressed. Each knob callback prints
the requested limit and returns `OK`, or `INVALID_VALUE` for a limit of zero
watts or less.

## Links against

- `nst` (the libnst shared library)
- `fmt::fmt` (header-only formatting)

## Usage

```bash
actuation_demo <tcp-endpoint-url> [device-id]
```

- `tcp-endpoint-url`: actuation endpoint, e.g. `tcp://127.0.0.1:9100`
  (connect) or `tcp://:9100?listen` (listen).
- `device-id`: decimal id of both devices (default `1`). Demos with different
  ids announce different device URNs, so several can share one gateway and
  receive the parts of one request.

Pair it with [`actuate`](../../tools/actuate/README.md) to send requests:

```bash
actuate 'tcp://:9100?listen' --cpu c0c0c0c0c0c0c0c0c0c0c0c0c0c0c0c0:0=250 &
actuation_demo tcp://127.0.0.1:9100
```
