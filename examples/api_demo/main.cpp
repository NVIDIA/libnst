// SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include <charconv>
#include <chrono>
#include <fmt/format.h>
#include <iostream>
#include <memory>
#include <string>
#include <thread>
#include <vector>
#include "../../tools/uuid.h"
#include "nst_api.h"

// Sensor IDs are signed 32-bit values; they must match between the manifest, AcquireReading and snapshots.
static constexpr int32_t POWER_SENSOR_ID = 1;
static constexpr int32_t TEMP_SENSOR_ID = 2;
static constexpr int32_t FAN_SENSOR_ID = 3;
static constexpr uint32_t DEVICE_IANA_ID = 5703;
static constexpr uint32_t DEVICE_SCHEMA_ID = 123456;
static constexpr uint64_t DEVICE_ID = 11223344;

int main(int argc, char *argv[])
{
    const uint16_t default_port = 9091;
    const std::string default_host = "127.0.0.1";
    uint16_t port = default_port;
    std::string host = default_host;
    std::optional<nst::SystemUUID> system_uuid;

    // parse command line arguments
    switch(argc)
    {
    case 1:
        // no arguments, use default values
        break;
    case 3:
    case 5:
    case 7:
        // parse arguments in pairs with the prefix and value, e.g. --port 9091 --host 127.0.0.1
        for(int i = 1; i < argc; i += 2)
        {
            std::string_view arg = std::string_view(argv[i]);
            if(arg == "--port" || arg == "-p")
            {
                // parse port value; reject non-numeric, partial (e.g. "80abc"),
                // or out-of-range input via the same error path as bad ports.
                std::string_view port_arg = std::string_view(argv[i + 1]);
                unsigned long port_val = 0;
                auto [ptr, ec] = std::from_chars(port_arg.data(), port_arg.data() + port_arg.size(), port_val);
                if(ec != std::errc() || ptr != port_arg.data() + port_arg.size() || port_val > 65535 || port_val < 1024)
                {
                    std::cerr << fmt::format("error: port must be between 1024 and 65535\n");
                    return 1;
                }
                port = static_cast<uint16_t>(port_val);
            }
            else if(arg == "--system-uuid")
            {
                nst::SystemUUID uuid{};
                if(system_uuid || !parse_system_uuid(argv[i + 1], uuid.data()))
                {
                    std::cerr << "error: --system-uuid requires one canonical UUID value\n";
                    return 1;
                }
                system_uuid = uuid;
            }
            else if(arg == "--host" || arg == "-h")
                host = std::string_view(argv[i + 1]);
            else
            {
                std::cerr << fmt::format("error: unknown option {}\n", arg);
                std::cerr << fmt::format("usage: {} [--host|-h <host>] [--port|-p <port>] [--system-uuid UUID]\n", argv[0]);
                return 1;
            }
        }
        break;
    default:
        // invalid number of arguments
        std::cerr << fmt::format("usage: {} [--host|-h <host>] [--port|-p <port>] [--system-uuid UUID]\n", argv[0]);
        return 1;
    }

    try
    {
        auto nst = nst::Nst::Create();

        // version string is embedded in the library
        std::cout << fmt::format("version: {}", nst::Nst::Version()) << std::endl;
        std::cout << fmt::format("using: udp://{}:{}", host, port) << std::endl;

        nst->SetConfig(nst::ConfigKey::SYSTEM_UUID, system_uuid);

        // initialize endpoint and activate the Nst system
        // in future it can support other protocols, such as "grpc://nbus-server:50051" and "mqtt://nbus-server:1883"
        nst->SetConfig(nst::ConfigKey::ENDPOINT_URL, fmt::format("udp://{}:{}", host, port));
        nst->SetConfig(nst::ConfigKey::ACTIVE, true);
        nst->SetConfig(nst::ConfigKey::TRANSPORT_PACKET_SIZE, 10240ULL); // 10Kb max packet size
        nst->SetConfig(nst::ConfigKey::TELEMETRY_INTERVAL_MS, 50ULL);
        nst->SetConfig(nst::ConfigKey::TELEMETRY_AUTO_SEND, true);
        nst::Device *device = nst->AddDevice(DEVICE_IANA_ID, DEVICE_SCHEMA_ID, DEVICE_ID);

        // register sensors in the manifest so subscribers know what sensors exist (sensor_id must match AcquireReading IDs)
        nst::SensorInfo power_sensor;
        power_sensor.sensor_id = POWER_SENSOR_ID;
        power_sensor.unit = nst::PLDMSensorUnits::Watts;
        power_sensor.device_detail = nst::DeviceDetail{ "Node", "", "", "PowerSensor", "", "", "" };
        device->AddSensor(std::move(power_sensor));

        nst::SensorInfo temp_sensor;
        temp_sensor.sensor_id = TEMP_SENSOR_ID;
        temp_sensor.unit = nst::PLDMSensorUnits::DegreesC;
        temp_sensor.device_detail = nst::DeviceDetail{ "Node", "", "", "TempSensor", "", "", "" };
        device->AddSensor(std::move(temp_sensor));

        // send manifest now so subscribers receive it before telemetry
        nst->DispatchManifest();

        // a sensor that shows up later: send just its manifest entry instead of the whole manifest
        nst::SensorInfo fan_sensor;
        fan_sensor.sensor_id = FAN_SENSOR_ID;
        fan_sensor.unit = nst::PLDMSensorUnits::RPM;
        fan_sensor.device_detail = nst::DeviceDetail{ "Node", "", "", "FanSensor", "", "", "" };
        device->AddSensor(std::move(fan_sensor));
        device->DispatchSensorManifest(&FAN_SENSOR_ID, 1);

        // optionally stream manifest every 5 seconds (default interval)
        nst->SetConfig(nst::ConfigKey::MANIFEST_INTERVAL_MS, 5000ULL);
        nst->SetConfig(nst::ConfigKey::MANIFEST_AUTO_SEND, true);

        // acquire a reading for the sensor, this will create a new reading as it doesn't exist
        nst::Reading *power_reading = device->AcquireReading(POWER_SENSOR_ID, nst::Nst::Precision::FLOAT64);

        // verify release functionality
        device->ReleaseReading(power_reading);

        // reading with the same parameters will be created again as it doesn't exist
        power_reading = device->AcquireReading(POWER_SENSOR_ID, nst::Nst::Precision::FLOAT64);

        // acquire the same reading again, this will return the existing reading
        power_reading = device->AcquireReading(POWER_SENSOR_ID, nst::Nst::Precision::FLOAT64);

        nst::Reading *temperature_reading = device->AcquireReading(TEMP_SENSOR_ID, nst::Nst::Precision::INT16);

        // a UINT16 reading demonstrates one of the precision types added in Schema 1.3
        nst::Reading *fan_reading = device->AcquireReading(FAN_SENSOR_ID, nst::Nst::Precision::UINT16);

        // a snapshot captures point-in-time values, dispatched alongside the readings
        nst::Snapshot *snapshot = device->AcquireSnapshot();

        // send 10 values
        for(uint32_t i = 0; i < 10; ++i)
        {
            // 2 values per 100ms
            power_reading->AddValue(100.0 + i * 10);
            power_reading->AddValue(100.0 + i * 10 + 5);

            temperature_reading->AddValue((int16_t)(30 + i * 2));

            fan_reading->AddValue((uint16_t)(2000 + i * 50));

            // capture a point-in-time snapshot value for the fan sensor
            snapshot->AddValue(FAN_SENSOR_ID, (uint16_t)(2000 + i * 50));

            // the worker sends this batch 50 ms after its first value
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
        }

        device->ReleaseSnapshot(snapshot);
        device->ReleaseReading(fan_reading);

        // release the power reading
        device->ReleaseReading(power_reading);

        // send only window readings without instance readings
        nst::WindowReading window_reading1;
        window_reading1.nsamples = 2;
        window_reading1.min = 30.0;
        window_reading1.max = 60.0;
        window_reading1.average = 45.0;
        window_reading1.start_ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch()).count();
        window_reading1.end_ms = window_reading1.start_ms + 100;
        temperature_reading->AddWindowReading(window_reading1);

        nst::WindowReading window_reading2;
        window_reading2.nsamples = 2;
        window_reading2.min = 35.0;
        window_reading2.max = 50.0;
        window_reading2.average = 42.5;
        window_reading2.start_ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch()).count();
        window_reading2.end_ms = window_reading2.start_ms + 100;
        temperature_reading->AddWindowReading(window_reading2);

        // send the data to the server
        nst->Dispatch();

        // release the temperature reading
        device->ReleaseReading(temperature_reading);

        // add example raw payloads
        const uint32_t TEST_IANA_ID = 12345;
        const uint32_t TEST_A_PAYLOAD_TYPE_ID = 2;
        const uint32_t TEST_B_PAYLOAD_TYPE_ID = 3;

        std::string test_a_payload_data(1024, 'A');
        auto test_a_payload_data_ptr = std::make_unique<uint8_t[]>(test_a_payload_data.size());
        memcpy(test_a_payload_data_ptr.get(), test_a_payload_data.c_str(), test_a_payload_data.size());

        std::string test_b_payload_data(2048, 'B');
        auto test_b_payload_data_ptr = std::make_unique<uint8_t[]>(test_b_payload_data.size());
        memcpy(test_b_payload_data_ptr.get(), test_b_payload_data.c_str(), test_b_payload_data.size());

        nst->AddRawPayload(TEST_IANA_ID, TEST_B_PAYLOAD_TYPE_ID, test_b_payload_data_ptr.get(), test_b_payload_data.size());
        nst->AddRawPayload(TEST_IANA_ID, TEST_A_PAYLOAD_TYPE_ID, test_a_payload_data_ptr.get(), test_a_payload_data.size());

        nst->Dispatch();
    }
    catch(const std::exception &e)
    {
        std::cerr << fmt::format("error: {}", e.what()) << std::endl;
        return 1;
    }
    catch(...)
    {
        std::cerr << "error: unhandled exception" << std::endl;
        return 2;
    }

    return 0;
}
