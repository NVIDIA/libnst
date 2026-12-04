// SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include <cstddef>
#include <cstdint>
#include <map>
#include <utility>
#include "nst_defs.h"
#include "private/actuation_protocol.h"

extern "C" int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
    static const auto state = []
    {
        const auto apply = [](const nst::DeviceLocator &device, float) { return device.index == 0 ? nst::ActuationStatus::OK : nst::ActuationStatus::FAILED; };
        const auto read = [](const nst::DeviceLocator &device, float &watts)
        {
            watts = static_cast<float>(device.index);
            return device.index == 0 ? nst::ActuationStatus::OK : nst::ActuationStatus::FAILED;
        };
        std::map<nst::DeviceURN, nst::DeviceKnobs> devices;
        devices[nst::DeviceURN{ 32473, 1, 1 }][nst::KnobType::CPU_POWER] = nst::PowerKnobs{ { nst::DeviceLocator{ {}, 0 } }, apply, read };
        devices[nst::DeviceURN{
            32473, 1, 2
        }][nst::KnobType::GPU_POWER] = nst::PowerKnobs{ { nst::DeviceLocator{ {}, 0 }, nst::DeviceLocator{ {}, 1 } }, apply, nullptr };
        return nst::make_actuation_state(std::move(devices));
    }();

    // The transports deliver payload bodies; fuzz the body of an ActuationRequest and of a QueryRequest payload.
    nst::handle_actuation_payload(*state, nst::IANA_NVIDIA_ID, nst::PAYLOAD_TYPE_ACTUATION_REQUEST_V1, data, size);
    nst::handle_query_payload(*state, nst::IANA_NVIDIA_ID, nst::PAYLOAD_TYPE_QUERY_REQUEST_V1, data, size);
    return 0;
}
