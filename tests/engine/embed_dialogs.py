"""Embedded browser file chooser, File System Access, and modal dialogs under Xvfb:

1. ZEBKIT_EMBED_FRAME (guest created hidden {width:0,height:0,show:false} like Lirra):
   - guest document.visibilityState becomes "visible" once attached to visible parent.
   - <input type=file> works via zebkit_view_on_file_chooser AND via real Chromium
     SelectFileDialogLinuxPortal talking to fake_file_portal.py v3 on D-Bus
     (verifying non-empty parent handle x11:... from outer host).
   - File System Access pickers (showOpenFilePicker, showSaveFilePicker,
     showDirectoryPicker) work inside the cross-origin ZEBKIT_EMBED_FRAME guest
     while a real cross-origin <iframe> nested inside the guest is rejected
     with SecurityError.
   - JS prompt() and confirm() and HTTP Auth 401 sign-in dialog display in the
     parent window and accept real xdotool keyboard input.

2. ZEBKIT_EMBED_UNDERLAY (guest created hidden {width:0,height:0,show:false}):
   - JS prompt() renders above the transparent parent/underlay and answers real keys.
   - <input type=file> completes through the portal.

3. ZEBKIT_EMBED_NATIVE (tiny 200x90 child pane in an 800x600 Xlib host window):
   - guest document.visibilityState is "visible".
   - <input type=file> invokes fake_file_portal.py v3 with empty parent_window ""
     (never exporting the reparented child XID).
   - JS prompt() opens an unclipped top-level X11 dialog with
     WM_TRANSIENT_FOR == host_xid, wider than 200px, and answers real keys.

    dbus-run-session -- python3 tests/engine/embed_dialogs.py --no-sandbox
"""

import ctypes as C
import http.server
import json
import os
import pathlib
import queue
import shutil
import subprocess
import sys
import tempfile
import threading
import time

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)

from harness import (Server, activated, check, ev, finish, held, pump, wait, x11_focused,  # noqa: E402
                     x11_new_window, x11_window, x11_windows, xdotool, zebkit)

PARENT_HTML = b"""<!DOCTYPE html><title>embed-dialogs-parent</title>
<style>
  html, body { margin: 0; width: 100%; height: 100%; overflow: hidden; background: #1e293b; }
  #slot { position: fixed; left: 160px; top: 40px; width: 640px; height: 500px; border: 0; }
</style>
<iframe id="slot" name="slot" src="about:blank"></iframe>
"""

UNDERLAY_PARENT_HTML = b"""<!DOCTYPE html><title>underlay-dialogs-parent</title>
<style>
  html, body { margin: 0; width: 100%; height: 100%; overflow: hidden; background: transparent !important; }
  #bar { position: fixed; left: 0; top: 0; right: 0; height: 40px; background: #334155; }
</style>
<div id="bar"></div>
"""


def start_dbus_session():
    out = subprocess.check_output(
        ["dbus-daemon", "--session", "--fork", "--print-address=1", "--print-pid=1"],
        text=True,
    ).splitlines()
    os.environ["DBUS_SESSION_BUS_ADDRESS"] = out[0].strip()
    return int(out[1].strip())


def transient_for(x11, display, window_id):
    atom_window = x11.XInternAtom(display, b"WINDOW", 0)
    atom_prop = x11.XInternAtom(display, b"WM_TRANSIENT_FOR", 0)
    actual_type = C.c_ulong()
    actual_format = C.c_int()
    nitems = C.c_ulong()
    bytes_after = C.c_ulong()
    prop = C.c_void_p()
    rc = x11.XGetWindowProperty(
        display, int(window_id), atom_prop, 0, 1, 0, atom_window,
        C.byref(actual_type), C.byref(actual_format),
        C.byref(nitems), C.byref(bytes_after), C.byref(prop),
    )
    val = None
    if rc == 0 and prop.value and nitems.value >= 1:
        val = C.cast(prop, C.POINTER(C.c_ulong))[0]
    if prop.value:
        x11.XFree(prop)
    return val


