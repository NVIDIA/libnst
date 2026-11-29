<!--
SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES. All rights reserved.
SPDX-License-Identifier: Apache-2.0
-->

# Migrating from libzapp 0.3 to libnst 0.4

This guide is for integrations built against the 0.3 source distribution and
includes recommendations for vendor integrations. Rebuild your application
against the 0.4 headers and library.

## API changes at a glance

| Area | 0.3 | 0.4 migration |
| --- | --- | --- |
| C++ instance ownership | `zapp_create()` with a `zapp_destroy` deleter | Use `nst::Nst::Create()`, which returns a managed `NstPtr`. |
| Version | `zapp->Version()` | Use static `nst::Nst::Version()`. |
| Device identity | Sensors registered directly on `Zapp` | Register a device with `Nst::AddDevice(iana_id, schema_id, device_id)`. |
| Sensor operations | `Zapp::AddSensor`, `RemoveSensor`, `AcquireReading`, `ReleaseReading` | Call these methods on the owning `Device`. |
| Sensor IDs | String/byte IDs | Use signed `int32_t` IDs, scoped to each device. |
| Sensor units | `SensorInfo::measurement_type` and `MeasurementType` | Use `SensorInfo::unit` with `PLDMSensorUnits` or `GPUMgmtUnits`. |
| Telemetry dispatch | `Dispatch()` returns `void` | It now returns `bool`: `true` when data was sent, `false` when no data was sent. |
| Forwarder executable | `proxy` | Renamed `gateway`. Embed it via the new `libnst_gateway` library ([`nst_gateway.h`](../src/gateway/nst_gateway.h), pkg-config `libnst_gateway`). |

Configuration, raw payloads, `Dispatch()`, and `DispatchManifest()` remain on
`Nst`. Dispatch sends buffered telemetry from all registered devices; manifest
dispatch sends the combined sensor manifest.

These API changes are reflected in the
[C++ API demo](../examples/api_demo/main.cpp).

The old C-linkage factory declarations in `zapp_api.h` have been replaced by a
separate C API in [nst_c.h](../src/nst_c.h). If your integration uses those
entry points directly, follow the [C API demo](../examples/api_demo_c/main.c)
for opaque handles, status returns, and device-scoped operations.

## Choose a device URN and assign sensor IDs

