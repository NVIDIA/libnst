// SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include <cstdint>
#include <memory>
#include <utility>
#include "throw_error.h"

namespace nst
{

struct RawPayload
{
    explicit RawPayload(uint32_t iana_id, uint32_t payload_type_id, std::unique_ptr<uint8_t[]> data, uint16_t size)
        : _iana_id(iana_id)
        , _payload_type_id(payload_type_id)
        , _data(std::move(data))
        , _size(size)
    {
        if(size == 0 || _data == nullptr)
            throw_error("cannot add empty raw payload");
    }
    // enable move semantics
    RawPayload(RawPayload &&) = default;
    RawPayload &operator=(RawPayload &&) = default;

    // disable copy semantics
    RawPayload(const RawPayload &) = delete;
    RawPayload &operator=(const RawPayload &) = delete;

    uint32_t _iana_id;
    uint32_t _payload_type_id;
    std::unique_ptr<uint8_t[]> _data;
    uint16_t _size;
};

} // namespace nst
