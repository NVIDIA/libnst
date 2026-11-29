<!--
SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES. All rights reserved.
SPDX-License-Identifier: Apache-2.0
-->

# nstoscope

## Purpose

`nstoscope` is a small C++17 daemon that uses NVML to enumerate the GPUs on a
host, builds a per-GPU sensor manifest (utilization, power, temperature),
publishes the manifest to NST via libnst, and pushes polled values on a
configurable cadence. Telemetry collection and publishing run on independent
timers, so a typical setup samples NVML at a high rate (e.g. every 50 ms) and
emits a buffered time series at a lower rate (e.g. every 1000 ms), with the
manifest re-sent at a slower rate (e.g. every 10 s).

## Sensors

For every GPU, `nstoscope` registers up to three sensors. Sensors that NVML
reports as `NVML_ERROR_NOT_SUPPORTED` (e.g. power on consumer cards) are
skipped at startup so the manifest only advertises what will actually be
published.

| Sensor ID                      | Unit                            | NVML source                          |
|--------------------------------|---------------------------------|--------------------------------------|
| `<UUID>.utilization`           | `PLDMSensorUnits::Percentage`   | `nvmlDeviceGetUtilizationRates().gpu`|
| `<UUID>.power`                 | `PLDMSensorUnits::Watts`        | `nvmlDeviceGetPowerUsage` / 1000     |
| `<UUID>.temperature`           | `PLDMSensorUnits::DegreesC`     | `nvmlDeviceGetTemperature(GPU)`      |

`<UUID>` is the NVML device UUID (`nvmlDeviceGetUUID`), which is unique across
reboots. Each `SensorInfo` also carries a `DeviceDetail` (type=`GPU`, id=UUID,
manufacturer=`NVIDIA`, model_name=NVML name) so consumers can correlate
readings back to the host's hardware.

## Build

`nstoscope` needs the CUDA toolkit (for NVML headers and the `CUDA::nvml`
import). It is disabled by default; configure with
`-DNST_BUILD_NSTOSCOPE=ON` to include it in the `tools` target when CUDA is
available.

CLI and INI parsing is hand-written (no Boost), which drops two
`boost::program_options` conveniences: long-option prefix abbreviation (for
example `--end` for `--endpoint`) is not accepted, and negative values for the
`*-interval-ms` options are rejected rather than silently wrapped.

```bash
cmake --build . --target nstoscope
```

The executable is produced at `tools/nstoscope` inside the build tree.

## Run

`nstoscope` accepts CLI flags **and** an INI config file. CLI overrides INI;
INI overrides built-in defaults.

Endpoints support `udp://HOST:PORT` and `tcp://HOST:PORT` only. UDP is the
default. TCP uses libnst's NST container handshake and payload framing
without TLS; the receiver must support that framing.

```sh
./tools/nstoscope --help
./tools/nstoscope --endpoint udp://10.0.0.5:9091 \
  --poll-interval-ms 50 --dispatch-interval-ms 1000
./tools/nstoscope --config /etc/nstoscope/nstoscope.conf
./tools/nstoscope --print-manifest    # enumerate, print sensor IDs, exit
```

### Cadence settings

| Option | Meaning |
| ------------------------- | ------------------------------------------------------------------------------------------------------ |
| `--poll-interval-ms` | How often each sensor is sampled and the value is buffered (collection cadence). |
| `--dispatch-interval-ms` | How often the buffered samples are flushed as a time-series payload (publish cadence). Defaults to `poll-interval-ms` when unset. |
| `--manifest-interval-ms` | How often libnst re-sends the sensor manifest so late-joining consumers can decode samples. |

A documented sample config lives alongside this README: see
[`nstoscope.conf`](nstoscope.conf).

### Verifying with `nstener`

libnst ships [`nstener`](../nstener/README.md), a UDP/TCP listener that decodes
NST payloads and defaults to UDP. Run it on the same port `nstoscope`
publishes to:

```sh
# terminal 1: listen on the same port nstoscope will publish to
./tools/nstener --port 9091

# terminal 2: run nstoscope
./tools/nstoscope --endpoint udp://127.0.0.1:9091 --poll-interval-ms 1000
```

You should see the manifest decoded immediately, then a Timeseries record on
the dispatch cadence.

For TCP, use `./tools/nstener --transport tcp --port 9091` in terminal 1 and
`--endpoint tcp://127.0.0.1:9091` for `nstoscope` in terminal 2.

## Runtime requirements

- An NVIDIA driver providing `libnvidia-ml.so.1` on the host. The CUDA stub in
  the build image is link-time only; production hosts must have a real driver
  installed (the same requirement as `nvidia-smi`).
- Network reachability to the UDP or TCP NST endpoint.

If NVML init fails or zero GPUs are present, `nstoscope` exits non-zero.

## Exit codes

| Code | Meaning                                                  |
|------|----------------------------------------------------------|
| 0    | Clean shutdown (SIGINT/SIGTERM) or `--help`/`--version`. |
| 1    | Configuration parse error.                               |
| 2    | NVML init / device query failure.                        |
| 3    | No GPUs found (or no supported sensors after probing).   |
| 4    | libnst publisher initialization failed.                  |

## Tests

nstoscope's Catch2 unit tests are wired into libnst's `ctest` run when
`NST_ENABLE_TESTS` is on (the default). They cover `Config` parsing,
`SensorRegistry`, and `NstPublisher` (end-to-end against an in-process UDP
listener). Tests use `MockNvmlClient` against the `NvmlInterface` abstraction,
so no GPU is required to run them.

```bash
cmake --build . --target test_nstoscope
ctest --test-dir . -R "\\[config\\]|\\[registry\\]|\\[publisher\\]|\\[pollloop\\]|\\[nvml\\]|\\[logging\\]"
```

## License

Apache-2.0 (see the repository root `LICENSE`).