Read [Choosing a device identity](../README.md#choosing-a-device-identity)
before calling `AddDevice`. The inputs form the device URN included in telemetry
and manifests:

- `iana_id`: the schema owner's assigned IANA Private Enterprise Number (PEN).
  Use your organization's allocation or the allocation of the organization
  maintaining the schema. The demo's NVIDIA PEN is not a vendor default.
- `schema_id`: a compact 28-bit ID for the sensor contract. Keep it unchanged
  when sensor meanings, types, units, and expected set stay unchanged; allocate
  a new ID when that contract changes.
- `device_id`: a compact 62-bit ID, distinct among devices registered at the
  same time through one libnst instance.

libnst packs these into UUIDv8 form. Pass the compact values; the library
inserts the version and variant bits. PEN `32473` is reserved for documentation
and isolated fixtures; deployed pilots need an assigned PEN.

Sensor IDs are opaque signed `int32_t` values, scoped to the device.
Keep the same ID in manifest entries, `AcquireReading`, and snapshot values.
Different devices may reuse an ID.
This matters only for systems that declare more than one device, which is
unlikely in most integrations.

Replace string/byte IDs with an explicit numeric mapping for your sensor contract.
`SensorInfo::GenerateID()` and `SensorInfo::ToString()` have been removed.

For example, an initialization fragment using your allocated `iana_id`,
`schema_id`, and `device_id` can retain manual telemetry dispatch:

```cpp
auto nst = nst::Nst::Create();
nst->SetConfig(nst::ConfigKey::ENDPOINT_URL,
               std::string{"udp://127.0.0.1:9091"});
nst->SetConfig(nst::ConfigKey::ACTIVE, true);
auto *device = nst->AddDevice(iana_id, schema_id, device_id);

constexpr int32_t POWER_SENSOR_ID = 1;
nst::SensorInfo power_sensor;
power_sensor.sensor_id = POWER_SENSOR_ID;
power_sensor.unit = nst::PLDMSensorUnits::Watts;
device->AddSensor(power_sensor);

nst->DispatchManifest();
nst->SetConfig(nst::ConfigKey::MANIFEST_INTERVAL_MS, 5000ULL);
nst->SetConfig(nst::ConfigKey::MANIFEST_AUTO_SEND, true);

auto *reading = device->AcquireReading(POWER_SENSOR_ID,
                                       nst::Nst::Precision::FLOAT64);
reading->AddValue(100.0);
nst->Dispatch();
device->ReleaseReading(reading);
```

The parent `Nst` owns the `Device`; the device owns its readings and snapshots.
Release child handles through that device before removing it or destroying the
parent. Serialize handle acquisition, release, removal, and destruction against
use of the affected handles.

## Update units and value types

Replace `SensorInfo::measurement_type` with `SensorInfo::unit`, using
`PLDMSensorUnits` or `GPUMgmtUnits` instead of `MeasurementType`. Prefer a
PLDM unit; `GPUMgmtUnits` covers the few units PLDM lacks (absolute humidity,
linear velocity, rotational acceleration). Report values in the base unit, for
example joules rather than kilowatt-hours.

Readings now also support `UINT16`, `INT32`, `UINT32`, `INT64`, `UINT64`,
`BYTE`, and `BOOL`, alongside `INT16`, `FLOAT32`, and `FLOAT64`. Match the scalar
type passed to `AddValue` to the reading's precision. The optional `Snapshot`
API captures values from multiple sensors at one instant.

See the [C++ API demo](../examples/api_demo/main.cpp) and
[C API demo](../examples/api_demo_c/main.c) for examples.

## Send manifests periodically and on Redfish configuration access

**Enable manifest auto-dispatch in your integration.** This option is disabled
by default. We recommend keeping it enabled so a
receiver that starts later or misses a manifest can discover the current sensor
metadata. Send the manifest once after registering sensors, then enable periodic
sends as shown above. The default period is 5000 ms; intervals must be nonzero.
Manifest sends require an active instance and a configured endpoint.

**Also wire manifest dispatch into access to your Redfish ZAPP configuration
resource.** When a client accesses that configuration URL, have the
application's Redfish handler call `nst->DispatchManifest()`. For a request
that changes the endpoint or activation settings, apply those settings before
dispatching so the manifest uses the current destination. This gives the
receiver an immediate opportunity to obtain sensor metadata.

This hook belongs in your Redfish service: libnst does not observe HTTP
requests or install a Redfish route. Use your integration's ZAPP configuration
path. The call sends the manifest to the configured telemetry endpoint; it does
not place the manifest in the HTTP response. Populating a sensor's
`redfish_metadata.path` does not install this hook. A manual manifest dispatch
also resets the periodic manifest timer.

## Telemetry auto-send is optional

If your prototype already calls `Dispatch()` on an application timer or after
collecting a batch, you can keep that approach. Telemetry auto-send is disabled
by default and is independent of manifest auto-send. The current demo opts in:

```cpp
nst->SetConfig(nst::ConfigKey::TELEMETRY_INTERVAL_MS, 50ULL);
nst->SetConfig(nst::ConfigKey::TELEMETRY_AUTO_SEND, true);
```

When enabled, the worker dispatches buffered telemetry after the configured
interval from the first buffered value; later values do not postpone the batch.
The default interval is 1000 ms and zero is invalid. Manual dispatch remains
available. Choose the interval to suit your batching needs; copying the demo's
50 ms interval is optional. Explicitly dispatch pending telemetry before
shutdown if you need a final send: destruction does not flush it.

Review failure handling even if you keep manual dispatch. The default
`DISPATCH_FAILURE_POLICY` is `DISCARD_BUFFERED`, which drops a failed batch.
`RETAIN_BUFFERED` preserves it, with automatic retries when telemetry auto-send
is enabled. Packet overflow can trigger an earlier dispatch during an addition;
an individual value that cannot fit is rejected. The README's
[dispatch guidance](../README.md#automatic-dispatch-and-concurrency) covers
scheduling, failure, and synchronization contracts.

## Leave system_uuid unset

For vendor integrations, leave `ConfigKey::SYSTEM_UUID` unset and omit the
demo's `--system-uuid` option. This is an extension for NVIDIA products; it is
not needed to identify your device. Use the device URN described above.

The default produces NVIDIA type 1 telemetry. Setting a system UUID switches
generated telemetry to type 3 aggregate payloads. An all-zero UUID also enables
that mode, so do not set zeros as an unused placeholder. Read the
[system UUID guidance](../README.md#system-uuid-and-type-3-telemetry) if your
NVIDIA integration specifically requires it.
