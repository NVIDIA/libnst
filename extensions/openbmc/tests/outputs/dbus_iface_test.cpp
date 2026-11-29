// SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES. All rights reserved.
// SPDX-License-Identifier: Apache-2.0
// Outputs layer: the daemon's bus name and the runner state names for the journal. The daemon publishes no
// gateway-specific interface; the one interface on the object is the participant façade (participant_iface_test.cpp).
// The name case needs a session bus (run under tests/with_session_bus.sh); it skips otherwise.
#include <atomic>
#include <catch2/catch_test_macros.hpp>
#include <chrono>
#include <cstdlib>
#include <future>
#include <string>
#include <systemd/sd-bus.h>
#include <thread>
#include "contract.hpp"
#include "outputs/dbus_iface.hpp"

using namespace nst::openbmc;

namespace nst::openbmc::test
{
// The name is requested on one connection, pumped by a thread; a second connection checks who owns it, because
// sd-bus will not deliver a call a connection makes to itself (ELOOP).
struct Server
{
    sd_bus *bus = nullptr;
    std::thread pump;
    std::atomic<bool> stop = false;
    int open_rc = 0;
    Server()
    {
        open_rc = sd_bus_open_user(&bus);
    }
    Server(const Server &) = delete;
    Server &operator=(const Server &) = delete;
    void run()
    {
        stop = false;
        pump = std::thread(
            [this]
            {
                while(!stop)
                {
                    const int r = sd_bus_process(bus, nullptr);
                    if(r < 0)
                        break;
                    if(r == 0)
                        sd_bus_wait(bus, 100000);
                }
            });
    }
    void stop_pump()
    {
        stop = true;
        if(pump.joinable())
            pump.join();
    }
    ~Server()
    {
        stop_pump();
        if(bus)
            sd_bus_flush_close_unref(bus);
    }
};

// Declared after the BusName in a test, so it is destroyed first and joins the pump before the name slot is
// unreferenced; sd-bus does not tolerate sd_bus_process() and sd_bus_slot_unref() on one connection from two threads.
struct PumpGuard
{
    Server &server;
    explicit PumpGuard(Server &s)
        : server(s)
    {
    }
    PumpGuard(const PumpGuard &) = delete;
    PumpGuard &operator=(const PumpGuard &) = delete;
    ~PumpGuard()
    {
        server.stop_pump();
    }
};

struct Client
{
    sd_bus *bus = nullptr;
    int open_rc = 0;
    Client()
    {
        open_rc = sd_bus_open_user(&bus);
    }
    Client(const Client &) = delete;
    Client &operator=(const Client &) = delete;
    ~Client()
    {
        if(bus)
            sd_bus_flush_close_unref(bus);
    }
};

// CTest provisions a private session bus through with_session_bus.sh; a connection
// failure there is a test failure. Only a standalone run without any session bus skips.
static void require_bus(const Server &srv, const Client &cli)
{
    if(const bool provisioned = std::getenv("DBUS_SESSION_BUS_ADDRESS") != nullptr; !provisioned && (!srv.bus || !cli.bus))
        SKIP("no session bus");
    INFO("server open rc " << srv.open_rc << ", client open rc " << cli.open_rc);
    REQUIRE(srv.bus != nullptr);
    REQUIRE(cli.bus != nullptr);
}

static bool wait_name(const BusName &name, int timeout_ms = 3000)
{
    for(int waited = 0; waited < timeout_ms; waited += 10)
    {
        if(name.name_acquired())
            return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    return name.name_acquired();
}

/** org.freedesktop.DBus.GetNameOwner from the client: the unique name owning busname, or "" when nobody does. */
static std::string name_owner(sd_bus *bus, const std::string &busname)
{
    sd_bus_error err = SD_BUS_ERROR_NULL;
    sd_bus_message *reply = nullptr;
    const int r = sd_bus_call_method(bus, "org.freedesktop.DBus", "/org/freedesktop/DBus", "org.freedesktop.DBus", "GetNameOwner", &err, &reply, "s", busname.c_str());
    std::string owner;
    if(r >= 0)
    {
        if(const char *s = nullptr; sd_bus_message_read(reply, "s", &s) >= 0 && s)
            owner = s;
        sd_bus_message_unref(reply);
    }
    sd_bus_error_free(&err);
    return owner;
}
}


using namespace nst::openbmc::test;

TEST_CASE("the daemon owns its bus name and a second owner is refused", "[outputs][dbus]")
{
    Server srv;
    Client cli;
    require_bus(srv, cli);
    const DbusEndpoint ep{ "test.nst.ext.busname", contract::kDbusDefaultPath };
    // The callbacks run on the pump thread; a promise hands their result to the test thread (the name flag is set
    // before the callback runs, so wait_name alone does not order a plain variable). Declared before the BusName
    // and the guard, so a failed REQUIRE stops the pump before the hand-off goes out of scope.
    std::promise<void> acquired;
    std::future<void> acquired_done = acquired.get_future();
    BusName name(srv.bus, ep);
    PumpGuard guard(srv);
    std::string error;
    REQUIRE(name.request(error, [&] { acquired.set_value(); }));
    srv.run();
    REQUIRE(wait_name(name));
    CHECK(acquired_done.wait_for(std::chrono::seconds(3)) == std::future_status::ready);
    CHECK(name.endpoint().busname == ep.busname);
    const char *unique = nullptr;
    REQUIRE(sd_bus_get_unique_name(srv.bus, &unique) >= 0);
    CHECK(name_owner(cli.bus, ep.busname) == unique);

    // the same name from another connection: the bus keeps the first owner and the second is told so
    std::promise<std::string> refused;
    std::future<std::string> refused_reason = refused.get_future();
    Server second;
    REQUIRE(second.bus != nullptr);
    BusName other(second.bus, ep);
    PumpGuard guard2(second);
    REQUIRE(other.request(error, {}, [&](const std::string &reason) { refused.set_value(reason); }));
    second.run();
    REQUIRE(refused_reason.wait_for(std::chrono::seconds(3)) == std::future_status::ready);
    CHECK_FALSE(other.name_acquired());
    CHECK(refused_reason.get().find("owned by another connection") != std::string::npos);
    CHECK(name_owner(cli.bus, ep.busname) == unique);
}


TEST_CASE("runner state names are the four of the runner, for the journal", "[outputs][dbus]")
{
    CHECK(std::string(state_name(State::Stopped)) == "Stopped");
    CHECK(std::string(state_name(State::Starting)) == "Starting");
    CHECK(std::string(state_name(State::Ready)) == "Ready");
    CHECK(std::string(state_name(State::Degraded)) == "Degraded");
}
