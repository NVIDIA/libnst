// SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include <charconv>
#include <cstdint>
#include <cstdio>
#include <exception>
#include <fmt/format.h>
#include <fmt/ranges.h>
#include <map>
#include <mutex>
#include <string>
#include <string_view>
#include "nst_api.h"

// Stands in for the platform's power limits: every knob starts at a default and keeps the last limit set.
class PowerLimits
{
public:
    PowerLimits(std::string_view kind, float initial_watts)
        : _kind(kind)
        , _initialWatts(initial_watts)
    {
    }

    nst::ActuationStatus Apply(const nst::DeviceLocator &device, float watts)
    {
        if(watts <= 0.0F)
        {
            fmt::print("rejected {} {} power limit of {:.1f} W\n", _kind, name_of(device), watts);
            return nst::ActuationStatus::INVALID_VALUE;
        }
        fmt::print("set {} {} power limit to {:.1f} W\n", _kind, name_of(device), watts);
        std::scoped_lock lock(_mutex);
        _watts[device] = watts;
        return nst::ActuationStatus::OK;
    }

    nst::ActuationStatus Read(const nst::DeviceLocator &device, float &watts)
    {
        {
            std::scoped_lock lock(_mutex);
            const auto found = _watts.find(device);
            watts = found == _watts.end() ? _initialWatts : found->second;
        }
        fmt::print("read {} {} power limit of {:.1f} W\n", _kind, name_of(device), watts);
        return nst::ActuationStatus::OK;
    }

private:
    static std::string name_of(const nst::DeviceLocator &device)
    {
        return fmt::format("{:02x}:{}", fmt::join(device.uuid, ""), device.index);
    }

    const std::string_view _kind;
    const float _initialWatts;
    std::mutex _mutex; ///< callbacks run on the actuation I/O thread
    std::map<nst::DeviceLocator, float> _watts;
};


static nst::DeviceLocator make_locator(uint8_t fill, uint32_t index)
{
    nst::DeviceLocator device{ {}, index };
    device.uuid.fill(fill);
    return device;
}


int main(int argc, char *argv[])
{
    // A distinct device id gives each demo its own device URNs, so several can share one gateway
    uint64_t device_id = 1;
    const std::string_view id_text = argc == 3 ? argv[2] : "1";
    const auto [end, parse_error] = std::from_chars(id_text.data(), id_text.data() + id_text.size(), device_id);
    if((argc != 2 && argc != 3) || parse_error != std::errc() || end != id_text.data() + id_text.size())
    {
        fmt::print(stderr, "usage: {} <tcp-endpoint-url> [device-id]\n  e.g. {} tcp://127.0.0.1:9100\n", argv[0], argv[0]);
        return 1;
    }
    const std::string endpoint_url = argv[1];

    try
    {
        // Declared before nst, so they outlive the callbacks it runs
        PowerLimits cpu_limits("CPU", 300.0F);
        PowerLimits gpu_limits("GPU", 700.0F);
        auto nst = nst::Nst::Create();
        // PEN 32473 is reserved for examples
        nst::Device *cpu = nst->AddDevice(32473, 1, device_id);
        nst::Device *gpus = nst->AddDevice(32473, 2, device_id);
        // Each knob can be set and read back
        cpu->SetPowerKnobs(
            nst::KnobType::CPU_POWER, { make_locator(0xC0, 0) }, [&cpu_limits](const auto &device, float watts) { return cpu_limits.Apply(device, watts); },
            [&cpu_limits](const auto &device, float &watts) { return cpu_limits.Read(device, watts); });
        gpus->SetPowerKnobs(
            nst::KnobType::GPU_POWER, { make_locator(0xA0, 0), make_locator(0xA0, 1) }, [&gpu_limits](const auto &device, float watts) { return gpu_limits.Apply(device, watts); },
            [&gpu_limits](const auto &device, float &watts) { return gpu_limits.Read(device, watts); });
        nst->SetConfig(nst::ConfigKey::ACTUATION_ENDPOINT_URL, endpoint_url);
        fmt::print("announcing a CPU and a GPU device to {}; press Enter to stop\n", endpoint_url);

        // libnst actuates on its own thread; returning destroys nst, which disconnects cleanly.
        std::getchar();
    }
    catch(const std::exception &error)
    {
        fmt::print(stderr, "error: {}\n", error.what());
        return 1;
    }
    return 0;
}
