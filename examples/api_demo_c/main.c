// SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif

#include <errno.h>
#include <inttypes.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "../../tools/uuid.h"
#include "nst_c.h"

static const int32_t POWER_SENSOR_ID = 1;
static const int32_t TEMP_SENSOR_ID = 2;
static const int32_t FAN_SENSOR_ID = 3;
static const uint32_t DEVICE_IANA_ID = 5703;
static const uint32_t DEVICE_SCHEMA_ID = 1;
static const uint64_t DEVICE_ID = 1;

static void sleep_ms(unsigned int ms)
{
    struct timespec ts;
    ts.tv_sec = ms / 1000;
    ts.tv_nsec = (long)(ms % 1000) * 1000000L;
    while(nanosleep(&ts, &ts) == -1 && errno == EINTR)
    {
    }
}

static uint64_t current_time_ms(void)
{
    struct timespec ts;
    if(clock_gettime(CLOCK_REALTIME, &ts) != 0)
        return 0;
    return (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)ts.tv_nsec / 1000000ULL;
}

static int parse_port(const char *value, uint16_t *out_port)
{
    char *end = NULL;
    unsigned long parsed = strtoul(value, &end, 10);
    if(end == value || *end != '\0' || parsed > 65535UL || parsed < 1024UL)
        return 0;
    *out_port = (uint16_t)parsed;
    return 1;
}

static void print_usage(const char *argv0)
{
    fprintf(stderr, "usage: %s [--host|-h <host>] [--port|-p <port>] [--system-uuid UUID]\n", argv0);
}

