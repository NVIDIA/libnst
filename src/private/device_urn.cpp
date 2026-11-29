// SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include "device_urn.h"
#include "throw_error.h"

namespace nst
{

DeviceURN make_device_urn(uint32_t iana_id, uint32_t schema_id, uint64_t device_id)
{
    if(schema_id & 0xF0000000U)
        throw_error("schema_id exceeds 28 bits");
    if(device_id & 0xC000000000000000ULL)
        throw_error("device_id exceeds 62 bits");

    return DeviceURN{ iana_id, ((schema_id >> 12U) << 16U) | 0x00008000U | (schema_id & 0x00000FFFU), 0x8000000000000000ULL | device_id };
}

} // namespace nst
