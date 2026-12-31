"""Embedded OS shortcuts, context menus, and focus without stray windows under Xvfb:

1. ZEBKIT_EMBED_FRAME (guest created hidden {width:0,height:0,show:false},
   mounted at #slot offset left=160, top=40):
   - guest.focus() focuses the frame without popping any extra X11 window.
   - Real xdotool Ctrl+A, Ctrl+C, Ctrl+V, Ctrl+X, Ctrl+Z, Ctrl+Shift+Z edit DOM.
   - App menu accelerator (zebkit.app_set_menu) fires while guest is focused.
   - Right-click context menu:
     * unfocused non-editable selection Copy works via context_menu_run("copy")
     * editable menu includes pasteAndMatchStyle and runs it
     * default native context menu opens near parent_origin + (240, 100) with
       no double-offsetting.

2. ZEBKIT_EMBED_UNDERLAY (bounds=(160, 40, 480, 440)):
   - guest.focus() pops no extra X11 window.
   - Real xdotool Ctrl+A/C/V/X/Z work.
   - Right-click context menu opens near parent_origin + (240, 100).

3. ZEBKIT_EMBED_OVERLAY (bounds=(160, 40, 480, 440)):
   - guest.focus() pops no extra X11 window.
   - Real xdotool Ctrl+A/C/V/X/Z work.
   - Right-click context menu opens cleanly.

4. ZEBKIT_EMBED_NATIVE (Xlib host window, bounds=(160, 40, 480, 440)):
   - guest.focus() pops no extra X11 window and focuses guest.
   - Real xdotool Ctrl+A/C/V/X/Z work.
   - App menu accelerator fires while native-embedded guest is focused.
   - Right-click default context menu opens near host_origin + (240, 100).

    python3 tests/engine/embed_shortcuts.py --no-sandbox
"""

import ctypes as C
import os
import shutil
import subprocess
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)

from harness import (Server, check, ev, finish, must_wait, pump, wait, x11_focused,  # noqa: E402
                     x11_new_window, x11_window, x11_windows, xdotool, zebkit)

FRAME_PARENT_HTML = b"""<!DOCTYPE html><title>embed-shortcuts-frame-parent</title>
<style>
  html, body { margin: 0; width: 100%; height: 100%; overflow: hidden; background: #1e293b; }
  #slot { position: fixed; left: 160px; top: 40px; width: 480px; height: 440px; border: 0; }
</style>
<iframe id="slot" name="slot" src="about:blank"></iframe>
"""

BLANK_PARENT_HTML = b"""<!DOCTYPE html><title>embed-shortcuts-parent</title>
<style>
  html, body { margin: 0; width: 100%; height: 100%; overflow: hidden; background: transparent !important; }
  #bar { position: fixed; left: 0; top: 0; right: 0; height: 40px; background: #334155; }
</style>
<div id="bar"></div>
"""

OPAQUE_PARENT_HTML = b"""<!DOCTYPE html><title>embed-shortcuts-overlay-parent</title>
<style>
  html, body { margin: 0; width: 100%; height: 100%; overflow: hidden; background: #0f172a; }
</style>
"""

GUEST_HTML = b"""<!DOCTYPE html><title>embed-shortcuts-guest</title>
<style>
  html, body { margin: 0; width: 100%; height: 100%; background: #ffffff; font: 14px sans-serif; }
  #inp { position: fixed; left: 20px; top: 20px; width: 220px; height: 28px; }
  #area { position: fixed; left: 20px; top: 70px; width: 220px; height: 40px; }
  #plain { position: fixed; left: 20px; top: 130px; width: 220px; height: 30px; user-select: text; }
  #menu-spot { position: fixed; left: 20px; top: 180px; width: 200px; height: 120px; background: #e2e8f0; }
</style>
<input id="inp" value="alpha-text">
<textarea id="area"></textarea>
<div id="plain">plain-selection-copy</div>
<div id="menu-spot">right-click-here</div>
<script>
  window.focusPlain = () => {
    const inp = document.getElementById('inp');
    const area = document.getElementById('area');
    inp.blur();
    area.blur();
    window.focus();
    const el = document.getElementById('plain');
    const range = document.createRange();
    range.selectNodeContents(el);
    const sel = window.getSelection();
    sel.removeAllRanges();
    sel.addRange(range);
    return sel.toString();
  };
</script>
"""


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
    x11.XTranslateCoordinates.argtypes = [
        C.c_void_p, C.c_ulong, C.c_ulong, C.c_int, C.c_int,
        C.POINTER(C.c_int), C.POINTER(C.c_int), C.POINTER(C.c_ulong),
    ]
    x11.XCloseDisplay.argtypes = [C.c_void_p]
    return x11


