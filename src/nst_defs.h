// SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include <cstdint>
#include <string_view>



namespace nst
{

constexpr std::string_view NST_CONTAINER_ID = "TEL";
constexpr uint8_t CONTAINER_VERSION = 1;

#pragma pack(push, 1)
/**
 * @brief Container header structure for nst protocol messages
 *
 * This structure defines the header that appears at the beginning of every
 * nst protocol message container. It has a protocol identifier "TEL"
 *
 * @note This structure is packed to ensure consistent binary layout across
 *       different platforms and compilers.
 */
struct ContainerHeader
{
    uint8_t identifier[3];     ///< Protocol identifier, "TEL"
    uint8_t container_version; ///< Protocol version
};
static_assert(sizeof(ContainerHeader) == 4, "unexpected size of ContainerHeader, must be 4 bytes");

constexpr uint32_t IANA_NVIDIA_ID = 5703;
constexpr uint32_t IANA_OCP_ID = 42623;
constexpr uint32_t PAYLOAD_TYPE_TIMESERIES_V1 = 1;
constexpr uint32_t PAYLOAD_TYPE_SENSOR_MANIFEST_V1 = 2;
constexpr uint32_t PAYLOAD_TYPE_AGGREGATE_TIMESERIES_V1 = 3;
// Actuation and query control channel payloads (IANA_NVIDIA_ID), spec Section 19
constexpr uint32_t PAYLOAD_TYPE_ACTUATION_ANNOUNCEMENT_V1 = 2001;
constexpr uint32_t PAYLOAD_TYPE_ACTUATION_REQUEST_V1 = 2002;
constexpr uint32_t PAYLOAD_TYPE_ACTUATION_RESPONSE_V1 = 2003;
constexpr uint32_t PAYLOAD_TYPE_QUERY_REQUEST_V1 = 2004;
constexpr uint32_t PAYLOAD_TYPE_QUERY_RESPONSE_V1 = 2005;

/**
 * @brief Payload header structure for individual payloads within NST containers
 *
 * This structure defines the header that precedes each payload within a NST
 * container. It provides identification, type information, and
 * size information for the payload that follows.
 *
 * @note This structure is packed to ensure consistent binary layout across
 *       different platforms and compilers.
 */
struct PayloadHeader
{
    uint32_t iana_id;         ///< IANA Enterprise Number identifying the payload source
    uint32_t payload_type_id; ///< ID that defines the payload type within the IANA ID
    uint16_t payload_size;    ///< Size in bytes of the payload following this header (must be > 0)
};
static_assert(sizeof(PayloadHeader) == 10, "unexpected size of PayloadHeader, must be 10 bytes");
#pragma pack(pop)

}
