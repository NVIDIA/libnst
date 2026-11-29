<!--
SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES. All rights reserved.
SPDX-License-Identifier: Apache-2.0
-->

# examples

Sample programs showing how to use the libnst APIs. Each example lives in its
own subdirectory with its own `CMakeLists.txt` and a `README.md` describing its
purpose and usage. Auxiliary tools such as the `nstener` listener live in
[`../tools/`](../tools/README.md).

| Example | Purpose |
| --------- | --------- |
| [`actuation_demo`](actuation_demo/README.md) | C++ sample exposing CPU/GPU power knobs over the libnst actuation channel. |
| [`api_demo`](api_demo/README.md) | C++ sample publisher demonstrating the libnst C++ API (`nst_api.h`). |
| [`api_demo_c`](api_demo_c/README.md) | C sample publisher demonstrating the pure C API (`nst_c.h`). |
| [`sensor_db_demo`](sensor_db_demo/README.md) | C++ sample resolving sensors through the sensor schema database. |

## Building

All examples build by default as part of the normal CMake build. To build
every example in one step:

```bash
cmake --build . --target examples
```

Or build an individual example by its target name, for example:

```bash
cmake --build . --target api_demo
```

Executables are produced flat under `<build>/examples/` (e.g.
`<build>/examples/api_demo`).
