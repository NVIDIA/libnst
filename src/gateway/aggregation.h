// SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <flatbuffers/flatbuffers.h>
#include <limits>
#include "nst_defs.h"
#include "v1/nst_generated.h"

namespace nst::gateway
{

struct AggregationResult
{
    // The payload to forward: the original, or the assembled aggregate. NULL data means drop.
    uint32_t iana_id = 0;
    uint32_t payload_type_id = 0;
    const uint8_t *data = nullptr;
    uint16_t size = 0;
    const char *reason = nullptr;
};

// Wraps one telemetry payload in an aggregate carrying the system identity and passes other
// payloads through. One worker owns this storage; returned bytes last until the next call.
class Aggregator
{
public:
    explicit Aggregator(std::array<uint8_t, 16> uuid, flatbuffers::Allocator *allocator = nullptr);
    AggregationResult Aggregate(uint32_t iana_id, uint32_t payload_type_id, const uint8_t *data, uint16_t size);

private:
    static constexpr size_t MAXIMUM_INPUT_SIZE = std::numeric_limits<uint16_t>::max();
    static constexpr size_t STORAGE_SIZE = 256U * 1024U;

    const std::array<uint8_t, 16> _uuid;
    flatbuffers::FlatBufferBuilder _builder;
    alignas(uint64_t) std::array<uint8_t, MAXIMUM_INPUT_SIZE> _scratch{};
};

}
