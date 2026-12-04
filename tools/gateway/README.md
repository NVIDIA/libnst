<!--
SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES. All rights reserved.
SPDX-License-Identifier: Apache-2.0
-->

# gateway

`gateway` multiplexes UDP datagrams and framed TCP packets from local input
endpoints to one UDP or QUIC output endpoint. QUIC uses stream mode by default;
datagram mode is optional. Optional type 3 aggregation adds a system UUID to
telemetry.
It is a thin command-line wrapper and usage example for the installed
`libnst_gateway` C API. QUIC output and the `--quic-*` options exist only in
a build with `NST_ENABLE_QUIC=ON`, the default.

The optional [gateway benchmark](../gateway_bench/README.md) measures periodic
sensor telemetry CPU, memory, delivery, and latency across TCP/UDP input and
UDP/QUIC output.

## Build

From a configured CMake build directory:

```bash
cmake --build . --target gateway
```

The executable is produced at `tools/gateway` in the build tree and is installed
to the configured binary directory. Build the reusable library directly with
the `nst_gateway` target.

The process-level integration test is built as `tests/test_gateway_integration`
but is not registered with CTest. Run it explicitly, without reconfiguring,
with `cmake --build . --target run_gateway_integration_test`.

## Usage

```text
gateway --output|-o URI \
      (--input|-i HOST:PORT|INPUT_URI | --tcp-input TCP_URI) \
      [(--input|-i HOST:PORT|INPUT_URI | --tcp-input TCP_URI) ...] \
      [--udp-receive-buffer-size BYTES] \
      [--system-uuid UUID] \
      [--quic-mode stream|datagram] \
      [--quic-ca PATH] \
      [--quic-client-cert PATH --quic-client-key PATH] \
      [--quic-server-name NAME] \
      [--debug]
```

