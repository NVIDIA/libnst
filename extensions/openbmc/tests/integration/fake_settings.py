#!/usr/bin/env python3
# SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES. All rights reserved.
# SPDX-License-Identifier: Apache-2.0
"""Fake settings service for native tests, on the session bus, in one of two shapes.

split (the images): one object per channel under the root path, the interfaces named after
the root interface: <root>/telemetry <iface>.Telemetry (Enabled, Address, Port, Transport,
AllowedTransports), <root>/actuation <iface>.Actuation (the same five) and <root>/ingress
<iface>.Ingress (Address, Port, TelemetryProtocol, ActuationProtocol). The root path itself
hosts nothing, so a GetAll on it fails with UnknownObject.

no-telemetry: the actuation and ingress objects only; the daemon's GetAll on <root>/telemetry
fails with UnknownObject, which is a failed read that it retries (no other object is read in
its place).

Every object emits PropertiesChanged on Set. A test-only interface on the telemetry object
drives failure cases: FailGetAll(u) makes the next N
GetAll calls on that object fail; Invalidate(s, v) stores a value and announces it as
invalidated (no value in the signal), so the daemon must read the objects again; SetMany(a{sv})
stores several values and emits one PropertiesChanged per property back to back, the way the
BMC's Redfish layer writes one PATCH as several property writes.

Usage: fake_settings.py [BUSNAME [ROOT_PATH [ROOT_IFACE [split|no-telemetry]]]]"""
import sys

import dbus
import dbus.mainloop.glib
import dbus.service
from gi.repository import GLib

BUSNAME = sys.argv[1] if len(sys.argv) > 1 else "xyz.openbmc_project.Settings"
ROOT_PATH = sys.argv[2] if len(sys.argv) > 2 else "/xyz/openbmc_project/telemetry/nst"
ROOT_IFACE = sys.argv[3] if len(sys.argv) > 3 else "xyz.openbmc_project.Telemetry.Nst"
MODE = sys.argv[4] if len(sys.argv) > 4 else "split"
TEST_IFACE = "org.nst.test.FakeSettings"


class SettingsObject(dbus.service.Object):
    """One settings object: a property dictionary behind org.freedesktop.DBus.Properties."""

    def __init__(self, bus, path, iface, props):
        super().__init__(bus, path)
        self.iface = iface
        self.props = props
        self.fail_get_all = 0

    @dbus.service.method("org.freedesktop.DBus.Properties", in_signature="s", out_signature="a{sv}")
    def GetAll(self, iface):
        if self.fail_get_all > 0:
            self.fail_get_all -= 1
            raise dbus.exceptions.DBusException("fake: GetAll failure requested by the test", name="org.freedesktop.DBus.Error.Failed")
        if iface != self.iface:
            raise dbus.exceptions.DBusException("fake: no such interface " + iface, name="org.freedesktop.DBus.Error.UnknownInterface")
        return self.props

    @dbus.service.method("org.freedesktop.DBus.Properties", in_signature="ss", out_signature="v")
    def Get(self, iface, name):
        return self.props[name]

    @dbus.service.method("org.freedesktop.DBus.Properties", in_signature="ssv")
    def Set(self, iface, name, value):
        self.props[name] = value
        self.PropertiesChanged(self.iface, {name: value}, [])

    @dbus.service.signal("org.freedesktop.DBus.Properties", signature="sa{sv}as")
    def PropertiesChanged(self, iface, changed, invalidated):
        pass

    @dbus.service.method(TEST_IFACE, in_signature="u")
    def FailGetAll(self, count):
        self.fail_get_all = int(count)

    @dbus.service.method(TEST_IFACE, in_signature="sv")
    def Invalidate(self, name, value):
        self.props[name] = value
        self.PropertiesChanged(self.iface, {}, [name])

    @dbus.service.method(TEST_IFACE, in_signature="a{sv}")
    def SetMany(self, values):
        for name, value in values.items():
            self.props[name] = value
            self.PropertiesChanged(self.iface, {name: value}, [])


dbus.mainloop.glib.DBusGMainLoop(set_as_default=True)
bus = dbus.SessionBus()
name = dbus.service.BusName(BUSNAME, bus)
objects = []
if MODE not in ("split", "no-telemetry"):
    sys.exit("mode must be split or no-telemetry")
if MODE == "split":
    objects.append(SettingsObject(bus, ROOT_PATH + "/telemetry", ROOT_IFACE + ".Telemetry", {
        "Enabled": dbus.Boolean(False),
        "Address": dbus.String(""),
        "Port": dbus.UInt16(0),
        "Transport": dbus.String(ROOT_IFACE + ".Telemetry.Transport.UDP"),
        "AllowedTransports": dbus.Array([ROOT_IFACE + ".Telemetry.Transport.QUICStream", ROOT_IFACE + ".Telemetry.Transport.QUICDatagram"], signature="s"),
    }))
objects.append(SettingsObject(bus, ROOT_PATH + "/actuation", ROOT_IFACE + ".Actuation", {
    "Enabled": dbus.Boolean(False),
    "Address": dbus.String(""),
    "Port": dbus.UInt16(0),
    "Transport": dbus.String(ROOT_IFACE + ".Actuation.Transport.TCP"),
    "AllowedTransports": dbus.Array([ROOT_IFACE + ".Actuation.Transport.TCP"], signature="s"),
}))
objects.append(SettingsObject(bus, ROOT_PATH + "/ingress", ROOT_IFACE + ".Ingress", {
    "Address": dbus.String(""),
    "Port": dbus.UInt16(0),
    "TelemetryProtocol": dbus.String(ROOT_IFACE + ".Ingress.Protocol.UDP"),
    "ActuationProtocol": dbus.String(ROOT_IFACE + ".Ingress.Protocol.TCP"),
}))
print("fake settings ready (" + MODE + ")", flush=True)
GLib.MainLoop().run()
