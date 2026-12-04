<!--
SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES. All rights reserved.
SPDX-License-Identifier: Apache-2.0
-->

# libnst_gateway

`libnst_gateway` is the embeddable NST telemetry gateway. It accepts UDP
datagrams and framed TCP packets from multiple input endpoints and forwards them
through one downstream UDP or QUIC output. QUIC defaults to a persistent
bidirectional stream; datagram output is explicitly selectable. Optional type 3
aggregation adds a system UUID to telemetry; payload bytes are preserved when
aggregation is disabled.

The implementation is C++17. Consumers use the C-compatible `nst_gateway.h`
header and an opaque `nst_gateway_t` handle.

## Build and consume

The project-wide `BUILD_SHARED_LIBS` option selects the library type. Shared
libraries are the default.

```bash
cmake .. -DBUILD_SHARED_LIBS=ON
cmake --build . --target nst_gateway
```

An installation contains `nst_gateway.h`, `libnst_gateway.so` or
`libnst_gateway.a`, and `libnst_gateway.pc`.

```bash
pkg-config --cflags --libs libnst_gateway
```

Static consumers should use `pkg-config --static libnst_gateway` so the bundled
MsQuic archive, thread support, and C++ runtime link requirements are included.

## Optional statistics

Build with `-DNST_ENABLE_STATISTICS=ON` to enable the shared counter API.
The default OFF build contains no statistics storage, instrumentation, or
API functions. CMake targets and `pkg-config --cflags libnst_gateway`
define `NST_ENABLE_STATISTICS` only when enabled; otherwise it is undefined.
The `gateway` executable prints every counter to standard output after shutdown,
including zero totals, regardless of the debug logging setting.
See [statistics counters](../../README.md#optional-statistics) for keys,
accounting semantics, reset behavior, and C/C++ examples.

## Configuration

Create an empty handle, set exactly one `udp://` or `quic://` output URI, and
add one or more inputs before starting it. Setters copy their strings before
returning, and the system UUID setter copies its 16 bytes.

Inputs and the output use the same transport URIs as a libnst
`ENDPOINT_URL` or `ACTUATION_ENDPOINT_URL`, so the protocol and which side
connects are chosen by the URI alone:

| Connection | Gateway listens | Gateway connects |
| --- | --- | --- |
| Telemetry input | `udp://:10001?listen`, `tcp://:10002?listen` | `tcp://host:10002` |
| Actuation input | `tcp://:10002?listen` | `tcp://host:10002` |
| Output | `quic://:9091?listen&cert=...&key=...` | `udp://host:9091`, `quic://host:9091` |

- URIs use `scheme://host:port`, with brackets required around IPv6
  literals. Ports range from 1 through 65,535. Paths, fragments, user
  information, and nondecimal ports are rejected. An empty host is valid only
  with `listen` and binds all available interfaces.
- A UDP output takes no query options. A UDP input must listen, since the
  gateway never sends on it; it accepts `receive_buffer_size`.
- Input IPv6 hosts use their raw form, such as `::1`, in
  `nst_gateway_add_input()`.

Use `nst_gateway_add_input_uri(gateway, uri)` for any input.
`nst_gateway_add_input(gateway, host, port)` is the same as a
`udp://host:port?listen` URI, and `nst_gateway_add_tcp_input(gateway, uri)`
accepts only `tcp://` URIs. TCP input URIs take the
[TCP endpoint options](../../README.md#tcp-endpoints) of their role, as in
`tcp://127.0.0.1:10002?listen&max_clients=16` or
`tcp://host:10002?reconnect_max_ms=2000`. A connecting input reconnects with
backoff whenever its peer is unreachable or the connection drops.

Each TCP connection carries one NST container per direction: both ends send a
4-byte container header first, then the gateway's peer sends payload records.
The gateway forwards every received payload in its own container, from UDP
and TCP inputs alike, so a UDP datagram with several
payloads leaves as several datagrams. UDP datagrams that are not NST
containers are dropped. The gateway applies no size limit of its own; senders
validate their packet sizes, and only an output that cannot carry a payload
drops it, with a debug diagnostic. A listener accepts multiple clients.
By default each TCP listener retains at most 256 clients and closes excess
connections; `when_full=replace_oldest` closes the oldest client instead.
TCP and UDP may use the same host and port, as may a listening and a
connecting TCP input; duplicates within one protocol and role are rejected,
and options do not distinguish inputs. A handle is single-use:
after
`nst_gateway_start()` is called, its configuration cannot be changed and it
cannot be restarted.

### UDP receive buffer

Call `nst_gateway_set_udp_receive_buffer_size(gateway, bytes)` before start to
request the same kernel receive-buffer size independently for every UDP
input socket. Zero clears the request and keeps the system default, which
is also the initial behavior. A `receive_buffer_size` in an input URI
overrides this request for that input. Positive values must not exceed
`INT_MAX / 2` (1,073,741,823 bytes). TCP inputs and output sockets are unaffected.

```c
/* Request 4 MiB per UDP input socket. Check status before starting. */
nst_gateway_status_t status =
    nst_gateway_set_udp_receive_buffer_size(gateway, 4194304);
```

The value is the byte count passed to `setsockopt(SO_RCVBUF)`. Linux limits
it through `net.core.rmem_max` and reports twice the accepted request
through `getsockopt(SO_RCVBUF)` for bookkeeping. A 4 MiB request therefore
requires a readback of at least 8 MiB. `nst_gateway_start()` returns
`NST_GATEWAY_STATUS_RUNTIME_ERROR` if either syscall fails or the readback
is insufficient on any UDP input socket. The last error identifies the
endpoint, request, and reported size when available; it suggests checking
`net.core.rmem_max` for an insufficient result. The gateway does not modify
system limits. Startup failure releases the sockets opened during startup.

Wildcard inputs may create both IPv4 and IPv6 sockets, each with its own
buffer allowance. Increasing the buffer helps absorb bursts but does not
guarantee lossless forwarding.

## Cached sensor manifests

The gateway caches valid OCP (`42623`) type 2 sensor manifests, the manifests
libnst sends, from every input while
forwarding each original datagram normally. It indexes sensors by the complete
device URN and signed sensor ID. New descriptions replace earlier descriptions
for that pair; sensors that stop appearing remain cached until the handle is
destroyed. Upstream manifest packets do not identify removals or the end of a
multi-packet manifest.

Call `nst_gateway_dispatch_cached_manifest(gateway)` on a running handle to
send the current combined manifest through the configured output. An empty cache
sends nothing. The function sends multiple type 2 payloads when necessary, each
within the output transport's packet size: the negotiated QUIC DATAGRAM limit,
or the largest UDP datagram (65,487 bytes), which the network may fragment. It
returns a runtime error if a sensor cannot fit or a local send fails; earlier
batches may already have been accepted. UDP and QUIC do not guarantee downstream
delivery.

A QUIC output also sends the cached manifest by itself each time its connection
becomes ready, the first connection and every reconnect, before it replays the
actuation announcements. Producers send their manifest when they start streaming
and then only periodically, so without this a collector that connects after
them, or reconnects, would receive values it cannot name until their next
manifest. A failed send there is logged and the connection carries on.

The replay runs on the transport's ready callback (an MsQuic worker thread):
it rebuilds the manifest batches from the cache on every connect, so its cost
scales with the cache size and the worker handles nothing else for that
connection meanwhile; manifests arriving from producers wait on the dispatch
lock, readings do not. Measured with the integration test harness on a desktop
(x86-64, loopback): 3000 sensors replay in about 52 ms (3 stream batches), 5000
sensors in about 66 ms (4 stream batches); datagram mode builds its batches in
about the same time (53 ms and 59 ms) but sends a few hundred 1200-byte
datagrams, of which the collector in that run received only the first seven.
Memoising the wire-ready batches, so that only the first connect after a cache
change builds them, is a follow-up.

QUIC stream output appends manifest batches to its persistent stream. Each
type 2 payload is limited to 65,535 bytes; the stream has no cumulative size
limit. Configure the receiver's per-payload limit to accommodate these batches,
including their container and payload headers.

Sensors without a device URN cause their manifest payload to be ignored by the
cache while the original datagram continues to forward.

The cache stores each device URN once and deduplicates only `DeviceDetail` by
its field values. Generated packets serialize each distinct `DeviceDetail`
once per datagram and reuse its offset across sensors. Units, Redfish metadata,
and individual strings are not deduplicated. Each `Sensor` still carries its
inline device URN as required by the current schema.

## Type 3 aggregation

Call `nst_gateway_set_system_uuid(gateway, uuid)` before start to enable
aggregation for every input. `uuid` is a `uint8_t const *` pointing to 16
readable bytes.
The library copies those bytes exactly into the schema's `system_id` byte
vector. Callers convert UUID strings into bytes; standard UUID byte order is
the hexadecimal pairs in textual order, without the hyphens. The library
accepts every byte value, including an all-zero UUID. Passing `NULL` disables
aggregation, which is the default.

```c
/* 00112233-4455-6677-8899-aabbccddeeff, converted by the caller. */
uint8_t uuid[] = {
    0x00, 0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77,
    0x88, 0x99, 0xaa, 0xbb, 0xcc, 0xdd, 0xee, 0xff
};
nst_gateway_status_t status = nst_gateway_set_system_uuid(gateway, uuid);
```

For each incoming payload, the gateway wraps an OCP (`42623`) type 1 or NVIDIA
(`5703`) type 3 payload in one NVIDIA type 3 `AggregateSystemReadings`
payload. Because each payload is forwarded in its own container, every
aggregate holds one source payload. Existing type 3 payloads become nested
aggregates retaining their original identities. Manifests and unknown payloads
pass through with their exact types and data.
Sensor IDs, device identities, readings, and snapshots remain unchanged.
Aggregation is immediate, with no batching across packets or inputs.

Invalid telemetry FlatBuffers and excessive nesting leave the original payload
unchanged, with debug diagnostics.
Verification reserves two levels of the default FlatBuffers depth limit for
the new wrapper.

Workers reuse preallocated aggregation storage and copy existing serialized
FlatBuffers without reconstructing their readings. A type 3 payload above
65,535 bytes cannot fit its NST length field and is dropped. UDP datagrams
above 65,487 bytes, the IPv6 limit, are dropped on either address family;
QUIC datagrams above the negotiated `MaxSendLength` are dropped. Stream output
is not subject to this limit. Transport size checks include the NST container
and payload headers. Debug diagnostics report drops. Later packets continue
normally, without splitting, retries, or forwarding oversized telemetry
without its new identity.

## Lifecycle and errors

`nst_gateway_start()` resolves endpoints, binds input sockets, and starts one
worker per bound UDP socket and one per TCP input. `nst_gateway_stop()` is a
thread-safe, nonblocking, and idempotent shutdown request. `nst_gateway_wait()`
joins the workers and returns their cached terminal status. Destroying a
running handle stops and joins it.

The library does not write to standard streams or terminate the host process.
Use `nst_gateway_set_log_callback()` for serialized diagnostics and
`nst_gateway_get_last_error()` for the detailed reason behind a failed start or
wait operation.

Each TCP input worker polls its listening sockets or its connection, and its
clients, independently.
A client that sends no valid container header within `handshake_timeout_ms` is
closed, as is one that sends an empty payload. A repeated container header
between records is skipped. An incomplete payload on disconnect is discarded
and logged. Other clients and inputs continue. Stop closes active
connections.

## QUIC output

QUIC output needs a libnst_gateway built with `NST_ENABLE_QUIC=ON`, the
default; without it only `udp://` output exists.

A `quic://host:port` output connects to its peer. A
`quic://[host]:port?listen` output is the QUIC server instead, and its peers,
such as a collector, connect to the gateway. The output URI also takes
libnst's `quic://` query keys: `mode=stream|datagram` and the percent-encoded
TLS paths `ca`, `cert`, `key`, and `server_name`. A key present in the URI
replaces the matching setter's setting; settings the URI omits keep their
values, and a setter called after the URI overrides it.

A listening output needs a certificate and key, from the URI or
`nst_gateway_set_quic_tls()`; start fails without them. With a CA it also
requires each peer to present a client certificate chained to that CA. It
accepts any number of peers, but only the newest ready one is the upstream:
payloads go to it, and only its actuation requests are forwarded. When the
upstream disconnects, the most recent remaining peer takes over, and the
cached manifest and actuation announcements are replayed to it. Pending replies
from the previous upstream session are discarded when the upstream changes.

QUIC uses stream mode by default. To select datagram output, call
`nst_gateway_set_quic_mode(gateway, NST_GATEWAY_QUIC_MODE_DATAGRAM)` after
setting a `quic://` output URI and before start. Use
`NST_GATEWAY_QUIC_MODE_STREAM` to select stream mode explicitly. Invalid modes
are rejected. The selection survives URI changes and is ignored for UDP output.
There is no automatic mode fallback.

Call `nst_gateway_set_quic_tls()` after setting a `quic://` output URI. An
empty CA path uses system trust; a nonempty CA path replaces the system roots
rather than augmenting them. Certificate and key paths are optional for a
connecting output, where they authenticate the gateway as a client, but must
be supplied together; a listening output uses them as its server
certificate. An empty server name uses the URI host for SNI and
certificate identity verification; a nonempty value overrides both.

QUIC uses MsQuic 2.6.4 with fixed ALPN `nst-quic-v1` and mandatory server
certificate verification. Start returns when local inputs are ready without
waiting for the peer. Until the selected mode is ready, incoming packets are
dropped. A connecting output retries indefinitely with backoff from 100
milliseconds to 5 seconds; a listening output waits for its peers to connect.
Neither mode uses 0-RTT or UDP fallback.

### Stream mode (default)

One persistent bidirectional stream carries one four-byte NST container header
followed by consecutive payload records. The container header goes out when the
stream starts; each payload, after optional aggregation, follows as one record
written by the transport, with no extra length prefix or delimiters. Payload
types and contents remain opaque, including unknown types and invalid
FlatBuffers. Per-input order is preserved, and cross-input order follows
submission order.

Both modes run on libnst's QUIC transport (`mode=stream` or the default
datagram mode), which owns the connection, framing, and queue limit.
Stream mode is ready after TLS and stream startup succeed. It needs no datagram
negotiation and is not limited by `MaxSendLength`. MsQuic reliably delivers the
ordered bytes during a healthy connection. Pending payload storage is bounded
to 4 MiB, including data waiting on flow control; a full queue drops the
payload. A stream reset or send failure reconnects with a fresh stream and
header. Pending or uncertain deliveries are never replayed. Stop promptly
cancels pending sends instead of waiting for peer delivery, so reliability
does not extend across connection failures or gateway shutdown.

### Actuation and query forwarding

In stream mode the peer may send on the same stream. Its direction is framed
like a TCP direction: a container header, then payload records, where a
repeated header between records is skipped. The gateway
accepts NVIDIA (`5703`) `ActuationRequest` (2002) and `QueryRequest` (2004)
payloads, ignores other types, and reconnects on malformed framing.

A query reads knobs instead of setting them. It follows the same rules as an
actuation request below, with `QueryResponse` (2005) in place of
`ActuationResponse` (2003). A `QueryResponse` carries one `knob_statuses` entry
and one `responses` knob per query in request order; the knob holds the value
read and its full locator, or is empty when its status is not `Ok`. If even
the per-knob results without values exceed one payload, the response carries
only the request ID and `Failed`. Actuation and query requests are tracked
separately, so one of each may use the same `request_id` at once.

Hosts whose libnst actuation URL points at a TCP input announce their knobs
there. The gateway caches each connection's latest `ActuationAnnouncement`
(2001), which replaces that host's previous set, and forwards announcements
and `ActuationResponse` (2003) and `QueryResponse` (2005) payloads upstream like
any other payload. After
each QUIC (re)connect it replays announcements for devices each host still owns,
skipping hosts left with none.

A request is forwarded to the hosts that announced its knobs' device URNs. The
gateway completes each knob's `DeviceLocator` from the announcement, editing the
request in place:

- An all-zero `uuid` selects the knob of that type by `index` and fills in the
  `uuid`.
- A nonzero `uuid` preserves an exact UUID/index match. With `index`
  4294967295 (`-1`, not set) it fills the `index` only when that UUID
  identifies one knob of the requested type. Any other `index` is never
  replaced.
- A locator that matches nothing is forwarded unchanged; the host answers
  `InvalidKnob`, or `Unsupported` for a type the device does not register.

When every knob names a device of one host, the request is forwarded as is and
the host's response relayed. Otherwise the gateway sends each host a request
with the same `request_id` and only that host's knobs, then answers with one
response whose `knob_statuses`, and for a query `responses`, follow the original
knob order. Each part keeps the request's `knobs_version`. The `status` is `Ok`
only when every knob is. The gateway answers these knobs itself, without
forwarding them:

- `InvalidKnob` for a knob without a device locator, such as
  `FirmwareVersionKnob`, which addresses the gateway host, and for a device no
  host announced.
- `NetworkError` for a host's knobs when the send to it fails or it disconnects
  before answering, and `InternalError` when its response does not carry one
  status, and for a query one knob, per knob it was sent. A merged query
  response that would outgrow one payload reports its `Ok` knobs as
  `InternalError` without values.

A request is refused with `NetworkError` for every knob when its `request_id`
is already in flight on any host, or when a host it needs has 1024 outstanding
requests; nothing is sent to any host then.

Requests that fail FlatBuffers verification are dropped without a response. The
gateway keeps no request timer; the controller owns timeouts. Pending IDs remain
reserved until the host answers or disconnects, including across upstream
reconnects; late replies from an earlier upstream session are discarded.

### Datagram mode

Each forwarded payload, after optional aggregation, becomes one unordered,
unreliable QUIC datagram holding its own NST container. Output is ready only
after TLS completes and the peer negotiates support for QUIC datagrams.

MsQuic's negotiated `MaxSendLength` is the application payload limit; MsQuic
accounts for QUIC framing and packet overhead. Larger packets are dropped.
Pending payload storage is limited to 4 MiB. Loss or cancellation is diagnostic
only; the gateway does not retransmit datagrams.