def win_root_origin(x11, display, win_id):
    root = x11.XDefaultRootWindow(display)
    rx, ry, child = C.c_int(), C.c_int(), C.c_ulong()
    x11.XTranslateCoordinates(display, int(win_id), root, 0, 0, C.byref(rx), C.byref(ry), C.byref(child))
    return rx.value, ry.value


def wait_load(view, url):
    # Navigation starts before this helper runs and may have finished already.
    must_wait(lambda: ev(view, "location.href + ' ' + document.readyState") == url + " complete", url)


def test_editing_shortcuts(label, view):
    ev(view, "document.getElementById('area').value = ''; "
             "const i = document.getElementById('inp'); i.value = 'alpha-text'; i.focus(); 1")
    wait(lambda: ev(view, "document.activeElement && document.activeElement.id") == "inp", 5)

    # Select all + Copy from #inp, then Paste into #area.
    xdotool("key", "ctrl+a", seconds=10)
    xdotool("key", "ctrl+c", seconds=10)
    pump(0.1)
    ev(view, "document.getElementById('area').focus(); 1")
    wait(lambda: ev(view, "document.activeElement && document.activeElement.id") == "area", 5)
    xdotool("key", "ctrl+v", seconds=10)
    wait(lambda: ev(view, "document.getElementById('area').value") == "alpha-text", 5)
    check(ev(view, "document.getElementById('area').value") == "alpha-text",
          f"{label}: Ctrl+A / Ctrl+C / Ctrl+V copied input into textarea",
          ev(view, "document.getElementById('area').value"))

    # Cut (#area -> empty), Undo (restores 'alpha-text'), Redo (empty), Paste to confirm cut clipboard.
    xdotool("key", "ctrl+a", seconds=10)
    xdotool("key", "ctrl+x", seconds=10)
    wait(lambda: ev(view, "document.getElementById('area').value") == "", 5)
    check(ev(view, "document.getElementById('area').value") == "",
          f"{label}: Ctrl+X cut textarea contents",
          ev(view, "document.getElementById('area').value"))

    xdotool("key", "ctrl+z", seconds=10)
    wait(lambda: ev(view, "document.getElementById('area').value") == "alpha-text", 5)
    check(ev(view, "document.getElementById('area').value") == "alpha-text",
          f"{label}: Ctrl+Z undid cut",
          ev(view, "document.getElementById('area').value"))

    xdotool("key", "ctrl+shift+z", seconds=10)
    wait(lambda: ev(view, "document.getElementById('area').value") == "", 5)
    check(ev(view, "document.getElementById('area').value") == "",
          f"{label}: Ctrl+Shift+Z redid cut",
          ev(view, "document.getElementById('area').value"))


def test_default_menu_position(label, x11, display, host_win, click_x, click_y):
    before = x11_windows()
    xdotool("mousemove", "--window", str(host_win), str(click_x), str(click_y), "click", "3", seconds=10)
    menu = x11_new_window(before, seconds=5)
    check(menu is not None, f"{label}: right-click opened default native context menu", menu)
    if menu is not None:
        hx, hy = win_root_origin(x11, display, host_win)
        mx, my = win_root_origin(x11, display, menu)
        dx = abs((mx - hx) - click_x)
        dy = abs((my - hy) - click_y)
        check(dx <= 40 and dy <= 40,
              f"{label}: native context menu position matches click without double-offset",
              {"menu_rel": (mx - hx, my - hy), "clicked": (click_x, click_y)})
        xdotool("key", "Escape", seconds=10)
        wait(lambda: menu not in x11_windows(), 5)


