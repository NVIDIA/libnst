<!--
SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES. All rights reserved.
SPDX-License-Identifier: Apache-2.0
-->

# Gateway path benchmark

This optional benchmark measures what the gateway of one BMC costs per
forwarded container. The gateway runs in the benchmark process through its C
API, configured as the OpenBMC daemon configures it: one UDP input, a log
callback, no system UUID. A sending thread feeds it over loopback UDP with
containers that libnst producers built (by default four producers, 160
devices, 3000 sensors, packets of at most 1180 bytes). The collector is a
forked child. The CPU time of the benchmark process, less the sending thread,
is the cost of the gateway. It is an estimate: a phase is measured until 100 ms
after its last container was sent, so work the gateway does later than that
is not counted, and neither is anything below the resolution of the kernel's
accounting.

`--output udp` forwards to a UDP socket, which leaves the gateway's own code
and two socket calls per payload. `--output quic` forwards on one QUIC stream
with TLS, as the daemon does; the collector is a libnst QUIC listener. MsQuic
is limited to two workers in the gateway and one in the collector, because it
would otherwise start one per processor of the host.

It prints one line per phase:

- `idle`: CPU time and context switches per second with a collector connected
  and nothing to forward, and how often the gateway reconnected meanwhile.
- `telemetry_paced`: CPU time per container and per payload at the rate of one
  BMC (`--value-rate` values per second in batches of `--batch`), and the
  share of one core that is.
- `telemetry_unpaced`: the same as fast as the path takes it, the sender at
  most `--window` payloads ahead of the collector (one container at a time
  when a container has more payloads than that), with the CPU time of the
  busiest threads.
- `manifest_first_round`, `manifest_round`: every producer sends its sensor
  manifest; the first round fills the gateway's cache, the later ones are what
  the producers' timers cause.
- `cached_manifest`: CPU time of one replay of the cached manifest, which a
  collector gets when it connects, and a hash of what the replay carries.

- `burst`: 500 and 3000 manifest containers sent back to back, without
  waiting for the collector. `offered_datagrams`, `sent_datagrams` and
  `unsent_datagrams` count the datagrams the phase was to send, the ones the
  sending socket accepted and the ones it did not; `delivered_payloads` and
  `lost_payloads` count the payloads of the sent datagrams that reached the
  collector and that did not. The input socket's receive buffer holds what the
  gateway has not read yet, so this is the burst a producer may send;
  `--udp-rcvbuf` (at most 4294967295) sets the buffer the gateway asks for, as
  `udp_rcvbuf` of the OpenBMC daemon does. `rcvbuf_errors` is the kernel's
  count of datagrams dropped at full UDP receive buffers.

`identical=yes` means the collector received exactly the payload records that
were sent, in order (count, bytes and a hash agree). `user_share` is the part
of the CPU time spent outside the kernel. `containers` and `payloads` are what
was sent; `offered` is the number of containers the phase was to send,
`unsent` how many of them were not sent because the sender gave up waiting for
the collector, and `delivered_payloads` what the collector received.
`wall_us_per_container` runs until the collector has the last payload.
A phase that follows the collector must have arrived complete before the next
one starts, and the cached manifest is only timed once a manifest round has
arrived complete: otherwise the benchmark stops with an error rather than
report figures from a mixed or partial phase.

## Build and run

```bash
cmake -S . -B _out/gateway-path-bench -DCMAKE_BUILD_TYPE=Release \
  -DNST_BUILD_GATEWAY_PATH_BENCHMARK=ON -DNST_ENABLE_TESTS=OFF \
  -DNST_GENERATE_DOCS=OFF
cmake --build _out/gateway-path-bench --target gateway_path_bench -j
_out/gateway-path-bench/tools/gateway_path_bench --output quic --cpu-base 8
```

Options (each takes one value): `--output`, `--producers`, `--devices`,
`--sensors`, `--batch` (values between two dispatches of a producer),
`--spread` (1: every value of a batch goes to another device, so a container
carries as many payloads as values; 0: to the next sensor of one device),
`--packet-size`, `--value-rate`, `--paced-seconds`, `--containers` (unpaced
phase), `--window`, `--idle-seconds`, `--manifest-rounds`, `--cached-rounds`,
`--log` (0: no log callback), `--burst` (0: skip the burst phase),
`--udp-rcvbuf`, `--cpu-base` and `--pin`. A phase with a zero
count is skipped.

The benchmark pins itself: the gateway to processors `cpu-base` and
`cpu-base + 1`, the sender to the next and the collector to the one after,
and with `--output quic` it limits the MsQuic workers of the gateway and the
collector to their processors. Choose four processors of one NUMA node and
compare medians of several runs. `--pin 0` does none of this, for hosts with
fewer than `cpu-base + 4` processors.

## What it does not cover

Everything runs on loopback, so no network driver takes part and the kernel
share differs from that of a real interface. The host is usually much faster
than a BMC and has crypto instructions, so the absolute times and the split
between the gateway's code, QUIC with TLS and the kernel do not carry over;
the differences between two builds on one host do. The D-Bus side of the
OpenBMC daemon is not part of the benchmark.