int main(int argc, char *argv[])
{
    const uint16_t default_port = 9091;
    const char *default_host = "127.0.0.1";
    uint16_t port = default_port;
    const char *host = default_host;
    int rc = 0;
    uint8_t system_uuid[16] = { 0 };
    bool system_uuid_enabled = false;

    switch(argc)
    {
    case 1:
        break;
    case 3:
    case 5:
    case 7:
        for(int i = 1; i < argc; i += 2)
        {
            if(strcmp(argv[i], "--port") == 0 || strcmp(argv[i], "-p") == 0)
            {
                if(!parse_port(argv[i + 1], &port))
                {
                    fprintf(stderr, "error: port must be between 1024 and 65535\n");
                    return 1;
                }
            }
            else if(strcmp(argv[i], "--system-uuid") == 0)
            {
                if(system_uuid_enabled || !parse_system_uuid(argv[i + 1], system_uuid))
                {
                    fprintf(stderr, "error: --system-uuid requires one canonical UUID value\n");
                    return 1;
                }
                system_uuid_enabled = true;
            }
            else if(strcmp(argv[i], "--host") == 0 || strcmp(argv[i], "-h") == 0)
                host = argv[i + 1];
            else
            {
                print_usage(argv[0]);
                return 1;
            }
        }
        break;
    default:
        print_usage(argv[0]);
        return 1;
    }

    nst_t *nst = NULL;
    nst_device_t *device = NULL;
    nst_reading_t *power_reading = NULL;
    nst_reading_t *temperature_reading = NULL;
    nst_reading_t *fan_reading = NULL;
    nst_snapshot_t *snapshot = NULL;
    nst_status_t status = NST_STATUS_OK;

    status = nst_create(&nst);
    if(status != NST_STATUS_OK)
    {
        fprintf(stderr, "error: failed to create nst: %s\n", nst_status_string(status));
        return 1;
    }

    status = nst_config_set_system_uuid(nst, system_uuid_enabled ? system_uuid : NULL);
    if(status != NST_STATUS_OK)
    {
        fprintf(stderr, "error: failed to set system UUID: %s\n", nst_status_string(status));
        rc = 1;
        goto cleanup;
    }

    printf("version: %s\n", nst_version());
    printf("using: udp://%s:%" PRIu16 "\n", host, port);

    char endpoint_url[512];
    if(snprintf(endpoint_url, sizeof(endpoint_url), "udp://%s:%" PRIu16, host, port) >= (int)sizeof(endpoint_url))
    {
        fprintf(stderr, "error: endpoint URL is too long\n");
        rc = 1;
        goto cleanup;
    }

    status = nst_config_set_endpoint_url(nst, endpoint_url);
    if(status != NST_STATUS_OK)
    {
        fprintf(stderr, "error: failed to set endpoint URL: %s\n", nst_status_string(status));
        rc = 1;
        goto cleanup;
    }

    status = nst_config_set_active(nst, true);
    if(status != NST_STATUS_OK)
    {
        fprintf(stderr, "error: failed to activate nst: %s\n", nst_status_string(status));
        rc = 1;
        goto cleanup;
    }

    status = nst_config_set_transport_packet_size(nst, 10240ULL);
    if(status != NST_STATUS_OK)
    {
        fprintf(stderr, "error: failed to set packet size: %s\n", nst_status_string(status));
        rc = 1;
        goto cleanup;
    }

    status = nst_config_set_telemetry_interval_ms(nst, 50ULL);
    if(status == NST_STATUS_OK)
        status = nst_config_set_telemetry_auto_send(nst, true);
    if(status != NST_STATUS_OK)
    {
        fprintf(stderr, "error: failed to enable telemetry auto-send: %s\n", nst_status_string(status));
        rc = 1;
        goto cleanup;
    }

    status = nst_add_device(nst, DEVICE_IANA_ID, DEVICE_SCHEMA_ID, DEVICE_ID, &device);
    if(status != NST_STATUS_OK)
    {
        fprintf(stderr, "error: failed to add device: %s\n", nst_status_string(status));
        rc = 1;
        goto cleanup;
    }

    nst_device_detail_t power_detail = { 0 };
    power_detail.type = "Node";
    power_detail.model_name = "PowerSensor";
    nst_sensor_info_t power_sensor = { 0 };
    power_sensor.sensor_id = POWER_SENSOR_ID;
    power_sensor.unit.kind = NST_SENSOR_UNIT_PLDM;
    power_sensor.unit.value.pldm = NST_PLDM_SENSOR_UNIT_WATTS;
    power_sensor.device_detail = &power_detail;
    status = nst_device_add_sensor(device, &power_sensor);
    if(status != NST_STATUS_OK)
    {
        fprintf(stderr, "error: failed to add power sensor: %s\n", nst_status_string(status));
        rc = 1;
        goto cleanup;
    }

    nst_device_detail_t temp_detail = { 0 };
    temp_detail.type = "Node";
    temp_detail.model_name = "TempSensor";
    nst_sensor_info_t temp_sensor = { 0 };
    temp_sensor.sensor_id = TEMP_SENSOR_ID;
    temp_sensor.unit.kind = NST_SENSOR_UNIT_PLDM;
    temp_sensor.unit.value.pldm = NST_PLDM_SENSOR_UNIT_DEGREES_C;
    temp_sensor.device_detail = &temp_detail;
    status = nst_device_add_sensor(device, &temp_sensor);
    if(status != NST_STATUS_OK)
    {
        fprintf(stderr, "error: failed to add temperature sensor: %s\n", nst_status_string(status));
        rc = 1;
        goto cleanup;
    }

    status = nst_dispatch_manifest(nst);
    if(status != NST_STATUS_OK)
    {
        fprintf(stderr, "error: failed to dispatch manifest: %s\n", nst_status_string(status));
        rc = 1;
        goto cleanup;
    }

    /* a sensor that shows up later: send just its manifest entry instead of the whole manifest */
    nst_device_detail_t fan_detail = { 0 };
    fan_detail.type = "Node";
    fan_detail.model_name = "FanSensor";
    nst_sensor_info_t fan_sensor = { 0 };
    fan_sensor.sensor_id = FAN_SENSOR_ID;
    fan_sensor.unit.kind = NST_SENSOR_UNIT_PLDM;
    fan_sensor.unit.value.pldm = NST_PLDM_SENSOR_UNIT_RPM;
    fan_sensor.device_detail = &fan_detail;
    status = nst_device_add_sensor(device, &fan_sensor);
    if(status != NST_STATUS_OK)
    {
        fprintf(stderr, "error: failed to add fan sensor: %s\n", nst_status_string(status));
        rc = 1;
        goto cleanup;
    }

    status = nst_device_dispatch_sensor_manifest(device, &FAN_SENSOR_ID, 1);
    if(status != NST_STATUS_OK)
    {
        fprintf(stderr, "error: failed to dispatch fan sensor manifest: %s\n", nst_status_string(status));
        rc = 1;
        goto cleanup;
    }

    status = nst_config_set_manifest_interval_ms(nst, 5000ULL);
    if(status != NST_STATUS_OK)
    {
        fprintf(stderr, "error: failed to set manifest interval: %s\n", nst_status_string(status));
        rc = 1;
        goto cleanup;
    }

    status = nst_config_set_manifest_auto_send(nst, true);
    if(status != NST_STATUS_OK)
    {
        fprintf(stderr, "error: failed to enable manifest auto-send: %s\n", nst_status_string(status));
        rc = 1;
        goto cleanup;
    }

    status = nst_device_acquire_reading(device, POWER_SENSOR_ID, NST_PRECISION_FLOAT64, 0, &power_reading);
    if(status != NST_STATUS_OK)
    {
        fprintf(stderr, "error: failed to acquire power reading: %s\n", nst_status_string(status));
        rc = 1;
        goto cleanup;
    }

    status = nst_device_release_reading(device, power_reading);
    power_reading = NULL;
    if(status != NST_STATUS_OK)
    {
        fprintf(stderr, "error: failed to release power reading: %s\n", nst_status_string(status));
        rc = 1;
        goto cleanup;
    }

    status = nst_device_acquire_reading(device, POWER_SENSOR_ID, NST_PRECISION_FLOAT64, 0, &power_reading);
    if(status != NST_STATUS_OK)
    {
        fprintf(stderr, "error: failed to acquire power reading: %s\n", nst_status_string(status));
        rc = 1;
        goto cleanup;
    }

    status = nst_device_release_reading(device, power_reading);
    power_reading = NULL;
    if(status != NST_STATUS_OK)
    {
        fprintf(stderr, "error: failed to release power reading: %s\n", nst_status_string(status));
        rc = 1;
        goto cleanup;
    }

    status = nst_device_acquire_reading(device, POWER_SENSOR_ID, NST_PRECISION_FLOAT64, 0, &power_reading);
    if(status != NST_STATUS_OK)
    {
        fprintf(stderr, "error: failed to acquire existing power reading: %s\n", nst_status_string(status));
        rc = 1;
        goto cleanup;
    }

    status = nst_device_acquire_reading(device, TEMP_SENSOR_ID, NST_PRECISION_INT16, 0, &temperature_reading);
    if(status != NST_STATUS_OK)
    {
        fprintf(stderr, "error: failed to acquire temperature reading: %s\n", nst_status_string(status));
        rc = 1;
        goto cleanup;
    }

    status = nst_device_acquire_reading(device, FAN_SENSOR_ID, NST_PRECISION_UINT16, 0, &fan_reading);
    if(status != NST_STATUS_OK)
    {
        fprintf(stderr, "error: failed to acquire fan reading: %s\n", nst_status_string(status));
        rc = 1;
        goto cleanup;
    }

    status = nst_device_acquire_snapshot(device, &snapshot);
    if(status != NST_STATUS_OK)
    {
        fprintf(stderr, "error: failed to acquire snapshot: %s\n", nst_status_string(status));
        rc = 1;
        goto cleanup;
    }

    for(uint32_t i = 0; i < 10; ++i)
    {
        status = nst_reading_add_float64(power_reading, 100.0 + i * 10);
        if(status != NST_STATUS_OK)
        {
            fprintf(stderr, "error: failed to add power reading value: %s\n", nst_status_string(status));
            rc = 1;
            goto cleanup;
        }

        status = nst_reading_add_float64(power_reading, 100.0 + i * 10 + 5);
        if(status != NST_STATUS_OK)
        {
            fprintf(stderr, "error: failed to add power reading value: %s\n", nst_status_string(status));
            rc = 1;
            goto cleanup;
        }

        status = nst_reading_add_int16(temperature_reading, (int16_t)(30 + i * 2));
        if(status != NST_STATUS_OK)
        {
            fprintf(stderr, "error: failed to add temperature reading value: %s\n", nst_status_string(status));
            rc = 1;
            goto cleanup;
        }

        status = nst_reading_add_uint16(fan_reading, (uint16_t)(2000 + i * 50));
        if(status != NST_STATUS_OK)
        {
            fprintf(stderr, "error: failed to add fan reading value: %s\n", nst_status_string(status));
            rc = 1;
            goto cleanup;
        }

        status = nst_snapshot_add_uint16(snapshot, FAN_SENSOR_ID, (uint16_t)(2000 + i * 50));
        if(status != NST_STATUS_OK)
        {
            fprintf(stderr, "error: failed to add snapshot value: %s\n", nst_status_string(status));
            rc = 1;
            goto cleanup;
        }

        /* The worker sends this batch 50 ms after its first value. */
        sleep_ms(100);
    }

    status = nst_device_release_snapshot(device, snapshot);
    snapshot = NULL;
    if(status != NST_STATUS_OK)
    {
        fprintf(stderr, "error: failed to release snapshot: %s\n", nst_status_string(status));
        rc = 1;
        goto cleanup;
    }

    status = nst_device_release_reading(device, fan_reading);
    fan_reading = NULL;
    if(status != NST_STATUS_OK)
    {
        fprintf(stderr, "error: failed to release fan reading: %s\n", nst_status_string(status));
        rc = 1;
        goto cleanup;
    }

    status = nst_device_release_reading(device, power_reading);
    power_reading = NULL;
    if(status != NST_STATUS_OK)
    {
        fprintf(stderr, "error: failed to release power reading: %s\n", nst_status_string(status));
        rc = 1;
        goto cleanup;
    }

    nst_window_reading_t window_reading1 = { 0 };
    window_reading1.nsamples = 2;
    window_reading1.min = 30.0;
    window_reading1.max = 60.0;
    window_reading1.average = 45.0;
    window_reading1.start_ms = current_time_ms();
    window_reading1.end_ms = window_reading1.start_ms + 100;
    status = nst_reading_add_window(temperature_reading, &window_reading1);
    if(status != NST_STATUS_OK)
    {
        fprintf(stderr, "error: failed to add temperature window reading: %s\n", nst_status_string(status));
        rc = 1;
        goto cleanup;
    }

    nst_window_reading_t window_reading2 = { 0 };
    window_reading2.nsamples = 2;
    window_reading2.min = 35.0;
    window_reading2.max = 50.0;
    window_reading2.average = 42.5;
    window_reading2.start_ms = current_time_ms();
    window_reading2.end_ms = window_reading2.start_ms + 100;
    status = nst_reading_add_window(temperature_reading, &window_reading2);
    if(status != NST_STATUS_OK)
    {
        fprintf(stderr, "error: failed to add temperature window reading: %s\n", nst_status_string(status));
        rc = 1;
        goto cleanup;
    }

    bool sent = false;
    status = nst_dispatch(nst, &sent);
    if(status != NST_STATUS_OK)
    {
        fprintf(stderr, "error: failed to dispatch telemetry: %s\n", nst_status_string(status));
        rc = 1;
        goto cleanup;
    }

    status = nst_device_release_reading(device, temperature_reading);
    temperature_reading = NULL;
    if(status != NST_STATUS_OK)
    {
        fprintf(stderr, "error: failed to release temperature reading: %s\n", nst_status_string(status));
        rc = 1;
        goto cleanup;
    }

    const uint32_t test_iana_id = 12345;
    const uint32_t test_a_payload_type_id = 2;
    const uint32_t test_b_payload_type_id = 3;
    uint8_t test_a_payload_data[1024];
    uint8_t test_b_payload_data[2048];
    memset(test_a_payload_data, 'A', 1024);
    memset(test_b_payload_data, 'B', 2048);

    status = nst_add_raw_payload(nst, test_iana_id, test_b_payload_type_id, test_b_payload_data, 2048);
    if(status != NST_STATUS_OK)
    {
        fprintf(stderr, "error: failed to add raw payload: %s\n", nst_status_string(status));
        rc = 1;
        goto cleanup;
    }

    status = nst_add_raw_payload(nst, test_iana_id, test_a_payload_type_id, test_a_payload_data, 1024);
    if(status != NST_STATUS_OK)
    {
        fprintf(stderr, "error: failed to add raw payload: %s\n", nst_status_string(status));
        rc = 1;
        goto cleanup;
    }

    status = nst_dispatch(nst, &sent);
    if(status != NST_STATUS_OK)
    {
        fprintf(stderr, "error: failed to dispatch telemetry: %s\n", nst_status_string(status));
        rc = 1;
        goto cleanup;
    }

cleanup:
    if(snapshot)
        nst_device_release_snapshot(device, snapshot);
    if(fan_reading)
        nst_device_release_reading(device, fan_reading);
    if(power_reading)
        nst_device_release_reading(device, power_reading);
    if(temperature_reading)
        nst_device_release_reading(device, temperature_reading);
    nst_destroy(nst);
    return rc;
}
