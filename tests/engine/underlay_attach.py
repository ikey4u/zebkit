"""Native underlay compositing (attachedOrder: "below" + overlayRegions):
verifies real X11 composited pixels (live guest visible through transparent
parent hole, parent menus composited directly ON TOP of guest without hiding)
and real OS-level pointer hit-testing (clicks pass through to guest outside
overlayRegions and stay on parent inside overlayRegions).

    python3 tests/engine/underlay_attach.py [engine switches...]
"""

import ctypes as C
import os
import subprocess
import sys
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))

from harness import Server, check, ev, finish, pump, wait, x11_window, zebkit  # noqa: E402

PARENT_PAGE = b"""<!DOCTYPE html><title>parent</title>
<style>
  html, body {
    margin: 0; width: 100%; height: 100%; overflow: hidden;
    background: transparent !important;
  }
  #sidebar {
    position: fixed; left: 0; top: 0; width: 160px; bottom: 0;
    background: rgb(32, 48, 64);
  }
  #toolbar {
    position: fixed; left: 160px; top: 0; right: 0; height: 40px;
    background: rgb(48, 48, 48);
  }
  #menu {
    position: fixed; left: 220px; top: 100px; width: 200px; height: 160px;
    background: rgb(224, 32, 32);
    display: none;
  }
  #menu.open { display: block; }
</style>
<div id="sidebar"></div>
<div id="toolbar"></div>
<div id="menu"></div>
<script>
  window.parentClicks = [];
  addEventListener('mousedown', e => window.parentClicks.push([e.target.id || 'body', Math.round(e.clientX), Math.round(e.clientY)]), true);
  window.setMenuOpen = open => {
    document.getElementById('menu').classList.toggle('open', open);
  };
</script>"""

GUEST_PAGE = b"""<!DOCTYPE html><title>guest</title>
<style>
  html, body {
    margin: 0; width: 100%; height: 100%;
    background: rgb(0, 200, 83);
  }
</style>
<div id="guest-root" style="width:100%;height:2400px"></div>
<script>
  window.guestClicks = [];
  window.guestMoves = 0;
  addEventListener('mousedown', e => window.guestClicks.push([Math.round(e.clientX), Math.round(e.clientY)]), true);
  addEventListener('mousemove', () => { window.guestMoves += 1; }, true);
</script>"""


def loaded(view, url):
    loads = []
    view.on_load(lambda phase, u: loads.append((phase, u)))
    wait(lambda: (zebkit.LOAD_FINISHED, url) in loads, 15)
    return wait(lambda: ev(view, "location.href + ' ' + document.readyState") == url + " complete", 15)


class X11Helper:
    def __init__(self):
        self.x = C.CDLL("libX11.so.6")
        self.xtst = C.CDLL("libXtst.so.6")
        self.x.XOpenDisplay.argtypes = [C.c_char_p]
        self.x.XOpenDisplay.restype = C.c_void_p
        self.x.XDefaultRootWindow.argtypes = [C.c_void_p]
        self.x.XDefaultRootWindow.restype = C.c_ulong
        self.x.XTranslateCoordinates.argtypes = [
            C.c_void_p, C.c_ulong, C.c_ulong, C.c_int, C.c_int,
            C.POINTER(C.c_int), C.POINTER(C.c_int), C.POINTER(C.c_ulong),
        ]
        self.x.XGetImage.argtypes = [
            C.c_void_p, C.c_ulong, C.c_int, C.c_int, C.c_uint, C.c_uint, C.c_ulong, C.c_int,
        ]
        self.x.XGetImage.restype = C.c_void_p
        self.x.XGetPixel.argtypes = [C.c_void_p, C.c_int, C.c_int]
        self.x.XGetPixel.restype = C.c_ulong
        self.x.XDestroyImage.argtypes = [C.c_void_p]
        self.x.XSync.argtypes = [C.c_void_p, C.c_int]
        self.x.XFlush.argtypes = [C.c_void_p]
        self.x.XCloseDisplay.argtypes = [C.c_void_p]
        self.xtst.XTestFakeMotionEvent.argtypes = [C.c_void_p, C.c_int, C.c_int, C.c_int, C.c_ulong]
        self.xtst.XTestFakeButtonEvent.argtypes = [C.c_void_p, C.c_uint, C.c_int, C.c_ulong]

        disp_name = os.environ.get("DISPLAY")
        self.display = self.x.XOpenDisplay(disp_name.encode() if disp_name else None)
        if not self.display:
            raise RuntimeError("Cannot open X11 display: %r" % (disp_name,))
        self.root = self.x.XDefaultRootWindow(self.display)

    def window_origin(self, win):
        rx, ry, child = C.c_int(), C.c_int(), C.c_ulong()
        self.x.XTranslateCoordinates(
            self.display, win, self.root, 0, 0, C.byref(rx), C.byref(ry), C.byref(child),
        )
        return rx.value, ry.value

    def sample_rgb(self, win, x, y):
        self.x.XSync(self.display, 0)
        ZPixmap = 2
        AllPlanes = 0xFFFFFFFF
        img = self.x.XGetImage(self.display, win, x, y, 1, 1, AllPlanes, ZPixmap)
        if not img:
            return None
        try:
            pixel = self.x.XGetPixel(img, 0, 0)
            return ((pixel >> 16) & 0xFF, (pixel >> 8) & 0xFF, pixel & 0xFF)
        finally:
            self.x.XDestroyImage(img)

    def click(self, win, x, y):
        ox, oy = self.window_origin(win)
        self.xtst.XTestFakeMotionEvent(self.display, -1, ox + x, oy + y, 0)
        self.xtst.XTestFakeButtonEvent(self.display, 1, 1, 0)
        self.xtst.XTestFakeButtonEvent(self.display, 1, 0, 0)
        self.x.XFlush(self.display)

    def wheel_down(self, win, x, y, notches=3):
        ox, oy = self.window_origin(win)
        self.xtst.XTestFakeMotionEvent(self.display, -1, ox + x, oy + y, 0)
        for _ in range(notches):
            self.xtst.XTestFakeButtonEvent(self.display, 5, 1, 0)
            self.xtst.XTestFakeButtonEvent(self.display, 5, 0, 0)
        self.x.XFlush(self.display)

    def close(self):
        if self.display:
            self.x.XCloseDisplay(self.display)
            self.display = None


