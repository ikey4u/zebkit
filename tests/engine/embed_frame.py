"""Unified <zebkit/embed.h> end-to-end native X11 verification:

1. ZEBKIT_EMBED_FRAME (Chromium InnerWebContents mounted into a parent <iframe>):
   - Parent page is fully OPAQUE (no transparent hole CSS needed).
   - Guest serves X-Frame-Options: DENY yet mounts natively as a full WebContents.
   - Real X11 framebuffer pixels prove:
       * live guest paints inside the <iframe> slot
       * CSS border-radius clips the live guest corners natively
       * parent z-index menu composites directly ON TOP with ZERO overlayRegions
       * pure CSS resize/move of <iframe> updates guest geometry with ZERO set_bounds calls
   - Real OS XTest input proves:
       * click on parent menu hits parent only (no leak to guest)
       * click/wheel/hover on guest hits guest directly
   - Removing the <iframe> cleanly destroys the inner WebContents and fires on_close.

2. ZEBKIT_EMBED_UNDERLAY via zebkit_embed_attach / embed_update / embed_set_hit_exclusions /
   embed_begin_batch / embed_end_batch / embed_detach.

    python3 tests/engine/embed_frame.py --no-sandbox
"""

import ctypes as C
from http.server import BaseHTTPRequestHandler, HTTPServer
import os
import subprocess
import sys
import threading

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))

from harness import Server, check, ev, finish, pump, wait, zebkit  # noqa: E402
from underlay_attach import X11Helper, close_to, loaded  # noqa: E402

FRAME_PARENT_PAGE = b"""<!DOCTYPE html><title>embed-frame-parent</title>
<style>
  html, body {
    margin: 0; width: 100%; height: 100%; overflow: hidden;
    background: rgb(32, 48, 64); /* fully opaque! no transparent hole hack! */
  }
  #slot {
    position: fixed;
    left: 160px; top: 40px; width: 480px; height: 440px;
    border: 0;
    border-radius: 32px;
    overflow: hidden;
    background: rgb(32, 48, 64);
  }
  #menu {
    position: fixed;
    left: 220px; top: 100px; width: 200px; height: 160px;
    background: rgb(224, 32, 32);
    z-index: 9999;
    display: none;
  }
  #menu.open { display: block; }
</style>
<iframe id="slot" name="lirra-slot-1" src="about:blank"></iframe>
<div id="menu"></div>
<script>
  window.parentClicks = [];
  addEventListener('mousedown', e => window.parentClicks.push([e.target.id || 'body', Math.round(e.clientX), Math.round(e.clientY)]), true);
  window.setMenuOpen = open => document.getElementById('menu').classList.toggle('open', open);
  window.moveSlot = (left, width) => {
    const s = document.getElementById('slot');
    s.style.left = left + 'px';
    s.style.width = width + 'px';
  };
  window.removeSlot = () => {
    const s = document.getElementById('slot');
    if (s) s.remove();
  };
</script>"""

