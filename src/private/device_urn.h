// SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include <cstdint>
#include <tuple>

namespace nst
{

struct DeviceURN
{
    uint32_t iana_id;
    uint32_t schema_id;
    uint64_t device_id;

    friend bool operator==(const DeviceURN &lhs, const DeviceURN &rhs)
    {
        return lhs.iana_id == rhs.iana_id && lhs.schema_id == rhs.schema_id && lhs.device_id == rhs.device_id;
    }

    friend bool operator<(const DeviceURN &lhs, const DeviceURN &rhs)
    {
        return std::tie(lhs.iana_id, lhs.schema_id, lhs.device_id) < std::tie(rhs.iana_id, rhs.schema_id, rhs.device_id);
    }
};

DeviceURN make_device_urn(uint32_t iana_id, uint32_t schema_id, uint64_t device_id);

} // namespace nst