def window_geometry(x11, display, window_id):
    root_out = C.c_ulong()
    x_out = C.c_int()
    y_out = C.c_int()
    w_out = C.c_uint()
    h_out = C.c_uint()
    bw_out = C.c_uint()
    d_out = C.c_uint()
    if not x11.XGetGeometry(
        display, int(window_id), C.byref(root_out),
        C.byref(x_out), C.byref(y_out), C.byref(w_out), C.byref(h_out),
        C.byref(bw_out), C.byref(d_out),
    ):
        return None
    return (x_out.value, y_out.value, w_out.value, h_out.value)


def setup_xlib():
    x11 = C.CDLL("libX11.so.6")
    x11.XOpenDisplay.restype = C.c_void_p
    x11.XDefaultRootWindow.argtypes = [C.c_void_p]
    x11.XDefaultRootWindow.restype = C.c_ulong
    x11.XCreateSimpleWindow.argtypes = [C.c_void_p, C.c_ulong] + [C.c_int] * 2 + [C.c_uint] * 3 + [C.c_ulong] * 2
    x11.XCreateSimpleWindow.restype = C.c_ulong
    x11.XMapWindow.argtypes = [C.c_void_p, C.c_ulong]
    x11.XDestroyWindow.argtypes = [C.c_void_p, C.c_ulong]
    x11.XSync.argtypes = [C.c_void_p, C.c_int]
    x11.XInternAtom.argtypes = [C.c_void_p, C.c_char_p, C.c_int]
    x11.XInternAtom.restype = C.c_ulong
    x11.XGetWindowProperty.argtypes = [
        C.c_void_p, C.c_ulong, C.c_ulong, C.c_long, C.c_long, C.c_int, C.c_ulong,
        C.POINTER(C.c_ulong), C.POINTER(C.c_int), C.POINTER(C.c_ulong),
        C.POINTER(C.c_ulong), C.POINTER(C.c_void_p),
    ]
    x11.XGetGeometry.argtypes = [
        C.c_void_p, C.c_ulong, C.POINTER(C.c_ulong), C.POINTER(C.c_int), C.POINTER(C.c_int),
        C.POINTER(C.c_uint), C.POINTER(C.c_uint), C.POINTER(C.c_uint), C.POINTER(C.c_uint),
    ]
    x11.XFree.argtypes = [C.c_void_p]
    return x11


def wait_load(view, url):
    loads = []
    view.on_load(lambda phase, u: loads.append((phase, u)))
    wait(lambda: (zebkit.LOAD_FINISHED, url) in loads, 15)
    wait(lambda: ev(view, "location.href + ' ' + document.readyState") == url + " complete", 15)


def portal_entries(log_path):
    if not os.path.exists(log_path):
        return []
    with open(log_path, "r", encoding="utf-8") as handle:
        return [json.loads(line) for line in handle if line.strip()]


