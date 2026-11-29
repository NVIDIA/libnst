// SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include <stdbool.h>
#include <stdint.h>
#include "nst_c.h"

static nst_actuation_status_t apply_power_limit(void *user_data, nst_device_locator_t const *device, float watts)
{
    (void)user_data;
    return device->index == 0 && watts > 0.0f ? NST_ACTUATION_OK : NST_ACTUATION_INVALID_VALUE;
}

int main(void)
{
    nst_t *nst = 0;
    int rc = 0;
    if(nst_create(&nst) != NST_STATUS_OK)
        return 1;

#ifdef NST_ENABLE_STATISTICS
    uint64_t counter = 1;
    if(nst_get_statistics_counter(nst, NST_STATISTICS_PACKETS_SENT, &counter) != NST_STATUS_OK || counter != 0 || nst_reset_statistics_counter(nst, NST_STATISTICS_PACKETS_SENT) != NST_STATUS_OK
        || nst_reset_statistics(nst) != NST_STATUS_OK)
        return 1;
#endif

    if(nst_config_set_active(nst, true) != NST_STATUS_OK)
    {
        rc = 2;
        goto cleanup;
    }

    bool active = false;
    if(nst_config_get_active(nst, &active) != NST_STATUS_OK || !active)
    {
        rc = 3;
        goto cleanup;
    }

    if(nst_config_set_telemetry_interval_ms(nst, 250) != NST_STATUS_OK || nst_config_set_telemetry_auto_send(nst, true) != NST_STATUS_OK
        || nst_config_set_dispatch_failure_policy(nst, NST_DISPATCH_FAILURE_RETAIN_BUFFERED) != NST_STATUS_OK)
    {
        rc = 9;
        goto cleanup;
    }
    uint64_t telemetry_interval_ms = 0;
    bool telemetry_auto_send = false;
    nst_dispatch_failure_policy_t failure_policy = NST_DISPATCH_FAILURE_DISCARD_BUFFERED;
    if(nst_config_get_telemetry_interval_ms(nst, &telemetry_interval_ms) != NST_STATUS_OK || telemetry_interval_ms != 250
        || nst_config_get_telemetry_auto_send(nst, &telemetry_auto_send) != NST_STATUS_OK || !telemetry_auto_send || nst_config_get_dispatch_failure_policy(nst, &failure_policy) != NST_STATUS_OK
        || failure_policy != NST_DISPATCH_FAILURE_RETAIN_BUFFERED)
    {
        rc = 10;
        goto cleanup;
    }

    uint8_t uuid[16] = { 0 };
    uint8_t uuid_copy[16];
    bool uuid_enabled = false;
    if(nst_config_set_system_uuid(nst, uuid) != NST_STATUS_OK || nst_config_get_system_uuid(nst, uuid_copy, &uuid_enabled) != NST_STATUS_OK || !uuid_enabled || uuid_copy[0] != 0
        || nst_config_set_system_uuid(nst, 0) != NST_STATUS_OK || nst_config_get_system_uuid(nst, uuid_copy, &uuid_enabled) != NST_STATUS_OK || uuid_enabled)
    {
        rc = 11;
        goto cleanup;
    }

    const int32_t sensor_id = -1;
    const uint32_t iana_id = 5703;
    const uint32_t schema_id = 1;
    const uint64_t device_id = 1;
    nst_device_t *device = 0;
    if(nst_add_device(nst, iana_id, schema_id, device_id, &device) != NST_STATUS_OK)
    {
        rc = 4;
        goto cleanup;
    }

    const nst_device_locator_t knob_locators[] = {
        { uuid, 0 },
        { uuid, 1 }
    };
    if(nst_device_set_power_knobs(device, NST_KNOB_CPU_POWER, knob_locators, 2, apply_power_limit, 0) != NST_STATUS_OK)
    {
        rc = 12;
        goto cleanup;
    }
    nst_sensor_info_t sensor = { 0 };
    sensor.sensor_id = sensor_id;
    sensor.unit.kind = NST_SENSOR_UNIT_PLDM;
    sensor.unit.value.pldm = NST_PLDM_SENSOR_UNIT_NONE;
    if(nst_device_add_sensor(device, &sensor) != NST_STATUS_OK || nst_device_dispatch_sensor_manifest(device, &sensor_id, 1) != NST_STATUS_OK
        || nst_device_remove_sensor(device, sensor_id) != NST_STATUS_OK)
    {
        rc = 4;
        goto cleanup;
    }

    nst_reading_t *reading = 0;
    if(nst_device_acquire_reading(device, sensor_id, NST_PRECISION_INT64, 0, &reading) != NST_STATUS_OK || nst_reading_add_int64(0, INT64_C(-5000000000)) != NST_STATUS_INVALID_ARGUMENT)
    {
        rc = 5;
        goto cleanup;
    }
    if(nst_device_release_reading(device, reading) != NST_STATUS_OK)
    {
        rc = 6;
        goto cleanup;
    }

    nst_snapshot_t *snapshot = 0;
    if(nst_device_acquire_snapshot(device, &snapshot) != NST_STATUS_OK || nst_device_release_snapshot(device, snapshot) != NST_STATUS_OK)
    {
        rc = 7;
        goto cleanup;
    }

    nst_schema_database_t *database = 0;
    nst_schema_sensor_t schema_sensor;
    bool found = true;
    size_t required_size = 0;
    const nst_device_identity_t identity = { iana_id, schema_id, device_id };
    if(nst_schema_database_load("/nonexistent/nst.schema-db.bin", &database) != NST_STATUS_RUNTIME_ERROR || database
        || nst_schema_database_find_sensor(database, iana_id, schema_id, "", "temp", &found, &schema_sensor) != NST_STATUS_INVALID_ARGUMENT
        || nst_schema_database_get_sensor_manifest_json(database, &identity, 1, 0, 0, &required_size) != NST_STATUS_INVALID_ARGUMENT || nst_set_schema_database(nst, database) != NST_STATUS_OK
        || nst_device_find_sensor(device, "", "temp", &found, &schema_sensor) != NST_STATUS_OK || found || nst_get_sensor_manifest_json(nst, 0, 0, &required_size) != NST_STATUS_BUFFER_TOO_SMALL
        || required_size != 1)
    {
        rc = 13;
        goto cleanup;
    }
    nst_schema_database_destroy(database);

    if(nst_remove_device(nst, device) != NST_STATUS_OK)
        rc = 8;

cleanup:
    nst_destroy(nst);
    return rc;
}