def close_to(rgb, expected, tol=16):
    if rgb is None:
        return False
    return all(abs(a - b) <= tol for a, b in zip(rgb, expected))


def main():
    if not os.environ.get("DISPLAY"):
        # Spin up a private Xvfb if not already inside one.
        server = subprocess.Popen(
            ["Xvfb", "-displayfd", "1", "-screen", "0", "1280x900x24", "-nolisten", "tcp"],
            stdout=subprocess.PIPE, stderr=subprocess.DEVNULL, text=True,
        )
        disp = ":" + server.stdout.readline().strip()
        os.environ["DISPLAY"] = disp
    else:
        server = None

    x11 = None
    parent_srv = Server(PARENT_PAGE)
    guest_srv = Server(GUEST_PAGE)
    try:
        if zebkit.init(["underlay-attach", "--disable-gpu-sandbox", *sys.argv[1:]]) != 0:
            print("FAIL zebkit.init()")
            return 1
        try:
            parent_url = parent_srv.base + "/parent"
            guest_url = guest_srv.base + "/guest"
            parent = zebkit.View(
                parent_url, 640, 480,
                options={"title": "Underlay Parent", "background": "#203040", "frame": "none", "x": 40, "y": 40},
            )
            loaded(parent, parent_url)

            guest = zebkit.View(
                guest_url, 480, 440,
                options={"show": False, "attachedOrder": "below"},
            )
            loaded(guest, guest_url)
            guest.attach(parent, 160, 40, 480, 440)
            guest.set_visible(True)

            nw = parent.native_window()
            win = nw["handle"] if isinstance(nw, dict) else nw
            if not win:
                found = x11_window("Underlay Parent")
                win = int(found) if found else None
            check(win is not None, "parent window has an X11 id", (nw, win))
            x11 = X11Helper()
            pump(0.3)

            # Wait for both surfaces to present.
            check(
                wait(lambda: close_to(x11.sample_rgb(win, 500, 300), (0, 200, 83)), 8),
                "live guest green shines through parent transparent hole",
                x11.sample_rgb(win, 500, 300),
            )
            check(
                close_to(x11.sample_rgb(win, 50, 200), (32, 48, 64)),
                "parent sidebar paints opaque above underlay",
                x11.sample_rgb(win, 50, 200),
            )
            check(
                close_to(x11.sample_rgb(win, 300, 15), (48, 48, 48)),
                "parent toolbar paints opaque above underlay",
                x11.sample_rgb(win, 300, 15),
            )

            # Open parent menu ON TOP of the live guest WITHOUT hiding the guest.
            ev(parent, "window.setMenuOpen(true)")
            parent.set_window({"overlayRegions": [{"x": 220, "y": 100, "width": 200, "height": 160}]})
            check(
                wait(lambda: close_to(x11.sample_rgb(win, 300, 180), (224, 32, 32)), 5),
                "parent red menu composites directly ON TOP of live guest",
                x11.sample_rgb(win, 300, 180),
            )
            check(
                close_to(x11.sample_rgb(win, 500, 300), (0, 200, 83)),
                "live guest stays visible around the open menu (no hide, no white flash)",
                x11.sample_rgb(win, 500, 300),
            )

            # Hit-testing while menu is open:
            # 1) Inside overlayRegion (300, 180) -> hits parent #menu, NOT guest.
            x11.click(win, 300, 180)
            check(
                wait(lambda: len(ev(parent, "window.parentClicks")) >= 1, 5),
                "click inside overlayRegion hits parent menu",
                ev(parent, "window.parentClicks"),
            )
            pump(0.15)
            check(
                ev(parent, "window.parentClicks[window.parentClicks.length - 1][0]") == "menu",
                "parent received click on #menu element",
                ev(parent, "window.parentClicks"),
            )
            check(
                len(ev(guest, "window.guestClicks")) == 0,
                "click inside overlayRegion does NOT leak to underlay guest",
                ev(guest, "window.guestClicks"),
            )

            # 2) Outside overlayRegion (500, 300) -> passes natively through to guest!
            parent_before = len(ev(parent, "window.parentClicks"))
            x11.click(win, 500, 300)
            check(
                wait(lambda: len(ev(guest, "window.guestClicks")) >= 1, 5),
                "click outside overlayRegion passes natively through to underlay guest",
                ev(guest, "window.guestClicks"),
            )
            pump(0.15)
            check(
                len(ev(parent, "window.parentClicks")) == parent_before,
                "guest click does NOT hit parent",
                ev(parent, "window.parentClicks"),
            )

            # 3) Hide & re-show guest: z-order must remain strictly BELOW parent menu!
            guest.set_visible(False)
            pump(0.2)
            guest.set_visible(True)
            check(
                wait(lambda: close_to(x11.sample_rgb(win, 500, 300), (0, 200, 83)), 5),
                "guest re-appears cleanly after set_visible(true)",
                x11.sample_rgb(win, 500, 300),
            )
            check(
                close_to(x11.sample_rgb(win, 300, 180), (224, 32, 32)),
                "parent menu STILL sits above guest after guest set_visible(false -> true)",
                x11.sample_rgb(win, 300, 180),
            )

            # 4) Close menu + clear overlayRegions -> (300, 180) returns to green guest & passes clicks through.
            ev(parent, "window.setMenuOpen(false)")
            parent.set_window({"overlayRegions": []})
            check(
                wait(lambda: close_to(x11.sample_rgb(win, 300, 180), (0, 200, 83)), 5),
                "closing menu immediately reveals live guest green at (300, 180)",
                x11.sample_rgb(win, 300, 180),
            )
            guest_before = len(ev(guest, "window.guestClicks"))
            x11.click(win, 300, 180)
            check(
                wait(lambda: len(ev(guest, "window.guestClicks")) > guest_before, 5),
                "after clearing overlayRegions, click at (300, 180) passes through to guest",
                ev(guest, "window.guestClicks"),
            )

            # 5) Mouse wheel over the underlay scrolls the live guest natively.
            x11.wheel_down(win, 500, 300, notches=4)
            check(
                wait(lambda: (ev(guest, "window.scrollY") or 0) > 0, 5),
                "mouse wheel over transparent hole scrolls underlay guest natively",
                ev(guest, "window.scrollY"),
            )
            check(
                (ev(guest, "window.guestMoves") or 0) > 0,
                "mouse hover/move events reach underlay guest natively",
                ev(guest, "window.guestMoves"),
            )

            # 6) Detaching the last underlay restores parent's opaque background.
            guest.embed_detach(restore_window=False)
            check(
                wait(lambda: close_to(x11.sample_rgb(win, 500, 300), (32, 48, 64)), 5),
                "detaching last underlay restores parent opaque background (#203040)",
                x11.sample_rgb(win, 500, 300),
            )
            # Re-attach underlay and switch order to "above" -> keeps parent opaque and overlay on top.
            guest.embed_attach(zebkit.EMBED_UNDERLAY, parent=parent, bounds=(160, 40, 480, 440), visible=True)
            check(
                wait(lambda: close_to(x11.sample_rgb(win, 500, 300), (0, 200, 83)), 5),
                "re-attaching underlay restores live guest rendering",
                x11.sample_rgb(win, 500, 300),
            )
            guest.set_window({"attachedOrder": "above"})
            pump(0.15)
            check(
                close_to(x11.sample_rgb(win, 500, 300), (0, 200, 83))
                and close_to(x11.sample_rgb(win, 50, 200), (32, 48, 64)),
                "switching attachedOrder to above keeps guest visible and sidebar intact",
                (x11.sample_rgb(win, 500, 300), x11.sample_rgb(win, 50, 200)),
            )
            guest.embed_detach(restore_window=False)
            check(
                wait(lambda: close_to(x11.sample_rgb(win, 500, 300), (32, 48, 64)), 5),
                "detaching overlay after order flip leaves parent opaque background intact",
                x11.sample_rgb(win, 500, 300),
            )

            guest.close()
            parent.close()
        finally:
            zebkit.shutdown()
    finally:
        parent_srv.close()
        guest_srv.close()
        if x11:
            x11.close()
        if server:
            server.terminate()
    return finish()


if __name__ == "__main__":
    sys.exit(main())