def main():
    xvfb = None
    if not os.environ.get("DISPLAY"):
        xvfb = subprocess.Popen(
            ["Xvfb", "-displayfd", "1", "-screen", "0", "1600x1000x24", "-nolisten", "tcp"],
            stdout=subprocess.PIPE, stderr=subprocess.DEVNULL, text=True,
        )
        os.environ["DISPLAY"] = ":" + xvfb.stdout.readline().strip()

    dbus_pid = None
    if not os.environ.get("DBUS_SESSION_BUS_ADDRESS") and shutil.which("dbus-daemon"):
        dbus_pid = start_dbus_session()

    with tempfile.TemporaryDirectory(prefix="zebkit-embed-dialogs-") as tmpdir:
        tmp = pathlib.Path(tmpdir)
        portal_file = tmp / "portal-picked.txt"
        portal_file.write_text("from-portal", encoding="utf-8")
        hook_file = tmp / "hook-picked.txt"
        hook_file.write_text("from-hook", encoding="utf-8")
        fsa_dir = tmp / "fsa"
        fsa_dir.mkdir()
        fsa_file = fsa_dir / "fsa.txt"
        fsa_file.write_text("fsa-alpha", encoding="utf-8")

        ready_path = str(tmp / "portal-ready")
        log_path = str(tmp / "portal-log.jsonl")
        portal_proc = subprocess.Popen(
            [sys.executable, os.path.join(HERE, "fake_file_portal.py"),
             str(portal_file), ready_path, log_path],
        )
        end = time.monotonic() + 10
        while not os.path.exists(ready_path) and time.monotonic() < end:
            time.sleep(0.02)

        third_srv = Server({
            "/nested": b"""<!doctype html><title>nested</title>
<button id=go style="position:fixed;inset:0;width:100%;height:100%;margin:0;border:0"
  onclick="showOpenFilePicker().then(() => parent.postMessage('allowed', '*'), e => parent.postMessage(e.name + ':' + e.message, '*'))">go</button>""",
        })

        def guest_page(url_nested):
            return ("""<!doctype html><title>embed-guest</title>
<body style="margin:0;background:#fff">
<input id=file type=file onchange="window.lastFilePromise = this.files[0] ? this.files[0].text() : Promise.resolve('none'); window.lastFilePromise.then(t => window.lastFileText = t);">
<p id=auth-out></p>
<iframe id=nested src="%s/nested" style="position:fixed;left:0;top:120px;width:120px;height:60px;border:0"></iframe>
<script>
  window.answers = [];
  window.lastFileText = null;
  window.nestedResult = null;
  addEventListener('message', e => { window.nestedResult = String(e.data); });
</script>""" % url_nested).encode("utf-8")

        auth_challenges = []

        class GuestHandler(http.server.BaseHTTPRequestHandler):
            def do_GET(self):
                if self.path == "/auth":
                    if self.headers.get("Authorization") == "Basic QWxpY2U6c2VjcmV0":
                        body = b"<title>Authed</title>signed-in-ok"
                        self.send_response(200)
                    else:
                        body = b"<title>Denied</title>need-auth"
                        self.send_response(401)
                        self.send_header("WWW-Authenticate", 'Basic realm="embed test"')
                        auth_challenges.append(self.path)
                    self.send_header("Content-Type", "text/html")
                    self.send_header("Content-Length", str(len(body)))
                    self.end_headers()
                    self.wfile.write(body)
                    return
                body = guest_page(third_srv.base)
                self.send_response(200)
                self.send_header("Content-Type", "text/html")
                self.send_header("Content-Length", str(len(body)))
                self.end_headers()
                self.wfile.write(body)

            def log_message(self, *args):
                pass

        guest_srv = Server(GuestHandler)
        parent_srv = Server({"/": PARENT_HTML, "/underlay": UNDERLAY_PARENT_HTML})

        if zebkit.init(["embed-dialogs", "--disable-gpu-sandbox", "--no-sandbox", *sys.argv[1:]]) != 0:
            print("FAIL zebkit.init()")
            return 1

        x11 = setup_xlib()
        display = x11.XOpenDisplay(None)
        host_win = None
        try:
            # ── 1. ZEBKIT_EMBED_FRAME ──────────────────────────────────
            parent = zebkit.View(parent_srv.base + "/", 900, 620)
            wait_load(parent, parent_srv.base + "/")
            pwin = x11_window("embed-dialogs-parent")
            check(pwin is not None, "frame: parent X11 window mapped")

            # Lirra pattern: guest created hidden 0x0.
            guest = zebkit.View(options={"width": 0, "height": 0, "show": False})
            guest.load(guest_srv.base + "/")
            wait_load(guest, guest_srv.base + "/")
            attached = []
            guest.embed_attach_frame(parent, "slot", lambda ok, err: attached.append((ok, err)))
            wait(lambda: attached, 15)
            check(attached and attached[0][0], "frame: embed_attach_frame succeeded", attached)
            check(wait(lambda: ev(guest, "document.visibilityState") == "visible", 5),
                  "frame: guest visibilityState synced to visible",
                  ev(guest, "document.visibilityState"))

            # Hook file chooser first.
            asked = []

            def hook_chooser(req):
                asked.append(req.metadata)
                req.respond([str(hook_file)])

            guest.on_file_chooser(hook_chooser)
            ev(guest, "window.lastFileText = null; 1")
            ev(guest, activated("document.getElementById('file').click(), 1"))
            wait(lambda: ev(guest, "window.lastFileText") == "from-hook", 10)
            check(ev(guest, "window.lastFileText") == "from-hook",
                  "frame: <input type=file> via on_file_chooser",
                  ev(guest, "window.lastFileText"))

            # Clear hook -> test real SelectFileDialogLinuxPortal v3!
            guest.on_file_chooser(None)
            before_count = len(portal_entries(log_path))
            ev(guest, "window.lastFileText = null; 1")
            ev(guest, activated("document.getElementById('file').click(), 1"))
            wait(lambda: ev(guest, "window.lastFileText") == "from-portal", 10)
            entries = portal_entries(log_path)
            check(ev(guest, "window.lastFileText") == "from-portal",
                  "frame: <input type=file> via XDG FileChooser portal",
                  ev(guest, "window.lastFileText"))
            check(len(entries) > before_count and entries[-1]["parent_window"].startswith("x11:"),
                  "frame: portal received outer X11 parent handle", entries[-1:] if entries else None)

            # File System Access in cross-origin ZEBKIT_EMBED_FRAME guest + nested cross-origin block.
            fsa_asked = []

            def fsa_chooser(req):
                fsa_asked.append(req.metadata)
                mode = req.metadata["mode"]
                if mode == "open":
                    req.respond([str(fsa_file)])
                elif mode == "save":
                    req.respond([str(fsa_dir / "saved.txt")])
                elif mode == "directory":
                    req.respond([str(fsa_dir)])
                else:
                    req.respond([])

            guest.on_file_chooser(fsa_chooser)
            opened = ev(guest, activated("showOpenFilePicker().then(([h]) => h.getFile()).then(f => f.text())"))
            check(opened == "fsa-alpha",
                  "frame: showOpenFilePicker succeeds in cross-origin ZEBKIT_EMBED_FRAME guest",
                  opened)
            saved = ev(guest, activated(
                "showSaveFilePicker({suggestedName:'saved.txt'}).then(h => h.createWritable())"
                ".then(w => w.write('fsa-beta').then(() => w.close())).then(() => 'ok', e => e.name)"))
            check(saved == "ok" and (fsa_dir / "saved.txt").read_text() == "fsa-beta",
                  "frame: showSaveFilePicker writes in cross-origin ZEBKIT_EMBED_FRAME guest", saved)
            dir_res = ev(guest, activated(
                "showDirectoryPicker().then(async d => { const k=[]; for await (const x of d.keys()) k.push(x); return k.sort().join(','); })"))
            check("fsa.txt" in str(dir_res), "frame: showDirectoryPicker lists directory", dir_res)
            parent.focus()
            check(x11_focused(pwin), "frame: parent focused for nested iframe click")
            ev(guest, "window.nestedResult = null; 1")
            # #slot is at (160, 40); #nested inside guest is at (0, 120) size 120x60 -> (220, 190).
            xdotool("mousemove", "--window", pwin, "220", "190", "click", "1", seconds=10)
            wait(lambda: ev(guest, "window.nestedResult") is not None, 5)
            nested_denied = ev(guest, "window.nestedResult")
            check(isinstance(nested_denied, str) and "SecurityError" in nested_denied
                  and "Cross origin sub frames" in nested_denied,
                  "frame: nested third-party iframe inside guest is still blocked",
                  nested_denied)
            guest.on_file_chooser(None)

            # JS prompt() & confirm() in ZEBKIT_EMBED_FRAME with real xdotool keys.
            parent.focus()
            check(x11_focused(pwin), "frame: parent focused for JS dialog")
            ev(guest, "window.answers = []; setTimeout(() => answers.push(prompt('Frame?', '')), 0); 1")
            check(held(guest), "frame: prompt held guest")
            xdotool("type", "--delay", "50", "fr", seconds=15)
            xdotool("key", "Return", seconds=15)
            wait(lambda: ev(guest, "answers.length") == 1, 5)
            check(ev(guest, "answers[0]") == "fr",
                  "frame: JS prompt() accepted real keyboard input",
                  ev(guest, "JSON.stringify(answers)"))
            ev(guest, "setTimeout(() => answers.push(confirm('Leave?')), 0); 1")
            check(held(guest), "frame: confirm held guest")
            xdotool("key", "Escape", seconds=15)
            wait(lambda: ev(guest, "answers.length") == 2, 5)
            check(ev(guest, "answers[1]") is False,
                  "frame: JS confirm() cancelled with Escape",
                  ev(guest, "JSON.stringify(answers)"))

            # HTTP Auth SignIn in ZEBKIT_EMBED_FRAME with real xdotool keys.
            guest.load(guest_srv.base + "/auth")
            check(bool(x11_focused(pwin) and wait(lambda: auth_challenges, 10)),
                  "frame: HTTP auth challenge raised")
            pump(1.5)
            for cmd in (["type", "--delay", "40", "Alice"], ["key", "Tab"],
                        ["type", "--delay", "40", "secret"], ["key", "Return"]):
                xdotool(*cmd, seconds=15)
            wait(lambda: ev(guest, "document.title") == "Authed", 10)
            check(ev(guest, "document.title") == "Authed",
                  "frame: HTTP Auth SignIn dialog accepted credentials",
                  ev(guest, "document.title"))

            guest.close()
            parent.close()

            # ── 2. ZEBKIT_EMBED_UNDERLAY ───────────────────────────────
            uparent = zebkit.View(parent_srv.base + "/underlay", 900, 620,
                                  options={"background": "#00000000"})
            wait_load(uparent, parent_srv.base + "/underlay")
            uwin = x11_window("underlay-dialogs-parent")
            check(uwin is not None, "underlay: parent X11 window mapped")
            uguest = zebkit.View(options={"width": 0, "height": 0, "show": False})
            uguest.load(guest_srv.base + "/")
            wait_load(uguest, guest_srv.base + "/")
            uguest.embed_attach(zebkit.EMBED_UNDERLAY, parent=uparent,
                                bounds=(120, 40, 640, 480), visible=True)
            wait(lambda: ev(uguest, "document.visibilityState") == "visible", 5)

            before_u = len(portal_entries(log_path))
            ev(uguest, "window.lastFileText = null; 1")
            ev(uguest, activated("document.getElementById('file').click(), 1"))
            wait(lambda: ev(uguest, "window.lastFileText") == "from-portal", 10)
            check(ev(uguest, "window.lastFileText") == "from-portal"
                  and len(portal_entries(log_path)) > before_u,
                  "underlay: <input type=file> completed via portal",
                  ev(uguest, "window.lastFileText"))

            uparent.focus()
            check(x11_focused(uwin), "underlay: parent focused for prompt")
            ev(uguest, "window.answers = []; setTimeout(() => answers.push(prompt('Underlay?', '')), 0); 1")
            check(held(uguest), "underlay: prompt held guest")
            xdotool("type", "--delay", "50", "ul", seconds=15)
            xdotool("key", "Return", seconds=15)
            wait(lambda: ev(uguest, "answers.length") == 1, 5)
            check(ev(uguest, "answers[0]") == "ul",
                  "underlay: JS prompt() accepted real keys",
                  ev(uguest, "JSON.stringify(answers)"))

            uguest.close()
            uparent.close()

            # ── 3. ZEBKIT_EMBED_NATIVE (small 160x80 child in 800x600 Xlib host) ─
            root_xid = x11.XDefaultRootWindow(display)
            host_win = x11.XCreateSimpleWindow(display, root_xid, 60, 60, 800, 600, 0, 0, 0x202020)
            x11.XMapWindow(display, host_win)
            x11.XSync(display, 0)
            wait(lambda: str(host_win) in x11_windows(), 5)

            nguest = zebkit.View(options={"width": 0, "height": 0, "show": False})
            nguest.load(guest_srv.base + "/")
            wait_load(nguest, guest_srv.base + "/")
            nguest.attach_native(host_win, 40, 40, 160, 80)
            check(wait(lambda: ev(nguest, "document.visibilityState") == "visible", 5),
                  "native: visibilityState visible after attach_native",
                  ev(nguest, "document.visibilityState"))

            # <input type=file>: portal must NOT receive child XID.
            before_n = len(portal_entries(log_path))
            ev(nguest, "window.lastFileText = null; 1")
            ev(nguest, activated("document.getElementById('file').click(), 1"))
            wait(lambda: ev(nguest, "window.lastFileText") == "from-portal", 10)
            entries = portal_entries(log_path)
            check(ev(nguest, "window.lastFileText") == "from-portal",
                  "native: <input type=file> completed via portal",
                  ev(nguest, "window.lastFileText"))
            check(len(entries) > before_n and entries[-1]["parent_window"] == "",
                  "native: portal did not export reparented child XID",
                  entries[-1:] if entries else None)

            # JS prompt(): top-level unclipped DesktopNativeWidgetAura dialog with WM_TRANSIENT_FOR == host_win.
            wins_before = x11_windows()
            ev(nguest, "window.answers = []; setTimeout(() => answers.push(prompt('Native?', '')), 0); 1")
            dlg_xid = x11_new_window(wins_before, seconds=5)
            check(dlg_xid is not None, "native: JS prompt opened top-level X11 dialog", dlg_xid)
            if dlg_xid:
                tf = transient_for(x11, display, dlg_xid)
                geom = window_geometry(x11, display, dlg_xid)
                check(tf == host_win, "native: dialog WM_TRANSIENT_FOR points to host window",
                      (tf, host_win))
                check(geom is not None and geom[2] > 200,
                      "native: dialog is not clipped to 160px child pane", geom)
                xdotool("windowfocus", "--sync", dlg_xid, seconds=10)
                check(x11_focused(dlg_xid), "native: top-level dialog focused")
                xdotool("type", "--delay", "50", "nv", seconds=15)
                xdotool("key", "Return", seconds=15)
                wait(lambda: ev(nguest, "answers.length") == 1, 5)
                check(ev(nguest, "answers[0]") == "nv",
                      "native: JS prompt accepted real keyboard input",
                      ev(nguest, "JSON.stringify(answers)"))
            nguest.close()
        except Exception as error:  # noqa: BLE001
            check(False, "embed_dialogs ran to completion", repr(error))
        finally:
            if host_win:
                x11.XDestroyWindow(display, host_win)
                x11.XSync(display, 0)
            if display:
                x11.XCloseDisplay(display)
            zebkit.shutdown()
            portal_proc.terminate()
            portal_proc.wait(timeout=5)
            parent_srv.close()
            guest_srv.close()
            third_srv.close()
            if dbus_pid:
                try:
                    os.kill(dbus_pid, 15)
                except OSError:
                    pass
            if xvfb:
                xvfb.terminate()
    return finish()


if __name__ == "__main__":
    sys.exit(main())
