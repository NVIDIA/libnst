// SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include <cstddef>
#include <cstdint>
#include <exception>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include "nst_defs.h"
#include "runtime.h"
#include "uri.h"

namespace nst::gateway
{

using OutputDebugCallback = std::function<void(const std::string &)>;
using OutputFailureCallback = std::function<void(std::exception_ptr)>;
/// An actuation or query request the peer sent on the QUIC stream; data is aligned, mutable, and valid during the call
using OutputRequestCallback = std::function<void(uint32_t payload_type_id, uint8_t *data, uint16_t size)>;
/// Reports a new upstream generation and whether it has a ready peer.
using OutputReadyCallback = std::function<void(uint64_t generation, bool ready)>;

class Output
{
public:
    enum class SendResult
    {
        SENT,
        TOO_LARGE,
        FAILED,
    };

    /// One payload of a batch; data is valid during the SendBatch call
    struct Payload
    {
        uint32_t iana_id = 0;
        uint32_t payload_type_id = 0;
        const uint8_t *data = nullptr;
        uint16_t size = 0;
    };

    virtual ~Output() = default;

    virtual void Start() = 0;
    /// Sends one payload; the output's transport adds the container framing and counts the dispatch
    virtual SendResult Send(uint32_t iana_id, uint32_t payload_type_id, const uint8_t *data, uint16_t size, const std::string &input_description,
        std::optional<uint64_t> upstream_generation = std::nullopt) = 0;
    /// Sends the payloads of one received container in their order and returns how many were sent. They leave
    /// as Send would send them one by one; an output whose wire format has no container boundaries may hand
    /// them to its transport in one dispatch, which then sends all of them or none.
    virtual size_t SendBatch(const Payload *payloads, size_t count, const std::string &input_description)
    {
        size_t sent = 0;
        for(size_t index = 0; index < count; ++index)
            sent += Send(payloads[index].iana_id, payloads[index].payload_type_id, payloads[index].data, payloads[index].size, input_description) == SendResult::SENT ? 1 : 0;
        return sent;
    }
    /// Largest payload one Send carries; 0 while the output is unavailable
    virtual size_t MaxPayloadSize() = 0;
    virtual void Stop() noexcept = 0;
    virtual void Wait() = 0;

#ifdef NST_ENABLE_STATISTICS
    // Bind before starting workers; the owner must outlive this output.
    virtual void SetStatistics(Statistics &statistics)
    {
        _statistics = &statistics;
    }

protected:
    /// Counts a send refused before it reached the transport, which counts its own dispatches
    void RecordRejected(uint16_t size)
    {
        if(_statistics != nullptr)
            _statistics->RecordSend(false, sizeof(ContainerHeader) + sizeof(PayloadHeader) + size);
    }

    /// Counts the payloads of one dispatch beyond the first, which the transport counted, as the
    /// containers they would have been when sent one by one
    void RecordBatched(bool accepted, size_t further_payloads)
    {
        if(_statistics == nullptr || further_payloads == 0)
            return;
        if(accepted)
        {
            _statistics->Add(NST_STATISTICS_PACKETS_SENT, further_payloads);
            _statistics->Add(NST_STATISTICS_BYTES_SENT, further_payloads * sizeof(ContainerHeader));
        }
        else
            _statistics->Add(NST_STATISTICS_SEND_FAILURES, further_payloads);
    }

private:
    Statistics *_statistics = nullptr;
#endif
};

// Only a QUIC output reports readiness (stream and datagram mode), and only a QUIC stream output receives requests.
std::unique_ptr<Output> create_output(const OutputConfig &config, OutputDebugCallback debug, OutputFailureCallback failure, OutputRequestCallback request = {}, OutputReadyCallback ready = {});
#ifndef NST_DISABLE_QUIC
/// Applies a quic:// URI to the output: role, endpoint, and the mode and TLS keys it names. Settings the URI
/// omits keep their values. @throws when the URI is malformed or the resulting cert and key are unpaired
void apply_quic_output_uri(OutputConfig &config, const network::Uri &uri);
std::unique_ptr<Output> create_quic_output(const OutputConfig &config, OutputDebugCallback debug, OutputFailureCallback failure, OutputRequestCallback request = {}, OutputReadyCallback ready = {});
#endif

}
