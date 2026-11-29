# libnst

libnst is the NVIDIA Streaming Telemetry (NST) client library: the C and C++
API that producers use to publish telemetry to the NST pipeline.

> **Note:** libnst is part of the [zapp](../README.md) monorepo. Build and test
> it from the **repo root** with the `//libnst:...` Bazel targets (there is a
> single Bazel root and a single CI pipeline for the whole monorepo). The
> FlatBuffers code generated from the NST schemas is committed under
> `api/generated/`, so the build needs neither the `.fbs` schemas nor `flatc`
> (see [Regenerating FlatBuffers code](#regenerating-flatbuffers-code)).

## Building

Bazel is the primary build and test entry point. Install
[Bazelisk](https://github.com/bazelbuild/bazelisk) (it reads the repo-root
`.bazelversion` and fetches the pinned Bazel automatically) as `bazel`, and run
the commands below from the **repo root**.

Because Bazel drives the existing CMake build under the hood rather than
compiling directly, the following **host tools must also be installed**. The
shared CI image's common libnst toolchain is defined in
[`build/ci/Dockerfile`](../build/ci/Dockerfile). Specialized targets require
the additions called out below:

- **Build toolchain:** a C/C++ compiler (`build-essential` / gcc or clang),
  `cmake`, `make`, `pkg-config`, `git` and `curl`.
- **Tests & coverage:** `gcovr` (for `//libnst:coverage`).
- **Memory check:** `valgrind` (for `//libnst:valgrind`).
- **Lint:** `clang-format-18`, `clang-tidy-18` and `cppcheck` (for `//libnst:lint`).
- **Docs:** `doxygen` and `graphviz` (for `//libnst:doxygen`). The PDF target
  `//libnst:doxygen-pdf` additionally needs a LaTeX toolchain (`doxygen-latex`,
  `texlive-latex-recommended`, `texlive-fonts-recommended`, `latexmk`).
- **Sanitizer/fuzz builds:** `clang` plus `libc++`/`compiler-rt`
  (for the asan/tsan/fuzz targets).
- **arm64 cross build:** the `aarch64-linux-gnu` gcc/g++ toolchain
  (for `//libnst:build-arm64`).

Pinned fmt, FlatBuffers, Catch2, MsQuic, and OpenSSL sources live in
`third_party/`. OpenSSL is `third_party/openssl`; the CMake build points
MsQuic at it and never uses MsQuic's own `submodules/openssl` checkout.
The CMake build uses those trees and does not download them.

```bash
bazel run  //libnst:build       # Release build + CPack package (under libnst/_out/cmake/)
bazel test //libnst:test        # unit tests (ctest)
bazel test //libnst:coverage    # unit tests + gcovr coverage report
bazel test //libnst:lint        # clang-format + clang-tidy + cppcheck
bazel run  //libnst:format      # apply clang-format in place
bazel run  //libnst:doxygen     # generate HTML/XML API documentation
bazel run  //libnst:doxygen-pdf # generate docs + build the API PDF (needs LaTeX)
bazel test //libnst:e2e         # QA functional end-to-end tests
bazel test //libnst:valgrind    # memcheck the C++ unit tests
bazel run  //libnst:build-arm64 # cross-compiled aarch64 release package
bazel run  //libnst:clean       # remove CMake trees + run `bazel clean`
```

Run `bazel query //libnst/...` to see every available target. The build/test
targets shell out to CMake and write their build trees under `libnst/_out/`, so
they run locally (outside the Bazel sandbox); this is expected. The whole
monorepo's tests, including these, are also reachable from the root aggregate
targets `//:all_tests` and `//:e2e`.

`bazel clean` on its own only clears Bazel's output base, not the CMake trees
under `libnst/_out/`. Use `bazel run //libnst:clean` for a full reset: it
removes `_out/` and `build/` and then runs `bazel clean` for you.

## Standalone CMake (external consumers)

The project also follows standard CMake practices for consumers that do not use
Bazel (for example the OpenBMC recipe below). Out-of-source builds are
recommended.

```bash
mkdir build && cd build
# generate
cmake .. -DCMAKE_BUILD_TYPE=Release -DCMAKE_INSTALL_PREFIX=install
# build
cmake --build .
# install to CMAKE_INSTALL_PREFIX
cmake --build . --target install
# create a package
cmake --build . --target package
# generate documentation
cmake --build . --target doxygen
```

### Building without QUIC

`NST_ENABLE_QUIC` (default ON) builds the QUIC transport. A deployment that
only sends UDP or TCP, such as an HMC, configures with
`-DNST_ENABLE_QUIC=OFF`:

- MsQuic and OpenSSL are not configured, built, linked or installed, so
  `third_party/msquic` and `third_party/openssl` are not needed, and
  `NST_USE_SYSTEM_MSQUIC` has no effect.
- `quic://` is an unsupported protocol, like any other unknown scheme. The
  gateway accepts only a `udp://` output, and `nst_gateway_set_quic_mode`,
  `nst_gateway_set_quic_tls`, the gateway's `--quic-*` options and the QUIC
  options of `nstener` and `actuate` are compiled out.
- In-tree targets and the pkg-config `Cflags` carry `-DNST_DISABLE_QUIC`;
  `nst_gateway.h` hides its QUIC declarations under that macro.
- The OpenBMC extension and the gateway benchmarks need QUIC, so configuring
  them with `NST_ENABLE_QUIC=OFF` fails. The source package, which vendors
  MsQuic and OpenSSL, is only offered by builds with QUIC.

### Regenerating FlatBuffers code

The build uses FlatBuffers output committed to this repository:

- `api/generated/v1/*_generated.h`: C++ generated from the NST `.fbs` schemas
- `api/generated/flatbuffers/`: the header-only FlatBuffers runtime those
  headers include
- `schema_db/<name>.bin`: schema databases compiled from `schema_db/<name>.json`

From the repository root, regenerate these files after editing a NST schema
or a `schema_db/*.json` file, or after updating `third_party/flatbuffers`.
Commit the regenerated files. CI runs the second command to verify that the
checked-in artifacts match the pinned FlatBuffers submodule and schema inputs.

```bash
bazel run //libnst:generate_flatbuffers
bazel test //libnst:check_flatbuffers
```

For a native build configured with `NST_FBS_DIR` and `third_party/flatbuffers`
available, CMake offers the same targets. `NST_FBS_DIR` defaults to
`../api/flatbuffer` relative to the libnst source directory. Set it with `-D`
when the schemas are in a separate checkout.

```bash
cmake -S libnst -B /tmp/libnst-flatbuffers
cmake --build /tmp/libnst-flatbuffers --target nst_generate_flatbuffers
cmake --build /tmp/libnst-flatbuffers --target nst_check_flatbuffers
```

Both targets build `flatc` from `third_party/flatbuffers` and copy that tree's
runtime headers into the generation directory. Only the regeneration target
updates the source tree.

### System dependencies

Two options let a distribution link what it already packages instead of the
vendored trees. Both default to OFF, so the Bazel build, CI and the source
package are unchanged.

- `NST_USE_SYSTEM_DEPS=ON` takes fmt (11 or newer) from `find_package`.
- `NST_USE_SYSTEM_MSQUIC=ON` links the installed MsQuic package
  (`find_package(msquic CONFIG)`, the shared library MsQuic exports) instead of
  building `third_party/msquic` and `third_party/openssl`. The purpose is one
  QUIC stack and one OpenSSL on an image, the platform's, visible to its CVE and
  licence tooling; it is how an OpenBMC/Yocto layer with a `msquic` recipe built
  against the platform OpenSSL consumes libnst. The MsQuic package carries no
  version, so the packager states it with `-DNST_SYSTEM_MSQUIC_VERSION=<version>`;
  the stated version, and on a native build the version the library itself
  reports to a configure-time probe (`cmake/msquic-system-probe.cmake`), must
  have the same major.minor as the pinned `2.6.4`, any patch level: a CVE
  bump of MsQuic (2.6.x) must not require a libnst release, while a new
  minor is refused until libnst has been built and tested against it. The
  OpenSSL symbol prefix of the vendored build is not applied (there is no
  second OpenSSL to collide with).

  | Option | Default | Meaning |
  | --- | --- | --- |
  | `NST_USE_SYSTEM_MSQUIC` | `OFF` | Link the installed MsQuic package instead of building the vendored trees |
  | `NST_SYSTEM_MSQUIC_VERSION` | none, required when ON | Version of the installed MsQuic as stated by the packager; accepted when its major.minor equals the pin's (`2.6.x`), refused otherwise |

  Two limitations in this version. A static libnst with the installed MsQuic
  is refused at configure time (build shared, or use the vendored MsQuic): the
  installed `.pc` files would have to carry the MsQuic library directory for
  static consumers, which this version does not do. The source package of a
  system-MsQuic build vendors `third_party/msquic` and `third_party/openssl`
  when the checkout has them; when they are absent the source-package targets
  (`nst_stage_minimal_source_dist`, `nst_package_source`) are not defined
  and the configure step says so.

  The version probe has its own cases, run by ctest as
  `test_cmake_msquic_system_probe` (standalone:
  `cmake -P cmake/tests/msquic-system-probe.cmake`); each run works in a
  directory of its own under the build tree, `$TMPDIR/nst-cmake-tests` or
  `/tmp/nst-cmake-tests`, removed on success and kept on failure.

#### Trust model with an installed MsQuic

A CA file given to `nst_gateway_set_quic_tls()` (or `ca=` in a `quic://` URI)
*replaces* the system trust roots: only a peer certificate chaining to that CA
is accepted. Stock MsQuic adds the CA file to the system roots, so libnst
enforces this itself. MsQuic still verifies the chain and the server name, then
reports the verified chain in `PEER_CERTIFICATE_RECEIVED`. libnst rejects the
handshake unless the chain's trust anchor is byte-identical to a certificate in
the CA file. This works with any MsQuic 2.6 build, vendored or installed, and
needs no MsQuic patch.

```bash
cmake .. -DNST_USE_SYSTEM_DEPS=ON -DNST_USE_SYSTEM_MSQUIC=ON \
         -DNST_SYSTEM_MSQUIC_VERSION=2.6.4 -DCMAKE_PREFIX_PATH=/path/to/msquic
```

### Optional statistics

Library and gateway statistics are disabled by default. Enable them explicitly
for benchmarking:

```bash
cmake -S libnst -B /tmp/nst-statistics -DNST_ENABLE_STATISTICS=ON
cmake --build /tmp/nst-statistics
```

This option controls both libnst and libnst_gateway independently of
`NST_BUILD_GATEWAY_BENCHMARKS`. Disabled builds compile out all statistics
storage, instrumentation, and API methods, including in unoptimized builds.
CMake defines `NST_ENABLE_STATISTICS` only when statistics are enabled.
For installed consumers, `pkg-config --cflags libnst` or
`pkg-config --cflags libnst_gateway` supplies the definition only for enabled
builds. The macro remains undefined in disabled builds. Manual builds must
match the library's setting.

Standalone tool transports used by `nstener` and `actuate` always enable
statistics. This keeps nstener's payload summary available without enabling
statistics in libnst or libnst_gateway. Library-based demos use the production
library and follow its `NST_ENABLE_STATISTICS` setting.

```cpp
#ifdef NST_ENABLE_STATISTICS
uint64_t sent = nst->GetStatisticsCounter(NST_STATISTICS_PACKETS_SENT);
nst->ResetStatisticsCounter(NST_STATISTICS_PACKETS_SENT);
nst->ResetStatistics();
#endif
```

The C APIs provide `nst_get_statistics_counter`,
`nst_reset_statistics_counter`, and `nst_reset_statistics`, with
corresponding `nst_gateway_*` functions. For example:

```c
#ifdef NST_ENABLE_STATISTICS
uint64_t sent = 0;
nst_gateway_status_t status = nst_gateway_get_statistics_counter(
    gateway, NST_STATISTICS_PACKETS_SENT, &sent);
#endif
```

Both APIs use `StatisticsCounter` and the same constants, defined
in `nst_statistics.h`, which is installed only when statistics are enabled:

| Key (C and C++) | Meaning |
| --- | --- |
| `NST_STATISTICS_PACKETS_SENT`, `NST_STATISTICS_BYTES_SENT` | Output packets and logical bytes accepted by the transport, including manifest batches |
| `NST_STATISTICS_SEND_FAILURES` | Rejected output submissions, including unavailable output, size/queue rejection, and invalid QUIC stream containers |
| `NST_STATISTICS_PACKETS_RECEIVED`, `NST_STATISTICS_BYTES_RECEIVED` | Gateway input payloads, each counted as its own container |
| `NST_STATISTICS_PACKETS_FORWARDED` | Received packets accepted by the output; excludes generated cached manifests |
| `NST_STATISTICS_ASYNC_SEND_FAILURES` | Accepted QUIC sends later canceled or definitively lost; excludes suspected loss |
| `NST_STATISTICS_CONNECTION_ATTEMPTS` | QUIC output attempts, starting with connection creation after address resolution |
| `NST_STATISTICS_CONNECTIONS_ESTABLISHED` | Successful QUIC TLS connections, before stream/datagram readiness |
| `NST_STATISTICS_CONNECTION_FAILURES` | Attempts failing before establishment, excluding intentional shutdown |
| `NST_STATISTICS_CONNECTIONS_CLOSED` | Established QUIC connections closed, including intentional shutdown |

Totals are per instance and transport-independent, covering telemetry and
manifests. They start at zero, survive configuration changes, and remain
readable after shutdown. Valid unused counters return zero. Bytes count each
dispatch as one container and exclude transport overhead, including the TCP
container header that is sent once per connection; QUIC stream accounting uses
logical packet sizes before stream framing adjustments. Accepted sends do
not imply delivery and remain counted after asynchronous failures.
Serialization and aggregation rejection before output submission do not
increment send failures.

Reads, increments, and resets are thread-safe. Reset-all clears each counter
independently rather than at a shared instant. Completion events after reset
contribute to the new totals even when submission preceded reset. Resetting
does not change buffered data or connections; connection totals across reset
cannot be used to infer the current connection count.

### Manual gateway integration test

When `NST_ENABLE_TESTS=ON`, the normal build always produces
`tests/test_gateway_integration`. It launches the real `gateway` executable, C
and C++ demo senders, and UDP/QUIC receivers to check forwarding and
aggregation. It also verifies both demos' `--system-uuid` options and replays
their type 1 and type 3 UDP output into the real `nstener` receiver.

The integration executable is intentionally not registered with CTest, so a
bare `ctest` runs only the regular suite. Run the integration test explicitly,
without reconfiguring, using:

```bash
cmake --build . --target run_gateway_integration_test
```

It can also be invoked directly as `./tests/test_gateway_integration`.

Examples below assume your shell is still inside that `build/` directory.

## Choosing a device identity

Every device registered with libnst needs three identity components. The C++
and C entry points take the same values:

```cpp
Device *device = nst->AddDevice(iana_id, schema_id, device_id);
```

```c
nst_device_t *device = NULL;
nst_add_device(nst, iana_id, schema_id, device_id, &device);
```

Together, `(iana_id, schema_id, device_id)` form the device URN carried in the
device's timeseries and sensor-manifest data. Choose the components as follows:

1. `iana_id` identifies the organization that owns the schema namespace. Use
   that organization's IANA Private Enterprise Number (PEN). For example, the
   [IANA PEN registry](https://www.iana.org/assignments/enterprise-numbers/)
   assigns `5703` to NVIDIA Corporation. A production integration should use
   its own organization's PEN, or the PEN of the organization responsible for
   defining and maintaining the schema. Do not borrow another organization's
   PEN or select an unassigned number. If the organization has no PEN, use the
   [IANA application](https://www.iana.org/assignments/enterprise-numbers/assignment/apply/)
   to request one.

   For documentation and isolated test fixtures, use `32473`, which
   [RFC 5612](https://www.rfc-editor.org/rfc/rfc5612.html) reserves for
   examples. RFC 5612 explicitly says that this value is not intended for
   deployed implementations, so a pilot that emits traffic outside a test
   fixture should use a real assigned PEN. There is no shared test PEN intended
   for deployed traffic.

2. `schema_id` identifies one device schema within the PEN owner's namespace.
   It is a 28-bit value in the range `0x00000000` through `0x0fffffff`. Give the
   same value to device instances whose sensor IDs have the same meanings,
   types, units, and expected set. Allocate a new value when a model or revision
   changes that contract; a firmware or product revision that leaves the sensor
   contract unchanged does not by itself require a new value. Maintain a small
   registry of schema IDs within the organization instead of deriving them
   independently in each producer.

3. `device_id` distinguishes device instances registered through one libnst
   API instance. It is a 62-bit value in the range `0x0000000000000000` through
   `0x3fffffffffffffff`. If the application registers more than one device,
   assign each device a different value. It may be a sequential runtime index,
   a numeric serial number, an inventory/database ID, a random value, or a
   hash. Any scheme is acceptable as long as the application prevents
   collisions among the devices registered at the same time. Consider whether
   embedding a serial-derived value exposes sensitive asset information.

Zero is accepted for `schema_id` and `device_id`, but production code should
use it only as an intentional allocation, not as an unknown-value placeholder.
For example, a single-device publisher may use device ID zero; a publisher
that registers multiple devices must give them distinct device IDs.

libnst converts the compact inputs into an
[RFC 9562 UUIDv8](https://www.rfc-editor.org/rfc/rfc9562.html#section-5.8).
The UUID layout reserves four version bits and two variant bits, leaving 122
application-defined bits. libnst uses those bits as follows:

| UUIDv8 field | Contents |
| --- | --- |
| `custom_a` (48 bits) | `iana_id` (32 bits), then the upper 16 bits of `schema_id` |
| version (4 bits) | `8`, inserted by libnst |
| `custom_b` (12 bits) | the lower 12 bits of `schema_id` |
| variant (2 bits) | `10`, inserted by libnst |
| `custom_c` (62 bits) | `device_id` |

Always pass the compact 28-bit `schema_id` and 62-bit `device_id` to the API.
Do not insert the UUID version or variant bits yourself. libnst validates the
widths and performs that packing internally.

## Sensor schema database

A schema database describes sensor IDs centrally, so producers look them up
by name instead of choosing their own. It is optional: without one, libnst
behaves as before and devices describe their sensors with `AddSensor`.

The database is authored as JSON, described by
[`schema_db/nst-manifest.schema.json`](schema_db/nst-manifest.schema.json).
NVIDIA's database is
[`schema_db/nvidia-5703.json`](schema_db/nvidia-5703.json).
Every database in `schema_db/` (each `*.json` except the JSON Schema) is
compiled into a FlatBuffer, `<name>.bin`, that is committed next to it and
installed with the library under `share/libnst/`, so libnst needs no JSON
parser. After editing a database, regenerate the `.bin` (see
[Regenerating FlatBuffers code](#regenerating-flatbuffers-code)).

- `SensorSpecs` define sensor classes: unit (`pldm.<name>` or
  `redfish.<name>` from `nst.fbs`) and wire type.
- `DeviceSchemas` define device classes: their own `Sensors` (`IdOffset`,
  `SensorSpec`, `Name`) and their `ChildDevices`.
- `Instances` instantiate a root schema. Each root instance is one telemetry
  producer, and every child instance gets an absolute `SensorIdBase`. A
  sensor's ID is `SensorIdBase + IdOffset`, unique within the root instance.
  Each root may expand to at most 1,000,000 sensors, including retired sensors;
  larger databases are rejected before allocating the flattened sensor list.

The QA package includes the compiled databases. Its installed `test_nst`
finds them relative to its executable, so moving the installation does not
require the original build tree.

A device added with `AddDevice` binds to the root instance with its
`schema_id`; the file contains no device IDs. A schema without a root
instance describes a device of its own with base 0 and no children. Resolve
sensors once and stream by ID as usual:

```cpp
auto database = nst::SchemaDatabase::Load("/usr/share/libnst/nvidia-5703.bin");
nst->SetSchemaDatabase(database);
auto *hmc = nst->AddDevice(5703, 393473, hmc_device_id);
auto temp = hmc->FindSensor("GPU_1", "temp");  // sensor_id 2000
Reading *reading = hmc->AcquireReading(temp->sensor_id, temp->precision);
```

Nested child instances are addressed by a `/`-joined path (`"B_0/C_1"`), and
`""` selects the root's own sensors. `Nst::GetSensorManifestJson()` returns
the body of the Redfish `SensorManifest` resource for the registered devices;
the Redfish server adds the `@odata` properties and derives the ETag from the
body. A `SchemaDatabase` is immutable and may be shared by several `Nst`
instances, or used on its own, for example by a Redfish server, through
`FindSensor` and `GetSensorManifestJson(devices)`. The C API provides the same
operations through `nst_schema_database_t`.

## System UUID and type 3 telemetry

Standard payload headers use these IANA namespaces:

| Type ID | Payload | IANA ID |
| --- | --- | --- |
| 1 | `Timeseries` | OCP `42623` |
| 2 | `SensorManifest` | OCP `42623` |
| 3 | `AggregateSystemReadings` | NVIDIA `5703` |

These header namespaces are independent of the device identity carried inside
payloads. Device identities retain the caller's schema-owner IANA ID.

OCP type 1 payloads use a `Timeseries` root containing the device's packed
identity in `device_uuidv8`, alongside its readings and snapshots.

Optional system UUID configuration changes generated telemetry to NVIDIA type 3.
Every non-empty device becomes a `Timeseries` entry containing its
`device_uuidv8` inside one `AggregateSystemReadings`, in device registration
order. Device identities, signed sensor IDs, readings, and snapshots keep
their values. Raw payloads stay separate and opaque, including caller-supplied
OCP and NVIDIA payloads; manifests remain OCP type 2. Raw-only packets do not
contain an empty aggregate.

```cpp
nst::SystemUUID uuid{ 0x00, 0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77,
                       0x88, 0x99, 0xaa, 0xbb, 0xcc, 0xdd, 0xee, 0xff };
nst->SetConfig(nst::ConfigKey::SYSTEM_UUID,
                std::optional<nst::SystemUUID>{uuid});
// Disable type 3 and return to individual type 1 payloads:
nst->SetConfig(nst::ConfigKey::SYSTEM_UUID,
                std::optional<nst::SystemUUID>{});
```

`GetConfig(SYSTEM_UUID)` returns an owned `std::optional<SystemUUID>`. The C
setter `nst_config_set_system_uuid(nst, uuid)` takes a pointer to **16 readable
bytes** and copies them exactly. NULL disables aggregation, which is the default;
all-zero bytes enable it. UUID text conversion belongs to the caller. The C
getter requires a 16-byte writable buffer and an enabled output pointer; it
zeroes the buffer when disabled, with the enabled flag distinguishing that state
from a configured all-zero UUID.

Configuration may change while active or with buffered data. The next dispatch
uses the latest UUID without flushing data or resetting its deadline. Aggregate
overhead counts toward the configured transport limit and the 65,535-byte payload
limit. If a configuration change makes pending telemetry too large, the next
dispatch reports a construction error and applies the existing discard/retain
policy. The library does not split the aggregate or fall back to type 1.

## Automatic dispatch and concurrency

Each `Nst` instance owns one worker thread for both periodic sensor-manifest
sends and telemetry auto-dispatch. Both features are disabled by default.
Manifest sends default to a 5000 ms period. Telemetry defaults to a 1000 ms
first-data deadline: the timer starts when an empty telemetry buffer receives
its first value, and later values do not postpone that batch. For example:

```cpp
nst->SetConfig(nst::ConfigKey::TELEMETRY_INTERVAL_MS, 250ULL);
nst->SetConfig(nst::ConfigKey::TELEMETRY_AUTO_SEND, true);
nst->SetConfig(nst::ConfigKey::DISPATCH_FAILURE_POLICY,
                nst::DispatchFailurePolicy::RETAIN_BUFFERED);
```

```c
nst_config_set_telemetry_interval_ms(nst, 250);
nst_config_set_telemetry_auto_send(nst, true);
nst_config_set_dispatch_failure_policy(
    nst, NST_DISPATCH_FAILURE_RETAIN_BUFFERED);
```

Zero is not a valid manifest or telemetry interval. Deadlines are suspended
while the instance is inactive or has no transport; eligibility returning
starts a fresh interval. If both kinds of work become due together, the worker
sends the manifest first. Destroying the instance joins the worker without a
final telemetry flush.

Send the whole manifest once with `Nst::DispatchManifest()` before telemetry,
then announce sensors added later with `Device::DispatchSensorManifest()`
(`nst_device_dispatch_sensor_manifest()` in C). It sends only the given
sensors of that device, throws without sending if one was not added, and does
not reset the manifest timer. Delivery is best-effort, so keep periodic
manifest sends enabled; they repeat every sensor.

```cpp
device->AddSensor(std::move(fan_sensor));
device->DispatchSensorManifest(&FAN_SENSOR_ID, 1);
```

`DISCARD_BUFFERED` is the default failure policy. It clears a nonempty batch
when a manual or automatic dispatch cannot send it. `RETAIN_BUFFERED` keeps the
batch and allows auto-dispatch to retry after one telemetry interval. A value
that overflows the current packet is applied transactionally: libnst rolls it
back and first tries to dispatch the prior batch. With discard policy the new
value can be accepted after a failed flush; with retain policy it is rejected
so the retained batch is unchanged. A value that cannot fit in an otherwise
empty packet is always rejected.

For a valid live handle, configuration, telemetry additions, sensor-manifest
updates, packet construction, manual dispatch, and worker dispatch are
synchronized by the `Nst` instance. Handle lifecycle remains an application
boundary: acquiring or releasing devices, readings, or snapshots, removing a
device, and destroying `Nst` must be externally serialized against affected
handle use. The C wrapper follows the same contract and intentionally does not
lock its device bookkeeping separately.

## UDP endpoints

`udp://HOST:PORT` sends each packet as one datagram to `HOST`. The listen form,
`udp://HOST:PORT?listen`, binds `HOST` instead (an empty host binds every IPv4
and IPv6 interface) and can only reply to peers that sent to it. The only
option is `receive_buffer_size=BYTES`, a kernel receive-buffer request per
socket (1 to 1,073,741,823).

## TCP endpoints

`ENDPOINT_URL` accepts `udp://HOST:PORT`, `tcp://HOST:PORT`, and
`quic://HOST:PORT`. Each direction
of a TCP connection is one NST container of indefinite length. Both sides
send a 4-byte container header as soon as the connection is up, then only
payload records (a payload header followed by its data); there is no other
framing. A sender may repeat the container header between records, and the
receiver skips it. IANA ids whose wire bytes begin with `TEL` are therefore
reserved on every transport: `AddPayload` rejects them, and receivers drop
datagrams that carry them. A peer that closes inside a record is logged as
broken; closing between records is normal. A peer whose header is wrong, or
missing after `handshake_timeout_ms`, is closed, and the connect role retries
it with backoff like an unreachable one. Only after the headers are exchanged
is a peer connected, so dispatches reach only such peers. libnst ignores
payloads received on the telemetry endpoint. Actuation uses its own connection;
see [Actuation control channel](#actuation-control-channel).

The URI selects which side establishes the connection:

- `tcp://HOST:PORT` connects to a listener. It connects in the background and
  reconnects with exponential backoff, so either side may start first.
- `tcp://HOST:PORT?listen` binds `HOST` and accepts peers. An empty host, as in
  `tcp://:9000?listen`, binds every IPv4 and IPv6 interface. libnst accepts
  one peer by default, and a new peer replaces the previous one.

While no peer is connected, a dispatch fails and the dispatch failure policy
applies. The default packet size, which bounds the payloads of one dispatch,
is 1472 bytes on both transports, so telemetry batches the same way over UDP
and TCP. Each TCP endpoint runs one I/O thread in addition to the dispatch
worker.

Options follow the query, joined with `&`, for example
`tcp://collector:9000?keepalive_idle_s=5&reconnect_max_ms=30000`. Unknown or
repeated keys, out-of-range values, and keys for the other role are rejected.

| Key | Values | Default | Role |
| --- | --- | --- | --- |
| `listen` | flag, no value | connect role | selects listen |
| `nodelay` | `0` or `1` | `1` | both |
| `keepalive` | `0` or `1` | `1` | both |
| `keepalive_idle_s` | 1 to 32767 | 10 | both |
| `keepalive_interval_s` | 1 to 32767 | 5 | both |
| `keepalive_count` | 1 to 127 | 3 | both |
| `user_timeout_ms` | 1 to 2147483647 | 20000 | both |
| `send_timeout_ms` | 1 to 2147483647 | 5000 | both |
| `handshake_timeout_ms` | 1 to 2147483647 | 5000 | both; wait for the peer's container header |
| `connect_timeout_ms` | 1 to 2147483647 | 5000 | connect |
| `reconnect_min_ms` | 1 to 2147483647 | 100 | connect |
| `reconnect_max_ms` | 1 to 2147483647 | 10000 | connect |
| `max_clients` | at least 1 | 1; gateway: 256 | listen |
| `when_full` | `reject` or `replace_oldest` | `replace_oldest`; gateway: `reject` | listen |

A peer that exits closes its connection at once. Keepalive closes an idle
connection to a vanished host within about 25 seconds, and `user_timeout_ms`
(`TCP_USER_TIMEOUT`) closes one whose sent data stays unacknowledged. A
restarted listener can rebind its port immediately. TCP does not confirm
application delivery: payloads handed to the kernel before a peer dies are lost
without an error.

## Actuation control channel

An application can let a controller change selected settings, called knobs,
over a TCP connection that is separate from telemetry. Only CPU and GPU power
limits in watts are supported.
The wire format is defined in the zapp repository's
[`api/flatbuffer/actuation/v1/actuation.fbs`](../api/flatbuffer/actuation/v1/actuation.fbs).

```cpp
auto nst = nst::Nst::Create();
nst::Device *gpus = nst->AddDevice(iana_id, schema_id, device_id);
gpus->SetPowerKnobs(nst::KnobType::GPU_POWER,
    { nst::DeviceLocator{ gpu0_uuid, 0 }, nst::DeviceLocator{ gpu1_uuid, 0 } },
    [](const nst::DeviceLocator &device, float watts) {
        return set_gpu_power_limit(device, watts)
            ? nst::ActuationStatus::OK
            : nst::ActuationStatus::FAILED;
    });
nst->SetConfig(nst::ConfigKey::ACTUATION_ENDPOINT_URL,
    std::string("tcp://controller:9100"));
```

The C API offers the same through `nst_device_set_power_knobs()` and
`nst_config_set_actuation_endpoint_url()`.

- **Knobs.** Knobs belong to a `Device`. Each knob is registered with a
  `DeviceLocator` (a 16-byte UUID and an index) that selects the device behind
  it, such as one GPU of a board. On the wire the locator also carries the
  `Device`'s URN, the same one as in telemetry, so it addresses the knob on its
  own. Registering a type again replaces its knobs, an empty list removes them,
  and `RemoveDevice` withdraws all of the device's knobs.
  Replacement and removal do not wait for callbacks already in flight. Keep
  callback resources alive until they finish; disabling the actuation endpoint
  clears all knob registrations and waits for its worker, providing a safe point
  to release them. Register knobs again to use them after re-enabling.
- **Connection.** The channel starts once `ACTUATION_ENDPOINT_URL` is
  non-empty, before or after knobs are registered. Only `tcp://` endpoints are
  accepted, with the role and options described in
  [TCP endpoints](#tcp-endpoints). An empty URL stops it. The channel
  reconnects with backoff like any TCP endpoint.
  Clearing or replacing the URL attempts a terminal response for accepted
  requests and disconnects before waiting for a running callback. The setter
  still waits for callback cleanup before returning; a replacement channel
  starts afterward. Switching URLs preserves knob registrations.
- **Announcement.** On every connection libnst sends an
  `ActuationAnnouncement` (NVIDIA `5703`, type `2001`) listing every knob of
  every device with its type and locator. Changing knobs or removing a device
  while connected sends a new announcement.
- **Requests.** For each knob of an `ActuationRequest` (type `2002`) libnst
  finds the registered device, type and locator, and calls the callback for
  that device and type with the locator and watts.
- **Responses.** libnst answers each request payload with an
  `ActuationResponse` (type `2003`) that carries the request's `request_id`,
  a status per knob, and an overall status: `OK` when every knob is `OK`,
  `FAILED` otherwise. Callbacks may return any `ActuationStatus`. libnst
  reports `UNSUPPORTED` for a knob type the device does not have, and
  `INVALID_KNOB` for an unregistered device or locator. Payloads that are not
  valid requests are dropped without a response.
  On endpoint closure, results recorded before closure are preserved and
  unresolved knobs report `NETWORK_ERROR`. A callback selected for execution
  before closure may begin or finish after disconnection, without a second
  response; later knobs are skipped. It may already have applied its knob, so
  this status does not establish that retrying is safe. Delivery is best effort
  and subject to the TCP send timeout. Unread requests are handled by connection
  closure and the gateway's existing disconnect responses.

Knob callbacks run on the actuation I/O thread, one at a time, while that
thread reads no further requests. Keep them short and do not throw from them.
Do not change actuation configuration or destroy the `Nst` instance from a
callback. Telemetry calls are allowed. If the I/O thread stops on a fatal
error, the next actuation configuration call throws that error, and the call
after it reconnects. Each announcement and response is one payload of at most
65535 bytes.

[`actuate`](tools/actuate/README.md) is a minimal controller for manual
testing, and [`actuation_demo`](examples/actuation_demo/README.md) is a sample
application.

## QUIC endpoints

QUIC endpoints need a build with `NST_ENABLE_QUIC=ON`, the default (see
[Building without QUIC](#building-without-quic)).

`quic://HOST:PORT` sends each packet as one QUIC datagram. The listen
form, `quic://HOST:PORT?listen`, accepts peers. An empty host binds
every interface. Delivery is unreliable and unordered, and the ALPN is
`nst-quic-v1`.

While no peer is connected, a dispatch fails and the dispatch failure
policy applies. The packet size is the smaller of the configured cap
and the peer's negotiated maximum datagram size. `TRANSPORT_PACKET_SIZE`
is that cap and defaults to 1472 bytes when unset, so before the
handshake, when no datagram limit is known yet, the cap applies on its
own. The connect role reconnects with backoff, so either side may start
first. libnst does not consume received datagrams yet.

TLS material is carried in the URI query, alongside `listen`. Each
value is percent-encoded, so a path such as `/etc/nst/cert.pem`
becomes `cert=%2Fetc%2Fnst%2Fcert.pem`. A value may appear at most
once:

| Key | Role |
| --- | --- |
| `ca` | Peer trust anchor. Empty uses the system store on a client. On a listener, a CA also requires client certificates. |
| `cert` | Local certificate. Required to listen. Optional for a client. |
| `key` | Private key paired with the certificate. Both are set, or both are empty. |
| `server_name` | Name a client verifies. Empty uses the URI host. Listeners ignore it. |

`mode=stream` replaces datagrams with one bidirectional stream per
connection, which the client opens. Each direction is framed like a TCP
direction: a container header when the stream starts, then payload records,
and a repeated header between records is skipped. A peer that ends its
direction inside a record breaks the stream; ending it between records only
closes that direction. Delivery is reliable and ordered while the connection
lasts, the packet size has no datagram limit, and at most 4 MiB of
unacknowledged sends queue per connection. A broken stream ends its connection,
and the client reconnects.
Both ends must use the same mode. `mode=datagram` is the default.

TLS changes travel in a new `ENDPOINT_URL`. When only the TLS material
differs and the host, port, and role are unchanged, a listener keeps
its socket and applies the new credentials to later handshakes; a
client reconnects.

## Multiplexing UDP and TCP telemetry with `gateway`

For periodic sensor telemetry CPU, memory, delivery, and latency measurements,
see the optional [gateway benchmark](tools/gateway_bench/README.md).

`gateway` receives NST payloads from UDP datagrams or TCP streams and forwards
each one, in its own container, to one UDP or QUIC output endpoint, with stream
and datagram modes. It uses one
receive thread per bound UDP socket and one per TCP input. The executable is a
command-line showcase for the installed `libnst_gateway` C API.

Build it from inside the CMake build directory:

```bash
cmake --build . --target gateway
```

Configure UDP inputs with repeatable `--input HOST:PORT` and TCP inputs with
repeatable `--tcp-input URI`. An empty input host binds all interfaces. A TCP
input URI must include `listen` and accepts the
[TCP endpoint options](#tcp-endpoints):

```bash
./tools/gateway \
  --output udp://127.0.0.1:9091 \
  --input :10001 \
  --tcp-input 'tcp://:10002?listen&max_clients=16'
```

A TCP sender and the gateway each send a container header when the connection
starts; the sender then sends payload records. Payloads whose container would
not fit one datagram (bodies above 65,521 bytes) are dropped. Multiple TCP
senders can use one listener. TCP and UDP can share a
host and port because they bind separate sockets. A libnst endpoint such as
`tcp://127.0.0.1:10002` connects to this input directly.

Select QUIC stream output with a `quic://` URI (the default QUIC mode). QUIC
uses the fixed ALPN `nst-quic-v1`, verifies the server certificate, and
supports a private CA and optional mutual TLS:

```bash
./tools/gateway \
  --output quic://collector.example.com:9091 \
  --quic-ca /etc/nst/ca.pem \
  --quic-client-cert /etc/nst/client.pem \
  --quic-client-key /etc/nst/client.key \
  --input :10001
```

QUIC uses stream mode by default (`--quic-mode stream`). One persistent
bidirectional stream provides reliable, ordered delivery during a connection.
It starts with one NST container header, followed by one payload record per
forwarded payload; payload headers and bodies retain their bytes.

Select `--quic-mode datagram` for unordered, unreliable delivery. Each forwarded
payload becomes one QUIC datagram holding its own container, limited by the
peer's negotiated maximum size.
Library applications select either mode with `nst_gateway_set_quic_mode()`.

Both modes limit pending payload storage to 4 MiB. While a peer is unavailable,
the gateway drops inputs and reconnects with exponential backoff. There is no
automatic fallback between modes.

Without `--system-uuid`, payload contents remain opaque and each payload keeps
its bytes. Every input payload is forwarded in its own container, so a UDP
datagram with several payloads leaves as several datagrams. Datagrams that are
not NST containers, including empty or truncated ones, are dropped. The gateway
is quiet during normal forwarding.
Add `--debug` to report setup and dropped sends. See
[`tools/gateway/README.md`](tools/gateway/README.md) for IPv6 syntax and full
behavior.

## Embedding `libnst_gateway`

Applications can embed the same gateway through `nst_gateway.h`. The
implementation is C++17, but the installed interface is a C API with an opaque
handle. Endpoint strings are copied by the configuration calls.

```c
#include <nst_gateway.h>

nst_gateway_t *gateway = NULL;
if(nst_gateway_create(&gateway) != NST_GATEWAY_STATUS_OK)
    return 1;

nst_gateway_set_output_uri(gateway, "udp://127.0.0.1:9091");
nst_gateway_add_input(gateway, "", 10001);
nst_gateway_add_input(gateway, "127.0.0.1", 10002);

if(nst_gateway_start(gateway) == NST_GATEWAY_STATUS_OK) {
    /* Another application thread can request shutdown. */
    nst_gateway_stop(gateway);
    nst_gateway_wait(gateway);
}
nst_gateway_destroy(gateway);
```

`nst_gateway_stop()` is thread-safe and nonblocking. `nst_gateway_wait()`
joins all workers and reports a worker failure to the caller. The library never
exits the host process or writes to stderr. Applications can install a
diagnostic callback with `nst_gateway_set_log_callback()` and retrieve detailed
failures with `nst_gateway_get_last_error()`.

For QUIC, call `nst_gateway_set_quic_tls()` after setting the output URI. Empty
CA and server-name values select system trust and the URI host. A client
certificate and private key must be supplied together.

The standard CMake option selects the installed library type:

```bash
cmake .. -DBUILD_SHARED_LIBS=ON  # libnst_gateway.so (default)
cmake .. -DBUILD_SHARED_LIBS=OFF # libnst_gateway.a
```

See [`src/gateway/README.md`](src/gateway/README.md) for the complete lifecycle
and endpoint rules.

## Using the installed library with pkg-config

The `libnst` package installs pkg-config metadata for both libraries. When the
install prefix is on pkg-config's default search path, query or use them with:

```bash
pkg-config --modversion libnst
cc consumer.c -o consumer $(pkg-config --cflags --libs libnst)
pkg-config --modversion libnst_gateway
cc gateway_consumer.c -o gateway_consumer \
  $(pkg-config --cflags --libs libnst_gateway)
```

For an install under a custom prefix, add its pkg-config directory to the
search path first (replace `lib` with the configured `CMAKE_INSTALL_LIBDIR`,
such as `lib64`, when necessary):

```bash
export PKG_CONFIG_PATH=/path/to/prefix/lib/pkgconfig${PKG_CONFIG_PATH:+:${PKG_CONFIG_PATH}}
```

## Debugging UDP, TCP, or QUIC telemetry with `nstener`

`nstener` is a small UDP, TCP, or QUIC listener in `tools/nstener/` that uses
libnst's `NetworkTransport` to handle `TEL` container framing and receive
**NST wire-format** payloads. It prints
**FlatBuffers** telemetry from the schema (`Timeseries`, `SensorManifest`, and
raw payloads) to standard output. Use it when you want to see what another
process is actually sending on the wire without writing a custom listener or
running a full fledged NST environment. Each tool under `tools/` now lives in
its own subdirectory with a short README; see
[`tools/README.md`](tools/README.md) for an index.

Build the tool from inside your CMake build directory:

```bash
cmake --build . --target nstener
```

The executable is produced next to other tools, for example `tools/nstener`.

### Command line

`nstener` defaults to UDP on `0.0.0.0:9091`. Select TCP with
`--transport tcp`, or QUIC with `--transport quic`. QUIC requires
`--cert` and `--key`. `--ca` makes the listener require a client
certificate. `--quic-mode` is `datagram` (the default) or `stream`.
TCP uses libnst's container handshake and payload framing without TLS.
Unknown transport values are rejected.

```text
nstener [--transport udp|tcp|quic] [--port|-p <port>]
       [--host|-b <bind_address>] [--cert <file> --key <file>]
       [--ca <file>] [--quic-mode datagram|stream]
       [--summary|-q] [--print-timestamps|-t]
```

Ports must be in the range 1024–65535. Press **Ctrl-C** to stop; a short
summary of received traffic is printed on exit. `total datagrams` counts
every received UDP or QUIC datagram, including rejected ones. For TCP, and
for QUIC stream mode, it counts one accepted container header per
connection direction, including reconnects. `invalid datagrams` counts
rejected UDP and QUIC datagrams. `invalid payloads` counts schema
validation failures in delivered payloads.

### Example: `nstener` and `api_demo` on the same port

In one terminal, start the listener (here using default port `9091`, the same
default `api_demo` uses for the destination):

```bash
./tools/nstener
```

In another terminal, run the sample publisher. With no arguments, `api_demo`
sends to `127.0.0.1:9091`, which matches the listener above.

```bash
./examples/api_demo
```

You should see decoded payload lines from `nstener` as `api_demo`
sends manifest, timeseries, and raw payload traffic. Stop the listener with
Ctrl-C when you are done.

If you change the port or host for `api_demo`, pass the same values to `nstener`
so the listener binds where the client sends (for example
`nstener --host 127.0.0.1 --port 19091` and
`api_demo --host 127.0.0.1 --port 19091`).

## Third-party dependencies and licenses

libnst itself is Apache-2.0 (see [LICENSE](LICENSE)). It builds against the
pinned third-party sources below. Each one is a git submodule under
`third_party/`, declared in this repository's `.gitmodules`, and its upstream
license text is also copied verbatim into `third_party/licenses/`.

| Dependency | Version | License | Submodule path | Upstream license file | Bundled license copy | Used for |
| --- | --- | --- | --- | --- | --- | --- |
| fmt | 12.2.0 | MIT | `third_party/fmt` | `third_party/fmt/LICENSE` | `third_party/licenses/fmt-LICENSE.txt` | Formatting, linked statically |
| FlatBuffers | 25.12.19 | Apache-2.0 | `third_party/flatbuffers` | `third_party/flatbuffers/LICENSE` | `third_party/licenses/flatbuffers-LICENSE.txt` | Header-only runtime, committed under `api/generated/flatbuffers/`; `flatc` only to regenerate committed code |
| Catch2 | 3.16.1 | BSL-1.0 | `third_party/Catch2` | `third_party/Catch2/LICENSE.txt` | `third_party/licenses/catch2-LICENSE.txt` | Unit tests only |
| MsQuic | 2.6.4 | MIT | `third_party/msquic` | `third_party/msquic/LICENSE` | `third_party/licenses/msquic-LICENSE.txt` | QUIC transport (`NST_ENABLE_QUIC=ON`) |
| OpenSSL | 3.6.5 | Apache-2.0 | `third_party/openssl` | `third_party/openssl/LICENSE.txt` | `third_party/licenses/openssl-LICENSE.txt` | TLS for MsQuic (`NST_ENABLE_QUIC=ON`) |

After cloning, populate the submodules without `--recursive`:

```bash
git clone https://github.com/NVIDIA/libnst.git
cd libnst
git submodule update --init
```

MsQuic declares nested submodules of its own (`clog`, `googletest`, `openssl`,
`quictls`, and `xdp-for-windows`). libnst does not use them, and they are not
part of the source tarball. Avoid `git clone --recurse-submodules` and
`git submodule update --init --recursive`, which fetch them anyway.

The source tarball built by `nst_package_source` copies only the fmt, Catch2,
MsQuic, and OpenSSL trees under `third_party/`, rather than shipping them as
submodules. In that tarball, the OpenSSL release tree is staged at
`third_party/msquic/submodules/openssl/`, where the MsQuic build expects it.
The tarball does not include the FlatBuffers source tree. It ships only the
header-only FlatBuffers runtime under `api/generated/flatbuffers/`, which
keeps its upstream copyright notices, and the license copy in
`third_party/licenses/`. The C++ headers generated from the NST FlatBuffers
schemas are under `api/generated/v1/`. They are NVIDIA code under Apache-2.0,
not a third-party dependency.

[NOTICE.md](NOTICE.md) lists the upstream project and license URL for each
dependency. `third_party/THIRD_PARTY` concatenates the bundled license texts.
Binary packages install it, together with `LICENSE`, `NOTICE.md`, and the
individual license texts, under `share/doc/libnst/`.

## OpenBMC

This repository ships a BitBake recipe at `openbmc/libnst_git.bb` for
integrating libnst into a Phosphor OpenBMC image. The recipe builds libnst
from a local source tree placed next to the recipe. That tree already vendors
fmt, MsQuic, and OpenSSL under `third_party/`, and the header-only FlatBuffers
runtime under `api/generated/`. The recipe does not need a host `flatc`.
A layer that packages fmt and MsQuic itself passes
`NST_USE_SYSTEM_DEPS=ON` and `NST_USE_SYSTEM_MSQUIC=ON` instead (see
"System dependencies" above) and gets a libnst that links the platform
OpenSSL through the packaged MsQuic.

The recipe expects the **source distribution tarball** produced by
`cmake --build . --target nst_package_source` (for example
`libnst-0.1.0-linux-source.tar.gz`), not a raw git checkout. The tarball
contains the generated C++ and FlatBuffers runtime headers under
`api/generated/`, the compiled schema databases as `schema_db/*.bin`, and the
pinned dependency sources under `third_party/`. It does not include `.fbs`
schemas. The build
runs with `FETCHCONTENT_FULLY_DISCONNECTED=ON`, so those files have to be in
the tarball.

Install the recipe and drop the extracted source tree alongside it under the
canonical layer name `nst`:

```bash
cd /path/to/openbmc
mkdir -p meta-phosphor/recipes-phosphor/nst/files

# Recipe
cp /path/to/libnst/openbmc/libnst_git.bb \
   meta-phosphor/recipes-phosphor/nst/libnst_git.bb

# Source tree: extract the distribution tarball and rename to libnst-src
tar -xzf /path/to/libnst-<version>-linux-source.tar.gz \
   -C meta-phosphor/recipes-phosphor/nst/files/
mv meta-phosphor/recipes-phosphor/nst/files/libnst-<version>-linux-source \
   meta-phosphor/recipes-phosphor/nst/files/libnst-src
```

The resulting layout looks like:

```text
openbmc/
  meta-phosphor/
    recipes-phosphor/
      nst/
        libnst_git.bb
        files/
          libnst-src/                        # extracted source tarball
            api/generated/                    # generated C++, FlatBuffers runtime
            third_party/fmt/                  # fmt 12.2.0
            third_party/msquic/               # MsQuic 2.6.4, OpenSSL
            schema_db/*.bin                   # prebuilt schema databases
```

`LIC_FILES_CHKSUM` is verified against `libnst-src/LICENSE`,
`third_party/msquic/LICENSE`, and
`third_party/msquic/submodules/openssl/LICENSE.txt`, all of which the source
tarball contains, so no other sidecar files are needed. Update the `LICENSE`
checksum in the recipe whenever that file changes.

Initialize the build environment using the OpenBMC `setup` script (picks a
machine-specific `TEMPLATECONF` that wires up `meta-phosphor` and the BSP
layers in `bblayers.conf`). Pick any Phosphor-supported machine, for example
`romulus`:

```bash
cd /path/to/openbmc
. ./setup romulus build
bitbake libnst
```

To also include libnst in a full image, add it to `IMAGE_INSTALL` after the
build environment has been initialized, then build the image:

```bash
echo 'IMAGE_INSTALL:append = " libnst"' \
  >> conf/local.conf
bitbake obmc-phosphor-image
```
