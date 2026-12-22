// SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include <chrono>
#include <mutex>
#include <optional>
#include <vector>
#include "network_transport_quic.h"
#include "nst_api.h"
#include "private/nst.h"


// Test-only accessor for private transport state and the telemetry and manifest deadlines. NstP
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


    // Closes every connection so the peer is told, unlike the silent shutdown of Stop()
    static void CloseConnections(nst::NetworkTransportQUIC &transport)
    {
        std::vector<HQUIC> connections;
        {
            std::scoped_lock lock(transport._mutex);
            for(const auto &entry : transport._connections)
                connections.push_back(entry.first);
        }
        for(HQUIC connection : connections)
            transport._api->ConnectionShutdown(connection, QUIC_CONNECTION_SHUTDOWN_FLAG_NONE, 0);
    }

    // Times the transport woke its waiting threads: the connect thread, Join() and ReplaceTls()
    static uint64_t WaiterWakeups(const nst::NetworkTransportQUIC &transport)
    {
        return transport._wakeups.load();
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