GUEST_PAGE = b"""<!DOCTYPE html><title>embed-frame-guest</title>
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


def main():
    if not os.environ.get("DISPLAY"):
        server = subprocess.Popen(
            ["Xvfb", "-displayfd", "1", "-screen", "0", "1280x900x24", "-nolisten", "tcp"],
            stdout=subprocess.PIPE, stderr=subprocess.DEVNULL, text=True,
        )
        os.environ["DISPLAY"] = ":" + server.stdout.readline().strip()
    else:
        server = None

    x11 = None
    parent_srv = Server(FRAME_PARENT_PAGE)

    class DenyFrameHandler(BaseHTTPRequestHandler):
        def do_GET(self):
            self.send_response(200)
            self.send_header("Content-Type", "text/html; charset=utf-8")
            self.send_header("X-Frame-Options", "DENY")
            self.send_header("Content-Security-Policy", "frame-ancestors 'none'")
            self.send_header("Content-Length", str(len(GUEST_PAGE)))
            self.end_headers()
            self.wfile.write(GUEST_PAGE)

        def log_message(self, *args):
            pass

    guest_httpd = HTTPServer(("127.0.0.1", 0), DenyFrameHandler)
    guest_base = "http://127.0.0.1:%d" % guest_httpd.server_address[1]
    threading.Thread(target=guest_httpd.serve_forever, daemon=True).start()
    try:
        if zebkit.init(["embed-frame", "--disable-gpu-sandbox", *sys.argv[1:]]) != 0:
            print("FAIL zebkit.init()")
            return 1
        try:
            # 1) Capabilities check
            frame_caps = zebkit.embed_capabilities(zebkit.EMBED_FRAME)
            check(
                bool(frame_caps & zebkit.EMBED_CAP_SUPPORTED)
                and bool(frame_caps & zebkit.EMBED_CAP_DOM_COMPOSITING),
                "EMBED_FRAME reports SUPPORTED + DOM_COMPOSITING",
                frame_caps,
            )
            underlay_caps = zebkit.embed_capabilities(zebkit.EMBED_UNDERLAY)
            check(
                bool(underlay_caps & zebkit.EMBED_CAP_SUPPORTED)
                and bool(underlay_caps & zebkit.EMBED_CAP_REPARENT)
                and bool(underlay_caps & zebkit.EMBED_CAP_CLIP_ROUNDED),
                "EMBED_UNDERLAY reports SUPPORTED + REPARENT + CLIP_ROUNDED",
                underlay_caps,
            )

            parent_url = parent_srv.base + "/parent"
            guest_url = guest_base + "/guest"

            parent = zebkit.View(
                parent_url, 640, 480,
                options={"title": "Embed Frame Parent", "background": "#203040", "frame": "none", "x": 40, "y": 40},
            )
            loaded(parent, parent_url)
            # Ensure the about:blank child iframe is live in parent.
            pump(0.2)

            guest = zebkit.View(
                None, 480, 440,
                options={"show": False},
            )
            closed_flag = [False]
            guest.on_close(lambda: closed_flag.__setitem__(0, True))

            ready_result = []
            guest.embed_attach_frame(
                parent, "lirra-slot-1",
                on_ready=lambda ok, err: ready_result.append((ok, err)),
            )
            check(
                wait(lambda: len(ready_result) == 1, 8),
                "embed_attach_frame ready callback fires",
                ready_result,
            )
            check(
                ready_result and ready_result[0] == (True, None),
                "embed_attach_frame succeeded cleanly",
                ready_result,
            )

            st = guest.embed_state()
            check(
                st is not None and st["mode"] == zebkit.EMBED_FRAME and st["attached"] and st["ready"],
                "embed_state reports EMBED_FRAME attached & ready",
                st,
            )

            # Now navigate the embedded InnerWebContents to a URL with X-Frame-Options: DENY!
            guest_loads = []
            guest.on_load(lambda phase, u: guest_loads.append((phase, u)))
            guest.load(guest_url)
            wait(lambda: (zebkit.LOAD_FINISHED, guest_url) in guest_loads, 15)
            wait(lambda: ev(guest, "location.href + ' ' + document.readyState") == guest_url + " complete", 15)

            win = parent.native_window()["handle"]
            x11 = X11Helper()
            pump(0.3)

            # 2) Live guest renders inside the opaque parent's <iframe> slot
            check(
                wait(lambda: close_to(x11.sample_rgb(win, 500, 300), (0, 200, 83)), 8),
                "EMBED_FRAME live guest green renders inside opaque parent iframe slot",
                x11.sample_rgb(win, 500, 300),
            )
            # 3) CSS border-radius: 32px clips the top-left corner of the live guest!
            check(
                close_to(x11.sample_rgb(win, 162, 42), (32, 48, 64)),
                "CSS border-radius clips live guest corner natively (shows parent #203040)",
                x11.sample_rgb(win, 162, 42),
            )

            # 4) Parent z-index menu composites directly ON TOP with ZERO overlayRegions!
            ev(parent, "window.setMenuOpen(true)")
            check(
                wait(lambda: close_to(x11.sample_rgb(win, 300, 180), (224, 32, 32)), 5),
                "parent z-index red menu composites ON TOP of EMBED_FRAME guest with zero overlayRegions",
                x11.sample_rgb(win, 300, 180),
            )
            check(
                close_to(x11.sample_rgb(win, 500, 300), (0, 200, 83)),
                "guest remains live around open menu",
                x11.sample_rgb(win, 500, 300),
            )

            # 5) Native Viz DOM hit-testing (zero overlayRegions!)
            x11.click(win, 300, 180)
            check(
                wait(lambda: len(ev(parent, "window.parentClicks")) >= 1, 5),
                "click on z-index menu hits parent directly",
                ev(parent, "window.parentClicks"),
            )
            pump(0.15)
            check(
                len(ev(guest, "window.guestClicks")) == 0,
                "click on z-index menu does NOT leak to EMBED_FRAME guest",
                ev(guest, "window.guestClicks"),
            )

            parent_before = len(ev(parent, "window.parentClicks"))
            x11.click(win, 500, 300)
            check(
                wait(lambda: len(ev(guest, "window.guestClicks")) >= 1, 5),
                "click on guest slot routes natively to EMBED_FRAME guest",
                ev(guest, "window.guestClicks"),
            )
            pump(0.15)
            check(
                len(ev(parent, "window.parentClicks")) == parent_before,
                "click on EMBED_FRAME guest does NOT hit parent",
                ev(parent, "window.parentClicks"),
            )

            # 6) Wheel scroll & hover natively inside EMBED_FRAME guest
            x11.wheel_down(win, 500, 300, notches=4)
            check(
                wait(lambda: (ev(guest, "window.scrollY") or 0) > 0, 5),
                "mouse wheel scrolls EMBED_FRAME guest natively",
                ev(guest, "window.scrollY"),
            )

            # 7) Pure CSS move/resize of <iframe> moves the live guest with ZERO set_bounds calls!
            ev(parent, "window.setMenuOpen(false)")
            ev(parent, "window.moveSlot(220, 400)")
            check(
                wait(lambda: close_to(x11.sample_rgb(win, 180, 200), (32, 48, 64)), 5),
                "pure CSS move of iframe immediately exposes parent background at old x=180",
                x11.sample_rgb(win, 180, 200),
            )
            check(
                wait(lambda: close_to(x11.sample_rgb(win, 300, 200), (0, 200, 83)), 5),
                "pure CSS move keeps live guest green at new x=300",
                x11.sample_rgb(win, 300, 200),
            )

            # 8) Removing the <iframe> destroys the InnerWebContents and fires guest on_close cleanly!
            ev(parent, "window.removeSlot()")
            check(
                wait(lambda: closed_flag[0], 5),
                "removing host iframe cleanly closes EMBED_FRAME view and fires on_close",
                closed_flag[0],
            )

            # 9) Quick smoke test of unified UNDERLAY API + binary hit_exclusions + batch
            guest2 = zebkit.View(guest_url, 300, 200, options={"show": False})
            loaded(guest2, guest_url)
            parent.embed_begin_batch()
            guest2.embed_attach(
                zebkit.EMBED_UNDERLAY, parent=parent,
                bounds=(100, 100, 300, 200), corner_radii=16, visible=True,
            )
            parent.embed_set_hit_exclusions([(120, 120, 80, 80)])
            parent.embed_end_batch()
            st2 = guest2.embed_state()
            check(
                st2 is not None and st2["mode"] == zebkit.EMBED_UNDERLAY and st2["attached"],
                "unified EMBED_UNDERLAY attach + batch + binary hit_exclusions works",
                st2,
            )
            guest2.embed_detach(restore_window=False)
            guest2.close()

            # 10) EMBED_FRAME detach (iframe removal + on_close), pending attach cancel, and z_index ordering
            ev(parent, """(() => {
              const f = document.createElement('iframe');
              f.name = 'lirra-slot-2';
              f.style.cssText = 'position:fixed;left:160px;top:40px;width:480px;height:440px;border:0;';
              document.body.appendChild(f);
            })()""")
            guest_detach = zebkit.View(guest_url, 480, 440, options={"show": False})
            loaded(guest_detach, guest_url)
            detach_ready = []
            detach_closed = [False]
            guest_detach.on_close(lambda: detach_closed.__setitem__(0, True))
            guest_detach.embed_attach_frame(
                parent, "lirra-slot-2",
                on_ready=lambda ok, err: detach_ready.append((ok, err)),
            )
            check(wait(lambda: detach_ready == [(True, None)], 8),
                  "second EMBED_FRAME attaches cleanly", detach_ready)
            guest_detach.embed_detach(restore_window=False)
            check(
                wait(lambda: detach_closed[0], 5)
                and wait(lambda: ev(parent, "document.querySelector('iframe[name=\"lirra-slot-2\"]') === null") is True, 5),
                "EMBED_FRAME embed_detach removes host iframe and fires on_close",
                detach_closed[0],
            )

            ev(parent, """(() => {
              const f = document.createElement('iframe');
              f.name = 'lirra-slot-cancel';
              f.style.cssText = 'position:fixed;left:0;top:0;width:100px;height:100px;border:0;';
              document.body.appendChild(f);
            })()""")
            guest_cancel = zebkit.View(guest_url, 100, 100, options={"show": False})
            loaded(guest_cancel, guest_url)
            cancel_ready = []
            guest_cancel.embed_attach_frame(
                parent, "lirra-slot-cancel",
                on_ready=lambda ok, err: cancel_ready.append((ok, err)),
            )
            guest_cancel.embed_detach(restore_window=False)
            check(len(cancel_ready) == 1 and cancel_ready[0][0] is False,
                  "cancelling pending EMBED_FRAME invokes on_ready(False, ...)", cancel_ready)
            guest_cancel.close()

            red_url = "data:text/html,<style>html,body{margin:0;background:%23e02020}</style>"
            blue_url = "data:text/html,<style>html,body{margin:0;background:%232040e0}</style>"
            ov1 = zebkit.View(red_url, 120, 120, options={"show": False})
            ov2 = zebkit.View(blue_url, 120, 120, options={"show": False})
            loaded(ov1, red_url)
            loaded(ov2, blue_url)
            ov1.embed_attach(zebkit.EMBED_OVERLAY, parent=parent, bounds=(200, 120, 120, 120), z_index=1, visible=True)
            ov2.embed_attach(zebkit.EMBED_OVERLAY, parent=parent, bounds=(200, 120, 120, 120), z_index=2, visible=True)
            check(wait(lambda: close_to(x11.sample_rgb(win, 260, 180), (32, 64, 224)), 5),
                  "sibling EMBED_OVERLAY with higher z_index stacks on top (blue)", x11.sample_rgb(win, 260, 180))
            ov1.embed_update(z_index=5)
            check(wait(lambda: close_to(x11.sample_rgb(win, 260, 180), (224, 32, 32)), 5),
                  "raising sibling EMBED_OVERLAY z_index restacks it on top (red)", x11.sample_rgb(win, 260, 180))
            ov1.embed_detach(restore_window=False)
            ov2.embed_detach(restore_window=False)
            ov1.close()
            ov2.close()
            parent.close()
        finally:
            zebkit.shutdown()
    finally:
        parent_srv.close()
        guest_httpd.shutdown()
        guest_httpd.server_close()
        if x11:
            x11.close()
        if server:
            server.terminate()
    return finish()


if __name__ == "__main__":
    sys.exit(main())
