// SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include "nst_defs.h"

namespace nst
{

/**
 * @brief Splits one direction of a nst byte stream into payload records
 * @details The stream is a container header followed by payload records, with no other framing,
 *          as on TCP and QUIC streams. A sender may repeat the container header between records;
 *          four bytes at a record boundary that begin with the container identifier are a header,
 *          since payloads never use such IANA ids (see NetworkTransport::ReservedIanaId). Bytes may arrive in
 *          arbitrary chunks. Each body is delivered from aligned storage that the callback may
 *          modify. It is valid only during that callback; callers must copy any data they retain.
 */
class StreamRecordParser
{
public:
    /**
     * @brief Consumes received bytes, calling on_start() once the first container header is complete
     *        and on_record(iana_id, payload_type_id, uint8_t *data, uint16_t size) for every completed record
     * @return nullptr, or why the stream is malformed and must be closed; the error repeats until Reset()
     */
    template<typename OnStart, typename OnRecord>
    const char *Append(const uint8_t *data, size_t size, const OnStart &on_start, const OnRecord &on_record)
    {
        while(size > 0 && _error == nullptr)
        {
            if(_recordFilled < _record.size())
            {
                // The first four bytes of a record tell a container header from a payload IANA id
                const size_t target = _recordFilled < sizeof(ContainerHeader) ? sizeof(ContainerHeader) : _record.size();
                const size_t count = Fill(_record.data(), target, _recordFilled, data, size);
                data += count;
                size -= count;
                if(_recordFilled < target)
                    continue;
                if(target == sizeof(ContainerHeader))
                {
                    if(std::memcmp(_record.data(), NST_CONTAINER_ID.data(), NST_CONTAINER_ID.size()) == 0)
                        StartContainer(on_start);
                    else if(!_started)
                        _error = "peer did not send a NST container header";
                    continue;
                }
                std::memcpy(&_payload, _record.data(), sizeof(_payload));
                if(_payload.payload_size == 0)
                {
                    _error = "peer sent an empty payload";
                    break;
                }
                _bodyFilled = 0;
            }
            const size_t count = Fill(_body.data(), _payload.payload_size, _bodyFilled, data, size);
            data += count;
            size -= count;
            if(_bodyFilled < _payload.payload_size)
                continue;
            _recordFilled = 0;
            on_record(_payload.iana_id, _payload.payload_type_id, _body.data(), _payload.payload_size);
        }
        return _error;
    }

    /// Checks the peer's direction where it ended: nullptr when it closed between records after a container header.
    const char *Finish() const
    {
        if(_error != nullptr)
            return _error;
        if(!_started)
            return "peer closed before sending a NST container header";
        if(_recordFilled != 0)
            return "peer closed with an incomplete payload";
        return nullptr;
    }

    /// Starts over for a new stream, which begins with its container header.
    void Reset()
    {
        _started = false;
        _recordFilled = 0;
        _error = nullptr;
    }

private:
    template<typename OnStart>
    void StartContainer(const OnStart &on_start)
    {
        if(_record[NST_CONTAINER_ID.size()] != CONTAINER_VERSION)
        {
            _error = _started ? "peer sent an unsupported NST container version" : "peer did not send a NST container header";
            return;
        }
        _recordFilled = 0;
        if(_started)
            return;
        _started = true;
        on_start();
    }

    static size_t Fill(uint8_t *target, size_t target_size, size_t &filled, const uint8_t *data, size_t size)
    {
        const size_t count = std::min(size, target_size - filled);
        std::memcpy(target + filled, data, count);
        filled += count;
        return count;
    }

    std::array<uint8_t, sizeof(PayloadHeader)> _record{}; ///< the current record's header, or a container header
    PayloadHeader _payload{};
    alignas(alignof(uint64_t)) std::array<uint8_t, std::numeric_limits<uint16_t>::max()> _body{};
    bool _started = false; ///< the first container header arrived
    size_t _recordFilled = 0;
    size_t _bodyFilled = 0;
    const char *_error = nullptr;
};

}
