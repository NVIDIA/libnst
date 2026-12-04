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

    // The little-endian wire bytes form a UUIDv8: version 1000b lands in byte 6 and variant 10b in byte 8
    return DeviceURN{ iana_id, ((schema_id >> 20U) << 24U) | 0x00800000U | (schema_id & 0x000FFFFFU), ((device_id >> 6U) << 8U) | 0x80U | (device_id & 0x3FU) };
}

} // namespace nst
