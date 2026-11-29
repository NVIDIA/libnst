// SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include <cstddef>
#include <cstdint>
#include <limits>
#include <map>
#include <memory>
#include <optional>
#include <vector>
#include "device_urn.h"
#include "nst_api.h"

namespace nst
{

/// Largest actuation payload body; the payload header size field is 16 bits
constexpr size_t ACTUATION_MAX_PAYLOAD_SIZE = std::numeric_limits<uint16_t>::max();

/**
 * @brief Power knobs registered for one KnobType on one device
 */
struct PowerKnobs
{
    std::vector<DeviceLocator> devices; ///< sorted and unique
    PowerKnobCallback callback;
};

/// Knobs registered on one device, by type
using DeviceKnobs = std::map<KnobType, PowerKnobs>;

/**
 * @brief Immutable actuation configuration shared with the transport I/O thread
 */
struct ActuationState
{
    std::map<DeviceURN, DeviceKnobs> devices;
    std::vector<uint8_t> announcement; ///< ActuationAnnouncement payload body
};

/**
 * @brief Build a state and its announcement payload
 * @throws std::runtime_error when the announcement does not fit in one payload
 */
std::shared_ptr<const ActuationState> make_actuation_state(std::map<DeviceURN, DeviceKnobs> devices);

/// Owns an aligned, verified request so execution can be interrupted between knobs.
class ActuationRequest
{
public:
    static std::optional<ActuationRequest> Parse(uint32_t iana_id, uint32_t payload_type_id, const uint8_t *data, size_t size);
    uint64_t RequestID() const;
    size_t KnobCount() const;
    ActuationStatus ApplyKnob(const ActuationState &state, size_t index) const;

private:
    ActuationRequest() = default;
    std::vector<uint8_t> _payload;
};

/// Encodes one result per knob; drops responses exceeding the payload limit.
std::optional<std::vector<uint8_t>> encode_actuation_response(uint64_t request_id, const std::vector<uint8_t> &knob_statuses);

/**
 * @brief Apply one received ActuationRequest payload
 * @details Invokes the registered callbacks on the calling thread.
 * @return The ActuationResponse payload body; nothing for other payload types, payloads that fail
 *         verification, or a response that does not fit in one payload
 */
std::optional<std::vector<uint8_t>> handle_actuation_payload(const ActuationState &state, uint32_t iana_id, uint32_t payload_type_id, const uint8_t *data, size_t size);

}
