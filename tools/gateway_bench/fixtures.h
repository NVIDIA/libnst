// SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include <cstddef>
#include <cstdint>
#include <vector>

namespace nst::bench
{
inline constexpr uint64_t METADATA_MAGIC = 0x54454c5042454e43ULL;
struct Metadata
{
    uint64_t magic = METADATA_MAGIC;
    uint32_t phase = 0;
    uint32_t source = 0;
    uint64_t sequence = 0;
    uint64_t sent_ns = 0;
};
static_assert(sizeof(Metadata) == 32);

struct Fixture
{
    std::vector<uint8_t> data;
    size_t metadata_offset = 0;
    std::vector<size_t> value_offsets;
};

uint64_t monotonic_ns();
/// The packed DeviceURN device_id of a source, with the UUIDv8 variant at bits 7..6
uint64_t source_device_id(uint32_t source);
Fixture make_fixture(size_t sensors, uint32_t source);
void update_fixture(Fixture &fixture, const Metadata &metadata);
bool read_metadata(const uint8_t *data, size_t size, Metadata &metadata);
std::vector<uint8_t> expected_output(const Fixture &fixture, bool aggregate);
bool verify_output(size_t sensors, const uint8_t *data, size_t size, bool aggregate);
}