def main():
    xvfb = None
    if not os.environ.get("DISPLAY"):
        xvfb = subprocess.Popen(
            ["Xvfb", "-displayfd", "1", "-screen", "0", "1600x1000x24", "-nolisten", "tcp"],
            stdout=subprocess.PIPE, stderr=subprocess.DEVNULL, text=True,
        )
        os.environ["DISPLAY"] = ":" + xvfb.stdout.readline().strip()

    if not shutil.which("xdotool"):
        print("FAIL xdotool is required for embed_shortcuts test")
        if xvfb:
            xvfb.terminate()
        return 1

    srv = Server({
        "/frame-parent": FRAME_PARENT_HTML,
        "/underlay-parent": BLANK_PARENT_HTML,
        "/overlay-parent": OPAQUE_PARENT_HTML,
        "/guest": GUEST_HTML,
    })

    if zebkit.init(["embed-shortcuts", "--disable-gpu-sandbox", "--no-sandbox", *sys.argv[1:]]) != 0:
        print("FAIL zebkit.init()")
        srv.close()
        if xvfb:
            xvfb.terminate()
        return 1

    menu_hits = []
    zebkit.app_set_menu(
        [{"title": "Edit", "items": [{"title": "Quick", "id": "quick", "key": "k", "modifiers": ["shift"]}]}],
        menu_hits.append,
    )

    x11 = setup_xlib()
    display = x11.XOpenDisplay(None)
    host_win = None
    try:
        # ── 1. ZEBKIT_EMBED_FRAME ───────────────────────────────────────
        parent = zebkit.View(srv.base + "/frame-parent", 900, 620)
        wait_load(parent, srv.base + "/frame-parent")
        pwin = x11_window("embed-shortcuts-frame-parent")
        check(pwin is not None, "frame: parent X11 window mapped", pwin)
        # Finish the host's initial activation before transferring focus to
        # the guest. A late activation would otherwise take focus back.
        parent.focus()
        must_wait(lambda: ev(parent, "document.hasFocus()") is True, "active frame parent", 5)

        guest = zebkit.View(options={"width": 0, "height": 0, "show": False})
        guest.load(srv.base + "/guest")
        wait_load(guest, srv.base + "/guest")
        attached = []
        guest.embed_attach_frame(parent, "slot", lambda ok, err: attached.append((ok, err)))
        wait(lambda: attached, 15)
        check(attached and attached[0][0], "frame: embed_attach_frame succeeded", attached)
        must_wait(lambda: ev(guest, "document.visibilityState") == "visible", "visible guest", 5)
        # Let the attached frame reach the compositor before directing input to it.
        must_wait(lambda: ev(guest, "new Promise(r => requestAnimationFrame(() => r(true)))", 2) is True,
                  "the attached frame's first paint", 5)

        wins_before_focus = x11_windows()
        guest.focus()
        check(x11_focused(pwin) and wait(lambda: ev(guest, "document.hasFocus()") is True, 5)
              and x11_windows() == wins_before_focus,
              "frame: view.focus() focused guest without opening stray X11 windows",
              (ev(guest, "document.hasFocus()"), len(x11_windows() - wins_before_focus)))

        test_editing_shortcuts("frame", guest)

        # App menu shortcut while frame-embedded guest is focused.
        menu_hits.clear()
        ev(guest, "document.getElementById('inp').focus(); 1")
        wait(lambda: ev(guest, "document.activeElement && document.activeElement.id") == "inp", 5)
        xdotool("key", "ctrl+shift+k", seconds=10)
        wait(lambda: "quick" in menu_hits, 5)
        check("quick" in menu_hits, "frame: app menu Ctrl+Shift+K triggered from guest", menu_hits)

        # Context menu hook: non-editable unfocused selection Copy + editable pasteAndMatchStyle.
        menus = []
        guest.on_context_menu(menus.append)
        selected = ev(guest, "window.focusPlain()")
        check(selected == "plain-selection-copy", "frame: selected plain text", selected)
        # Slot is at (160, 40), #plain is at (20, 130) -> (240, 185).
        xdotool("mousemove", "--window", pwin, "240", "185", "click", "3", seconds=10)
        wait(lambda: len(menus) == 1, 5)
        plain_ids = [item.get("id") for item in menus[0]["items"]] if menus else []
        check("copy" in plain_ids, "frame: context menu offers Copy on non-editable selection", plain_ids)
        # Copy on a focused frame is dispatched to the renderer. Changing
        # focus to the textarea too early clears the selected range. An
        # unfocused frame can instead copy directly without a DOM event.
        ev(guest, "addEventListener('copy', () => window.copied = true, {once:true}); 1")
        guest.context_menu_run(menus[0]["menuId"], "copy")
        wait(lambda: ev(guest, "window.copied || !document.hasFocus()") is True, 5)

        # Clear #area and right-click #area (at slot 160,40 + area 20,70 -> 240,130).
        ev(guest, "const a = document.getElementById('area'); a.value = ''; a.focus(); 1")
        xdotool("mousemove", "--window", pwin, "240", "130", "click", "3", seconds=10)
        wait(lambda: len(menus) == 2, 5)
        area_ids = [item.get("id") for item in menus[1]["items"]] if len(menus) >= 2 else []
        check("pasteAndMatchStyle" in area_ids and "paste" in area_ids,
              "frame: editable context menu offers pasteAndMatchStyle", area_ids)
        guest.context_menu_run(menus[1]["menuId"], "pasteAndMatchStyle")
        wait(lambda: ev(guest, "document.getElementById('area').value") == "plain-selection-copy", 5)
        check(ev(guest, "document.getElementById('area').value") == "plain-selection-copy",
              "frame: non-editable Copy + pasteAndMatchStyle round-tripped text",
              ev(guest, "document.getElementById('area').value"))

        # Clear hook -> default native context menu pops at right coords (click 240, 260 in pwin).
        guest.on_context_menu(None)
        test_default_menu_position("frame", x11, display, pwin, 240, 260)

        guest.close()
        parent.close()

        # ── 2. ZEBKIT_EMBED_UNDERLAY ────────────────────────────────────
        uparent = zebkit.View(srv.base + "/underlay-parent", 900, 620, options={"background": "#00000000"})
        wait_load(uparent, srv.base + "/underlay-parent")
        uwin = x11_window("embed-shortcuts-parent")
        check(uwin is not None, "underlay: parent X11 window mapped", uwin)

        uguest = zebkit.View(options={"width": 0, "height": 0, "show": False})
        uguest.load(srv.base + "/guest")
        wait_load(uguest, srv.base + "/guest")
        uguest.embed_attach(zebkit.EMBED_UNDERLAY, parent=uparent, bounds=(160, 40, 480, 440), visible=True)
        wait(lambda: ev(uguest, "document.visibilityState") == "visible", 5)

        wins_before_focus = x11_windows()
        uguest.focus()
        check(x11_focused(uwin) and wait(lambda: ev(uguest, "document.hasFocus()") is True, 5)
              and x11_windows() == wins_before_focus,
              "underlay: view.focus() focused guest without opening stray X11 windows",
              (ev(uguest, "document.hasFocus()"), len(x11_windows() - wins_before_focus)))

        test_editing_shortcuts("underlay", uguest)
        test_default_menu_position("underlay", x11, display, uwin, 240, 260)

        uguest.close()
        uparent.close()

        # ── 3. ZEBKIT_EMBED_OVERLAY ─────────────────────────────────────
        oparent = zebkit.View(srv.base + "/overlay-parent", 900, 620)
        wait_load(oparent, srv.base + "/overlay-parent")
        owin = x11_window("embed-shortcuts-overlay-parent")
        check(owin is not None, "overlay: parent X11 window mapped", owin)

        oguest = zebkit.View(options={"width": 0, "height": 0, "show": False})
        oguest.load(srv.base + "/guest")
        wait_load(oguest, srv.base + "/guest")
        oguest.embed_attach(zebkit.EMBED_OVERLAY, parent=oparent, bounds=(160, 40, 480, 440), visible=True)
        wait(lambda: ev(oguest, "document.visibilityState") == "visible", 5)

        wins_before_focus = x11_windows()
        oguest.focus()
        check(x11_focused(owin) and wait(lambda: ev(oguest, "document.hasFocus()") is True, 5)
              and x11_windows() == wins_before_focus,
              "overlay: view.focus() focused guest without opening stray X11 windows",
              (ev(oguest, "document.hasFocus()"), len(x11_windows() - wins_before_focus)))

        test_editing_shortcuts("overlay", oguest)
        test_default_menu_position("overlay", x11, display, owin, 240, 260)

        oguest.close()
        oparent.close()

        # ── 4. ZEBKIT_EMBED_NATIVE ──────────────────────────────────────
        root_xid = x11.XDefaultRootWindow(display)
        host_win = x11.XCreateSimpleWindow(display, root_xid, 80, 80, 800, 600, 0, 0, 0x202020)
        x11.XMapWindow(display, host_win)
        x11.XSync(display, 0)
        wait(lambda: str(host_win) in x11_windows(), 5)

        nguest = zebkit.View(options={"width": 0, "height": 0, "show": False})
        nguest.load(srv.base + "/guest")
        wait_load(nguest, srv.base + "/guest")
        nguest.attach_native(host_win, 160, 40, 480, 440)
        wait(lambda: ev(nguest, "document.visibilityState") == "visible", 5)

        wins_before_focus = x11_windows()
        nguest.focus()
        wait(lambda: ev(nguest, "document.hasFocus()") is True, 5)
        check(x11_windows() == wins_before_focus and ev(nguest, "document.hasFocus()") is True,
              "native: view.focus() focused child without opening stray X11 windows",
              len(x11_windows() - wins_before_focus))

        test_editing_shortcuts("native", nguest)

        menu_hits.clear()
        ev(nguest, "document.getElementById('inp').focus(); 1")
        wait(lambda: ev(nguest, "document.activeElement && document.activeElement.id") == "inp", 5)
        xdotool("key", "ctrl+shift+k", seconds=10)
        wait(lambda: "quick" in menu_hits, 5)
        check("quick" in menu_hits, "native: app menu Ctrl+Shift+K triggered from guest", menu_hits)

        test_default_menu_position("native", x11, display, host_win, 240, 260)

        nguest.close()
    except Exception as error:  # noqa: BLE001
        check(False, "embed_shortcuts ran to completion", repr(error))
    finally:
        if host_win:
            x11.XDestroyWindow(display, host_win)
            x11.XSync(display, 0)
        if display:
            x11.XCloseDisplay(display)
        zebkit.shutdown()
        srv.close()
        if xvfb:
            xvfb.terminate()
    return finish()


if __name__ == "__main__":
    sys.exit(main())
