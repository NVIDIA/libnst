#!/usr/bin/env python3
# SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES. All rights reserved.
# SPDX-License-Identifier: Apache-2.0
"""Fake Truststore for native tests: an ObjectManager on the session bus that
answers GetManagedObjects with xyz.openbmc_project.Certs.Certificate objects,
the shape the certificate manager publishes. Install(s pem_file) adds one and
emits InterfacesAdded; Delete(u id) removes one and emits InterfacesRemoved;
Replace(u id, s pem_file) changes one in place and emits PropertiesChanged of
CertificateString on its object, as the certificate manager's Replace does.
FailGetManagedObjects(u n) makes the next n reads fail while the service keeps
its bus name, so no NameOwnerChanged announces a recovery.
Usage: fake_truststore.py BUSNAME PATH [PEM_FILE...]"""
import sys

import dbus
import dbus.lowlevel
import dbus.mainloop.glib
import dbus.service
from gi.repository import GLib

BUSNAME = sys.argv[1]
PATH = sys.argv[2]
CERT_IFACE = "xyz.openbmc_project.Certs.Certificate"
TEST_IFACE = "test.nst.Truststore"


def read(path):
    with open(path) as f:
        return f.read()


class Truststore(dbus.service.Object):
    def __init__(self, bus, pem_files):
        super().__init__(bus, PATH)
        self.certs = {}
        self.next_id = 1
        self.fail_reads = 0
        for p in pem_files:
            self.add(read(p))

    def add(self, pem):
        path = f"{PATH}/{self.next_id}"
        self.next_id += 1
        self.certs[path] = pem
        return path

    def props(self, pem):
        return {CERT_IFACE: {"CertificateString": dbus.String(pem)}}

    @dbus.service.method("org.freedesktop.DBus.ObjectManager", in_signature="", out_signature="a{oa{sa{sv}}}")
    def GetManagedObjects(self):
        if self.fail_reads > 0:
            self.fail_reads -= 1
            raise dbus.exceptions.DBusException("test read failure", name="org.nst.test.Failed")
        return {dbus.ObjectPath(p): self.props(pem) for p, pem in self.certs.items()}

    @dbus.service.method(TEST_IFACE, in_signature="u")
    def FailGetManagedObjects(self, count):
        self.fail_reads = int(count)

    @dbus.service.method(TEST_IFACE, in_signature="s", out_signature="o")
    def Install(self, pem_file):
        pem = read(pem_file)
        path = self.add(pem)
        self.InterfacesAdded(dbus.ObjectPath(path), self.props(pem))
        return dbus.ObjectPath(path)

    @dbus.service.method(TEST_IFACE, in_signature="u")
    def Delete(self, cert_id):
        path = f"{PATH}/{cert_id}"
        if self.certs.pop(path, None) is not None:
            self.InterfacesRemoved(dbus.ObjectPath(path), [CERT_IFACE])

    @dbus.service.method(TEST_IFACE, in_signature="us")
    def Replace(self, cert_id, pem_file):
        path = f"{PATH}/{cert_id}"
        if path not in self.certs:
            return
        pem = read(pem_file)
        self.certs[path] = pem
        # emitted on the certificate's own object, which this fake does not export as a separate object
        msg = dbus.lowlevel.SignalMessage(path, "org.freedesktop.DBus.Properties", "PropertiesChanged")
        msg.append(CERT_IFACE, {"CertificateString": dbus.String(pem)}, dbus.Array([], signature="s"), signature="sa{sv}as")
        self.connection.send_message(msg)

    @dbus.service.signal("org.freedesktop.DBus.ObjectManager", signature="oa{sa{sv}}")
    def InterfacesAdded(self, path, interfaces):
        pass

    @dbus.service.signal("org.freedesktop.DBus.ObjectManager", signature="oas")
    def InterfacesRemoved(self, path, interfaces):
        pass


dbus.mainloop.glib.DBusGMainLoop(set_as_default=True)
bus = dbus.SessionBus()
store = Truststore(bus, sys.argv[3:])
name = dbus.service.BusName(BUSNAME, bus)  # after the objects exist, as the certificate manager does
print("fake truststore ready", flush=True)
GLib.MainLoop().run()
