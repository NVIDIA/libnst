// SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include <charconv>
#include <cstdint>
#include <cstdio>
#include <exception>
#include <fmt/format.h>
#include <fmt/ranges.h>
#include <string>
#include <string_view>
#include "nst_api.h"

// Stands in for the platform call that applies a power limit.
static nst::ActuationStatus apply_power_limit(std::string_view kind, const nst::DeviceLocator &device, float watts)
{
    const std::string knob = fmt::format("{:02x}:{}", fmt::join(device.uuid, ""), device.index);
    if(watts <= 0.0F)
    {
        fmt::print("rejected {} {} power limit of {:.1f} W\n", kind, knob, watts);
        return nst::ActuationStatus::INVALID_VALUE;
    }
    fmt::print("set {} {} power limit to {:.1f} W\n", kind, knob, watts);
    return nst::ActuationStatus::OK;
}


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
        auto nst = nst::Nst::Create();
        // PEN 32473 is reserved for examples
        nst::Device *cpu = nst->AddDevice(32473, 1, device_id);
        nst::Device *gpus = nst->AddDevice(32473, 2, device_id);
        cpu->SetPowerKnobs(nst::KnobType::CPU_POWER, { make_locator(0xC0, 0) }, [](const auto &device, float watts) { return apply_power_limit("CPU", device, watts); });
        gpus->SetPowerKnobs(nst::KnobType::GPU_POWER, { make_locator(0xA0, 0), make_locator(0xA0, 1) }, [](const auto &device, float watts) { return apply_power_limit("GPU", device, watts); });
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
