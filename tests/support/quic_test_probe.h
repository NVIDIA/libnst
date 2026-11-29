// SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include <chrono>
#include <mutex>
#include <optional>
#include "network_transport_quic.h"
#include "nst_api.h"
#include "private/nst.h"


// Test-only accessor for the private telemetry and manifest deadlines. NstP
// befriends this class so QUIC tests can confirm an in-place credential reload
// preserves the scheduled deadlines.
class QuicTestProbe
{
public:
    static bool TrustedChain(nst::NetworkTransportQUIC &transport, QUIC_BUFFER &chain)
    {
        HQUIC connection = nullptr;
        {
            std::scoped_lock lock(transport._mutex);
            if(transport._connections.empty())
                return false;
            connection = transport._connections.begin()->first;
        }
        return transport.TrustedChain(connection, &chain);
    }


    static std::optional<std::chrono::steady_clock::time_point> TelemetryDeadline(nst::Nst *nst)
    {
        auto *p = static_cast<nst::NstP *>(nst);
        std::scoped_lock lock(p->_state_mutex);
        return p->_telemetry_deadline;
    }


    static std::optional<std::chrono::steady_clock::time_point> ManifestDeadline(nst::Nst *nst)
    {
        auto *p = static_cast<nst::NstP *>(nst);
        std::scoped_lock lock(p->_state_mutex);
        return p->_manifest_deadline;
    }
};
