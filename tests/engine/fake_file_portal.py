"""A fake XDG Desktop Portal FileChooser (version 3) on a private session bus
for embedded file-dialog tests (tests/engine/embed_dialogs.py).

    python3 tests/engine/fake_file_portal.py <chosen_file> <ready_file> <log_jsonl>

Owns org.freedesktop.portal.Desktop, implements org.freedesktop.portal.FileChooser
OpenFile/SaveFile, records every request's parent_window/title as JSON lines,
and emits org.freedesktop.portal.Request::Response with file://<chosen_file>.
"""

import ctypes
import json
import os
import pathlib
import sys

import dbus
import dbus.mainloop.glib
import dbus.service

NAME = "org.freedesktop.portal.Desktop"
PATH = "/org/freedesktop/portal/desktop"
FILE_CHOOSER = "org.freedesktop.portal.FileChooser"
REQUEST_IFACE = "org.freedesktop.portal.Request"


class PortalRequest(dbus.service.Object):
    def __init__(self, bus, object_path):
        super().__init__(bus, object_path)

    @dbus.service.signal(REQUEST_IFACE, signature="ua{sv}")
    def Response(self, response, results):
        pass

    @dbus.service.method(REQUEST_IFACE, in_signature="", out_signature="")
    def Close(self):
        pass


class Portal(dbus.service.Object):
    def __init__(self, bus, chosen_uri, log_path, pending):
        super().__init__(bus, PATH)
        self.bus = bus
        self.chosen_uri = chosen_uri
        self.log_path = log_path
        self.pending = pending
        self.requests = {}

    @dbus.service.method(dbus.PROPERTIES_IFACE, in_signature="ss", out_signature="v")
    def Get(self, interface, name):
        if interface == FILE_CHOOSER and name == "version":
            return dbus.UInt32(3)
        raise dbus.exceptions.DBusException(
            "no such property",
            name="org.freedesktop.DBus.Error.UnknownProperty",
        )

    def _handle(self, method_name, parent_window, title, options, sender):
        handle_token = str(options.get("handle_token", "t"))
        sender_part = str(sender).lstrip(":").replace(".", "_")
        req_path = f"/org/freedesktop/portal/desktop/request/{sender_part}/{handle_token}"
        req = self.requests.get(req_path)
        if req is None:
            req = PortalRequest(self.bus, req_path)
            self.requests[req_path] = req
        with open(self.log_path, "a", encoding="utf-8") as handle:
            handle.write(
                json.dumps(
                    {
                        "method": method_name,
                        "parent_window": str(parent_window),
                        "title": str(title),
                    }
                )
                + "\n"
            )
            handle.flush()
        self.pending.append(req)
        return dbus.ObjectPath(req_path)

    @dbus.service.method(
        FILE_CHOOSER,
        in_signature="ssa{sv}",
        out_signature="o",
        sender_keyword="sender",
    )
    def OpenFile(self, parent_window, title, options, sender=None):
        return self._handle("OpenFile", parent_window, title, options, sender)

    @dbus.service.method(
        FILE_CHOOSER,
        in_signature="ssa{sv}",
        out_signature="o",
        sender_keyword="sender",
    )
    def SaveFile(self, parent_window, title, options, sender=None):
        return self._handle("SaveFile", parent_window, title, options, sender)


def main():
    chosen_uri = pathlib.Path(sys.argv[1]).resolve().as_uri()
    ready_path = sys.argv[2]
    log_path = sys.argv[3]

    dbus.mainloop.glib.DBusGMainLoop(set_as_default=True)
    bus = dbus.SessionBus()
    name = dbus.service.BusName(NAME, bus)
    pending = []
    Portal(bus, chosen_uri, log_path, pending)

    with open(ready_path, "w", encoding="utf-8") as ready:
        ready.write("ready\n")

    glib = ctypes.CDLL("libglib-2.0.so.0")
    glib.g_main_context_iteration.argtypes = [ctypes.c_void_p, ctypes.c_int]
    while True:
        glib.g_main_context_iteration(None, 0)
        while pending:
            req = pending.pop(0)
            req.Response(
                dbus.UInt32(0),
                dbus.Dictionary(
                    {"uris": dbus.Array([dbus.String(chosen_uri)], signature="s")},
                    signature="sv",
                ),
            )
        # Sleep briefly without spinning CPU.
        ctypes.CDLL("libc.so.6").usleep(5000)
    del name


if __name__ == "__main__":
    main()
