// SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <stdexcept>
#include <string>
#include "nst_api.h"

extern "C" int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
    if(size < sizeof(uint32_t) * 2 + sizeof(uint16_t) + 1)
        return 0;

    size_t offset = 0;

    uint32_t iana_id;
    memcpy(&iana_id, data + offset, sizeof(iana_id));
    offset += sizeof(iana_id);

    uint32_t payload_type_id;
    memcpy(&payload_type_id, data + offset, sizeof(payload_type_id));
    offset += sizeof(payload_type_id);

    uint16_t payload_size;
    memcpy(&payload_size, data + offset, sizeof(payload_size));
    offset += sizeof(payload_size);

    size_t remaining = size - offset;
    if(remaining == 0)
        return 0;

    uint16_t actual_size = payload_size;
    if(actual_size > remaining)
        actual_size = static_cast<uint16_t>(remaining);
    if(actual_size == 0)
        return 0;

    auto payload_data = std::make_unique<uint8_t[]>(actual_size);
    memcpy(payload_data.get(), data + offset, actual_size);

    auto nst = nst::Nst::Create();
    if(!nst)
        return 0;

    try
    {
        nst->SetConfig(nst::ConfigKey::ENDPOINT_URL, std::string("udp://127.0.0.1:19120"));
        nst->SetConfig(nst::ConfigKey::ACTIVE, true);
        nst->AddRawPayload(iana_id, payload_type_id, payload_data.get(), actual_size);
        nst->Dispatch();
    }
    catch(const std::exception &)
    {
    }

    return 0;
}
