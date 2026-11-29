// SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES. All rights reserved.
// SPDX-License-Identifier: Apache-2.0
#pragma once

// Outputs layer: the daemon's place on the bus. It owns the bus name and the view the host fills from the runner;
// the one interface on the object is the participant façade (participant_iface.hpp), which reads that view. No
// gateway-specific interface exists on the bus: the runner's own state names and reasons go to the journal and to
// the systemd STATUS line. This file never includes the runner or the library.

#include <atomic>
#include <functional>
#include <string>
#include <systemd/sd-bus.h>
#include "runner/desired_state.hpp"

namespace nst::openbmc
{
/** The runner's state name, for the journal and the systemd STATUS line (not a D-Bus value). */
const char *state_name(State state);

/** Where the daemon lives on the bus. Both are configuration keys. */
struct DbusEndpoint
{
    std::string busname;
    std::string path;
};

/**
 * What the host knows about the runner, copied from its snapshot. The participant façade derives its properties
 * from this view (ParticipantView::update); the view itself owns no logic.
 */
struct GatewayView
{
    State state = State::Starting; // until the first settings reply has been applied
    std::string last_error = "settings not read yet";
    bool egress_connected = false;
    Desired applied; // ingress/egress facts come from here
};

/**
 * Owns the daemon's bus name. The vtables on the object are registered by their own publishers before the name is
 * requested, so everything is in place when the name arrives; this class requests the name and reports the answer.
 */
class BusName
{
public:
    BusName(sd_bus *bus, DbusEndpoint endpoint);
    ~BusName();
    BusName(const BusName &) = delete;
    BusName &operator=(const BusName &) = delete;

    /**
     * Ask the bus for the name without waiting. The bus answers on the event loop: on_acquired runs when the name is
     * owned, on_failed(reason) when the bus refuses it. Returns false with error only when the request cannot be set
     * up locally.
     */
    bool request(std::string &error, std::function<void()> on_acquired = {}, std::function<void(const std::string &)> on_failed = {});
    /** True once the bus has granted the name. */
    bool name_acquired() const
    {
        return _name_acquired;
    }

    const DbusEndpoint &endpoint() const
    {
        return _endpoint;
    }

private:
    sd_bus *_bus;
    DbusEndpoint _endpoint;
    sd_bus_slot *_name_call = nullptr;        // the RequestName in flight, if any
    std::atomic<bool> _name_acquired = false; // set from the bus callback, read by the host (and tests on another thread)
    std::function<void()> _on_acquired;
    std::function<void(const std::string &)> _on_failed;
    static int on_name_reply(sd_bus_message *m, void *userdata, sd_bus_error *ret_error);
};
}
