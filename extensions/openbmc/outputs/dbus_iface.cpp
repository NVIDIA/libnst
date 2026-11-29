// SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES. All rights reserved.
// SPDX-License-Identifier: Apache-2.0
#include "outputs/dbus_iface.hpp"
#include <cstring>
#include <systemd/sd-bus.h>
#include "outputs/log.hpp"

namespace nst::openbmc
{
const char *state_name(State state)
{
    switch(state)
    {
    case State::Stopped:
        return "Stopped";
    case State::Starting:
        return "Starting";
    case State::Ready:
        return "Ready";
    case State::Degraded:
        return "Degraded";
    }
    return "Degraded";
}


BusName::BusName(sd_bus *bus, DbusEndpoint endpoint)
    : _bus(bus)
    , _endpoint(std::move(endpoint))
{
}


BusName::~BusName()
{
    if(_name_call)
        sd_bus_slot_unref(_name_call);
}


bool BusName::request(std::string &error, std::function<void()> on_acquired, std::function<void(const std::string &)> on_failed)
{
    _on_acquired = std::move(on_acquired);
    _on_failed = std::move(on_failed);
    // The name request is a method call to the bus driver; its reply comes
    // back through the event loop like any other, so nothing here waits.
    const int r = sd_bus_request_name_async(_bus, &_name_call, _endpoint.busname.c_str(), 0, &BusName::on_name_reply, this);
    if(r < 0)
    {
        error = std::string("request_name ") + _endpoint.busname + ": " + std::strerror(-r);
        return false;
    }
    return true;
}


// RequestName reply: 1 = primary owner, 4 = already the owner; 2 (queued) and
// 3 (another owner) mean the name is not ours, and with no replacement flags
// the daemon cannot serve the contract under it.
int BusName::on_name_reply(sd_bus_message *m, void *userdata, sd_bus_error *) // NOSONAR cpp:S5008: required sd_bus_message_handler_t C callback signature
{
    auto &self = *static_cast<BusName *>(userdata);
    sd_bus_slot_unref(self._name_call);
    self._name_call = nullptr;
    std::string reason;
    if(const sd_bus_error *e = sd_bus_message_get_error(m))
    {
        const char *fallback = e->name ? e->name : "error reply";
        reason = std::string("request_name ") + self._endpoint.busname + ": " + (e->message ? e->message : fallback);
    }
    else
    {
        uint32_t result = 0;
        const int r = sd_bus_message_read_basic(m, 'u', &result);
        if(r < 0)
            reason = std::string("request_name ") + self._endpoint.busname + ": unreadable reply: " + std::strerror(-r);
        else if(result != 1 && result != 4)
            reason = "request_name " + self._endpoint.busname + ": the name is owned by another connection (result " + std::to_string(result) + ")";
    }
    if(!reason.empty())
    {
        if(self._on_failed)
            self._on_failed(reason);
        else
            log(LogLevel::Error, reason);
        return 0;
    }
    self._name_acquired = true;
    log(LogLevel::Info, "bus name " + self._endpoint.busname + " acquired, object " + self._endpoint.path);
    if(self._on_acquired)
        self._on_acquired();
    return 0;
}
}
