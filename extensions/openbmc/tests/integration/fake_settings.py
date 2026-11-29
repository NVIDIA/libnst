#!/usr/bin/env python3
# SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES. All rights reserved.
# SPDX-License-Identifier: Apache-2.0
"""Fake settings object for native tests: hosts xyz.openbmc_project.Telemetry.Nst
on the session bus with the five properties of the interface and emits PropertiesChanged on Set.
A test-only interface on the same object drives failure cases: FailGetAll(u) makes the
next N GetAll calls fail; Invalidate(s, v) stores a value and announces it as invalidated
(no value in the signal), so the daemon must read the object again; SetMany(a{sv}) stores
several values and emits one PropertiesChanged per property back to back, the way the BMC's
Redfish layer writes one PATCH as several property writes."""
import sys

import dbus
import dbus.mainloop.glib
import dbus.service
from gi.repository import GLib

BUSNAME = sys.argv[1] if len(sys.argv) > 1 else "xyz.openbmc_project.Settings"
PATH = sys.argv[2] if len(sys.argv) > 2 else "/xyz/openbmc_project/telemetry/nst"
IFACE = sys.argv[3] if len(sys.argv) > 3 else "xyz.openbmc_project.Telemetry.Nst"
TEST_IFACE = "org.nst.test.FakeSettings"


class Settings(dbus.service.Object):
    def __init__(self, bus):
        super().__init__(bus, PATH)
        # the five properties of xyz.openbmc_project.Telemetry.Nst, with the interface's defaults
        self.props = {
            "Enabled": dbus.Boolean(False),
            "Address": dbus.String(""),
            "Port": dbus.UInt16(0),
            "Transport": dbus.String("xyz.openbmc_project.Telemetry.Nst.Transport.UDP"),
            "ActuationEnabled": dbus.Boolean(False),
        }
        self.fail_get_all = 0

    @dbus.service.method("org.freedesktop.DBus.Properties", in_signature="s", out_signature="a{sv}")
    def GetAll(self, iface):
        if self.fail_get_all > 0:
            self.fail_get_all -= 1
            raise dbus.exceptions.DBusException("fake: GetAll failure requested by the test", name="org.freedesktop.DBus.Error.Failed")
        return self.props

    @dbus.service.method("org.freedesktop.DBus.Properties", in_signature="ss", out_signature="v")
    def Get(self, iface, name):
        return self.props[name]

    @dbus.service.method("org.freedesktop.DBus.Properties", in_signature="ssv")
    def Set(self, iface, name, value):
        self.props[name] = value
        self.PropertiesChanged(IFACE, {name: value}, [])

    @dbus.service.signal("org.freedesktop.DBus.Properties", signature="sa{sv}as")
    def PropertiesChanged(self, iface, changed, invalidated):
        pass

    @dbus.service.method(TEST_IFACE, in_signature="u")
    def FailGetAll(self, count):
        self.fail_get_all = int(count)

    @dbus.service.method(TEST_IFACE, in_signature="sv")
    def Invalidate(self, name, value):
        self.props[name] = value
        self.PropertiesChanged(IFACE, {}, [name])

    @dbus.service.method(TEST_IFACE, in_signature="a{sv}")
    def SetMany(self, values):
        for name, value in values.items():
            self.props[name] = value
            self.PropertiesChanged(IFACE, {name: value}, [])


dbus.mainloop.glib.DBusGMainLoop(set_as_default=True)
bus = dbus.SessionBus()
name = dbus.service.BusName(BUSNAME, bus)
obj = Settings(bus)
print("fake settings ready", flush=True)
GLib.MainLoop().run()
