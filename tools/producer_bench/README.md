<!--
SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES. All rights reserved.
SPDX-License-Identifier: Apache-2.0
-->

# Producer path benchmark

This optional benchmark measures what libnst costs a telemetry producer: one
process that registers many devices and sensors, adds values from one thread,
dispatches in small batches and lets the library send the sensor manifest on
its timer. The transport discards every container, so no network cost is
included.

It prints one line per phase:

- `manifest_ms`: time of one full `DispatchManifest()`, with the number of
  packets, the bytes and an FNV-1a hash of everything sent. The hash must not
  change when the library is optimized.
- `add_unpaced`: wall time, CPU time of the adding thread and CPU time of the
  whole process per added value at full speed, including the dispatches, and
  context switches per 1000 values.
- `add_paced`: the same CPU times at a fixed rate (default 460 values per
  second). The process figure includes the library's worker thread, so it
  shows wake-ups that the unpaced phase hides. `sleep_cpu_ns_per_value` is
  what the benchmark's own pause between batches costs, measured without
  adding values; subtract it to get the cost of the library.
- `stall`: the longest single `AddValue()` call while the manifest timer
  fires, which is how long the producer thread waited for the library.

## Build and run

```bash
cmake -S . -B _out/producer-bench -DCMAKE_BUILD_TYPE=Release \
  -DNST_BUILD_PRODUCER_BENCHMARKS=ON -DNST_ENABLE_TESTS=OFF \
  -DNST_GENERATE_DOCS=OFF -DNST_ENABLE_QUIC=OFF
cmake --build _out/producer-bench --target producer_bench -j
_out/producer-bench/tools/producer_bench --devices 160 --sensors 3000 --batch 8
```

Options (each takes one unsigned value): `--devices`, `--sensors`, `--batch`
(values between two dispatches), `--values` (unpaced phase), `--rate` and
`--paced-seconds`, `--manifest-repeat`, `--stall-ms` and
`--stall-interval-ms`, `--packet-size`. A phase with a zero count is skipped;
`--stall-interval-ms` must be at least 1 unless `--stall-ms` is 0.

The adding thread and the library's worker thread contend for one lock, so
figures move with thread placement. Pin the process to two cores of one NUMA
node (`taskset -c 8,9 ...`) and compare medians of several runs.