`URI` is `udp://HOST:PORT`, `quic://HOST:PORT`, which connects to its peer, or
`quic://[HOST]:PORT?listen&cert=...&key=...`, which makes the gateway the QUIC
server its peers connect to. A `quic://` URI also takes libnst's `mode` key and
the percent-encoded `ca`, `cert`, `key`, and `server_name` values. An empty
input host binds all available interfaces. IPv6 addresses must be bracketed
and should be quoted in the shell.
Ports are decimal values from 1 through 65535.
`--input HOST:PORT` is UDP. `--input` also takes an input URI, passed unchanged
to `nst_gateway_add_input_uri()`: `udp://[HOST]:PORT?listen`,
`tcp://[HOST]:PORT?listen` to accept connections, or `tcp://HOST:PORT` to
connect to a libnst instance that listens. `--tcp-input` takes only `tcp://`
URIs, in either role; an empty URI host binds all interfaces. TCP URIs accept
the [TCP endpoint options](../../README.md#tcp-endpoints) of their role.
Quote URIs that contain `&`. Each TCP connection carries one NST container per
direction: the sender and the gateway each send a 4-byte container header, then
the sender sends payload records for as long as the connection lasts. By default
up to 256 TCP clients may connect to one listener and further connections are
closed immediately;
`when_full=replace_oldest` closes the oldest client instead. TCP and UDP may
use the same host and port.

`--udp-receive-buffer-size BYTES` requests a kernel receive buffer for each
UDP input socket. The value is a positive decimal byte count, without unit
suffixes, from 1 through 1,073,741,823 (`INT_MAX / 2`). Omitting the option
keeps the system default. TCP inputs and output sockets are unaffected.
For example, request 4 MiB per UDP input socket with:

```bash
gateway --output udp://collector.example.com:9091 \
      --input :10001 --udp-receive-buffer-size 4194304
```

Linux limits the request through `net.core.rmem_max` and reports twice the
accepted request through `getsockopt(SO_RCVBUF)` to include bookkeeping.
A 4 MiB request must therefore read back as at least 8 MiB. Startup fails
if setting or querying any UDP input's buffer fails, or if its reported
size is insufficient, even when `setsockopt()` succeeded. The error names
the input and requested size, with the reported size when available.
Configure the system limit separately; the gateway does not change it.
Each socket has its own allowance, including separate IPv4 and IPv6
sockets created by a wildcard input. A larger buffer absorbs bursts but
does not guarantee lossless forwarding.

```bash
gateway --output udp://collector.example.com:9091 \
      --system-uuid 00112233-4455-6677-8899-aabbccddeeff \
      --input :10001 \
      --input 192.0.2.10:10002

gateway --debug \
      --output 'udp://[2001:db8::20]:9091' \
      --input '[::1]:10001'

gateway --debug \
      --output quic://collector.example.com:9091 \
      --system-uuid 00112233-4455-6677-8899-aabbccddeeff \
      --quic-ca /etc/nst/ca.pem \
      --quic-client-cert /etc/nst/client.pem \
      --quic-client-key /etc/nst/client.key \
      --input :10001

gateway --output udp://127.0.0.1:9091 \
      --input 127.0.0.1:10001 \
      --tcp-input 'tcp://127.0.0.1:10002?listen&keepalive_idle_s=5'

# Every connection reversed: the collector connects to the gateway, and the
# gateway connects to a libnst host listening on tcp://:10002?listen
gateway --output 'quic://:9091?listen&cert=server.pem&key=server.key' \
      --input tcp://192.0.2.20:10002
```

QUIC defaults to `--quic-mode stream`. Select `--quic-mode datagram` for
datagram output. Mode options require a `quic://` output URI; there is no
automatic fallback between modes.

In stream mode the gateway also forwards actuation. libnst hosts point their
actuation URL at a listening TCP input, or listen on it for a connecting TCP
input, and announce their knobs once connected. The QUIC peer
sends `ActuationRequest` and `QueryRequest` payloads back on the stream. The
gateway completes each knob's locator from the announcement, so a request may
give either the `uuid` (any nonzero value) or the `index` (with an all-zero
`uuid`). It then forwards the request to the announcing host, or splits it
between several hosts, and answers with one response. See
[Actuation and query forwarding](../../src/gateway/README.md#actuation-and-query-forwarding).

Without `--system-uuid`, UDP and datagram outputs forward every received
payload byte-for-byte in its own container, so a datagram with several
payloads leaves as several datagrams. Payload contents stay opaque. UDP
datagrams that are not NST containers are dropped. The gateway applies no size
limit of its own; senders validate their packet sizes, and only an output that
cannot carry a payload drops it.

`--system-uuid` enables aggregation for all inputs. It accepts UUID text in
`xxxxxxxx-xxxx-xxxx-xxxx-xxxxxxxxxxxx` format, with case-insensitive hexadecimal
digits and no version restriction. The executable converts the text into 16
bytes in standard UUID byte order before calling the library's pointer-based
setter. An all-zero UUID also enables aggregation.

Each forwarded OCP (`42623`) type 1 or NVIDIA (`5703`) type 3 payload becomes
the entry of one NVIDIA type 3 `AggregateSystemReadings` carrying this UUID
in its `system_id` byte vector, because each payload travels in its own
container. Existing aggregates remain nested with their
original identities.
Manifests and unknown payloads pass through with their exact types and data.
All sensor IDs and telemetry data remain unchanged. There is no batching
between payloads.

Invalid telemetry FlatBuffers and excessive nesting leave the original payload
unchanged, with debug diagnostics.

Type 3 payloads above the 65,535-byte NST payload limit are dropped. Wrapped
datagrams exceeding UDP's address-family limit or QUIC's negotiated datagram
limit are dropped without an unwrapped fallback; later packets continue.

## Runtime behavior

Each bound UDP input socket has its own receive thread, and each TCP input has
one thread that polls its listening sockets and clients with separate
partial-frame buffers. An incomplete frame on disconnect is discarded; an
oversized frame closes that client. Other clients continue.
For UDP output, all workers share one UDP transport socket and each send is
attempted once. Datagrams above 65,487 bytes, the IPv6 limit, are dropped on
either address family.

For QUIC, the gateway uses fixed ALPN `nst-quic-v1` and mandatory server
certificate verification. Empty `--quic-ca` and `--quic-server-name` values use
system trust and the URI host. Each TLS flag overrides only its corresponding
URI setting. A nonempty `--quic-ca` replaces the system trust roots. Supply
both a certificate and key through the URI or flags for mutual TLS. TLS options
are rejected for UDP output.

Stream mode uses one persistent bidirectional stream per connection. It sends
one NST container header when the stream starts, then one payload record per
forwarded payload, without changing payload types or bodies. There is no extra
length prefix. Payloads are received as they arrive, without waiting for the
stream to close. Concurrent inputs are ordered by submission.

Stream mode provides reliable, ordered delivery during a connection and is not
subject to the negotiated maximum datagram size.

With `--quic-mode datagram`, each forwarded payload becomes one unordered,
unreliable QUIC datagram holding its own NST container. Its size is bounded by
the negotiated `MaxSendLength`.
The peer must support QUIC datagrams.

Both modes drop payloads while unavailable or when 4 MiB of payload storage is
pending, and reconnect indefinitely with exponential backoff. Stream failure
starts a fresh connection and stream header, without replaying uncertain sends.
Shutdown cancels pending sends promptly. Neither mode uses 0-RTT, UDP fallback,
or automatic switching to the other QUIC mode.

Normal operation is quiet. `--debug` reports setup information, unavailable
address families, interrupted receives, malformed aggregation inputs, and
dropped sends. Successful packets are not logged. The non-debug UDP forwarding
path does not acquire an application-level mutex.

Pressing Ctrl-C requests a clean library shutdown and joins all input workers.
`SIGTERM` retains its default process behavior.
