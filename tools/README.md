<!--
SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES. All rights reserved.
SPDX-License-Identifier: Apache-2.0
-->

# tools

Auxiliary executables that ship alongside libnst. Each tool lives in its own
subdirectory with its own `CMakeLists.txt` and a `README.md` describing its
purpose and usage.

Sample programs showing how to use the libnst APIs live in
[`../examples/`](../examples/README.md).

| Tool | Purpose |
| ------ | --------- |
| [`actuate`](actuate/README.md) | Minimal actuation controller that prints announcements and can send actuation and query requests (`libnst_qa`). |
| [`gateway`](gateway/README.md) | UDP multiplexer and command-line showcase for `libnst_gateway`. |
| [`nstener`](nstener/README.md) | UDP, TCP, or QUIC receiver, listening or connecting, that decodes and prints NST wire-format payloads. |
| [`nstigator`](nstigator/README.md) | Traffic generator for the functional QA E2E scripts (`libnst_qa`). |
| [`nstoscope`](nstoscope/README.md) | NVML telemetry publisher daemon (vendored); needs CUDA/NVML. |

## Building

All tools except `nstoscope` build by default as part of the normal CMake
build (`nstoscope` is gated behind `NST_BUILD_NSTOSCOPE`, default `OFF` —
see below). To build every enabled tool in one step:

```bash
cmake --build . --target tools
```

Or build an individual tool by its target name, for example:

```bash
cmake --build . --target nstener
```

Executables are produced flat under `<build>/tools/` (e.g. `<build>/tools/nstener`).

Standalone tool transports used by `nstener` and `actuate` always enable
statistics. Library and gateway statistics remain optional through
`NST_ENABLE_STATISTICS=ON` (default `OFF`). Tools using a library's public API
follow that library's statistics setting.

## nstoscope

`nstoscope` is a vendored NVML telemetry publisher and is gated behind the
`NST_BUILD_NSTOSCOPE` CMake option (default `OFF`). It requires the CUDA
toolkit (NVML). In environments where that dependency is present, configure with
`-DNST_BUILD_NSTOSCOPE=ON` to build it.
