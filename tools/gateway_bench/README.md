<!--
SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES. All rights reserved.
SPDX-License-Identifier: Apache-2.0
-->

# Periodic gateway sensor benchmark

This optional benchmark sends synthesized NST telemetry through the production
gateway. Each sender represents a distinct device and sends one packet per
scheduled interval. A packet contains one device timeseries with the configured
number of distinct float64 sensors; every value changes on every send. No
manifests are sent. The receiver checks sequence, timestamp, delivery, and a
full representative packet, including aggregation when enabled.

## Build and run

```bash
cmake -S . -B _out/gateway-bench -DCMAKE_BUILD_TYPE=Release \
  -DNST_BUILD_GATEWAY_BENCHMARKS=ON -DNST_ENABLE_TESTS=OFF \
  -DNST_GENERATE_DOCS=OFF
cmake --build _out/gateway-bench --target gateway gateway_bench_io -j
python3 tools/gateway_bench/run.py --bin-dir _out/gateway-bench/tools \
  --input-transport udp --transport udp --sensors 10 --interval-ms 1000 \
  --duration 30 --repetitions 3 --output-dir /tmp/nst-periodic-udp
```

Run the same command with `--input-transport tcp` and another output directory
to compare TCP and UDP input under the same UDP output workload. Use
`--transport quic` to measure QUIC DATAGRAM output. TCP senders keep one
connection per input, send its container header once, then the payload records
of each fixture packet. Byte rates count whole packets.

Without `--output-dir`, the runner creates a unique `nst-gateway-results-*`
directory in the current working directory and prints its path when the run
finishes.

`--sensors` defaults to 10, `--interval-ms` to 1000, `--duration` to 10 seconds,
`--inputs` to one, `--repetitions` to three, `--input-transport` to `udp`,
`--transport` to `udp`, and `--aggregation` to `off`. `--interval-ms` accepts
fractional values down to one nanosecond. Set `--aggregation on` to add the
gateway's system UUID and aggregate each packet. One run uses a single input
transport, output transport, interval, sensor count, and aggregation state.

For the requested cadence comparison, repeat a command with
`--interval-ms 1000`, `500`, `200`, `100`, `50`, and `10`, using a separate
`--output-dir` for each run. Use a longer duration at 1000 ms to gather enough
packets for a stable CPU estimate. Each sender uses fixed monotonic deadlines;
work missed because the sender is late is reported as `unsent`, separately from
successful sends, send failures, and delivery loss.

## Measurement and reports

Each repetition starts isolated gateway, generator, and receiver processes. It
checks connectivity, measures an idle baseline, warms up, measures load, and
drains in-flight packets. TLS startup and preflight are outside the measured
load. The actual packet size and negotiated QUIC output limit are checked
before a trial starts; oversized packets are reported as unsupported.

The runner writes schema version 3 `results.json`, `trials.csv`, `samples.csv`,
and `summary.txt` after each repetition. The short summary table shows loss
percentage, latency, gateway CPU, and RSS. The trial CSV also includes
transport, requested interval, achieved cadence, and packet size. Detailed
sender and receiver counts remain in JSON to diagnose an unexpected loss or
missed send. Loss percentage counts successful sends that did not arrive after
the drain; missed send deadlines are reported separately in JSON. CPU uses
summed per-thread Linux `/proc/PID/task/TID/schedstat` runtime when the thread
set is stable. If those readings are unavailable or threads change, it uses
`/proc/PID/stat` tick counters and marks a precision warning. The scheduler
runtime field is in nanoseconds; the [Linux scheduler
documentation](https://docs.kernel.org/scheduler/sched-stats.html) describes it.
CPU percentages use 100% for one core. Latency includes both socket legs and
scheduling. The receiver samples every packet up to 10,000 planned packets and
every hundredth packet for larger trials.

Process RSS excludes kernel socket buffers. Generator and receiver CPU are
reported so local contention is visible. The gateway's load CPU and drain CPU
are separate; CPU microseconds per delivered packet includes both. A run's
packet bytes include the benchmark's 32-byte sequence/timestamp payload.

Python 3, Linux `/proc`, and `openssl` are required. No third-party Python
module or root permission is required. Optional `--generator-cpus`,
`--gateway-cpus`, and `--receiver-cpus` accept disjoint CPU lists such as
`0,2-4`. Debug, coverage, and sanitizer builds are rejected for measurements;
`--allow-instrumented` is only for smoke checks. `--idle-seconds`,
`--warmup-seconds`, `--drain-seconds`, and `--sample-period` adjust the phases.

## Validate

```bash
cmake --build _out/gateway-bench --target run_gateway_benchmark_smoke
python3 tools/gateway_bench/test_runner.py \
  --bin-dir _out/gateway-bench/tools --unit-only
```

The smoke suite covers fixture contents, scheduling and missed deadlines,
report accounting, size preflight, process cleanup, and all supported transport
paths with and without aggregation. It is excluded from default CTest and does
not assert hardware-specific performance thresholds.
