<!--
SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES. All rights reserved.
SPDX-License-Identifier: Apache-2.0
-->

# sensor_db_demo

## Purpose

`sensor_db_demo` is a minimal C++ example of the sensor schema database. It
loads a compiled database, registers the HMC device of
[`nvidia-5703.json`](../../schema_db/nvidia-5703.json), looks up one sensor by
child instance and name, prints what the database says about it, and sends one
reading with that sensor ID over UDP to `127.0.0.1:9091`. The selected sensor
must have type `float32`; the demo rejects other types before acquiring a
reading.

## Build

```bash
cmake --build . --target sensor_db_demo
```

The executable is produced at `examples/sensor_db_demo` inside the build tree;
the database is built at `schema_db/nvidia-5703.bin`.

## Usage

```bash
sensor_db_demo [database.bin] [instance] [sensor name]
```

The defaults are `/usr/share/libnst/nvidia-5703.bin`, `GPU_1` and `temp`. Use
an empty instance (`""`) for the root device's own sensors. From the build tree:

```bash
./examples/sensor_db_demo schema_db/nvidia-5703.bin GPU_1 temp
./examples/sensor_db_demo schema_db/nvidia-5703.bin "" total_gpu_power
```

Run [`nstener`](../../tools/nstener/README.md) on port 9091 to see the reading
arrive.
