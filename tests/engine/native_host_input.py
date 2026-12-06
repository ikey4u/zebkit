"""Optional X11 integration: toolkit window input, observed through CDP.

    python3 tests/engine/native_host_input.py <gtk-host | qt-host | zebkit-winit-host> [engine switches...]

Uses a private Xvfb server; never sends input to the user's display. The host
prints its DevTools line and its web view's bounds (--print-bounds) on standard
output and error both, which is why it is not started with harness.Engine.

scripts/engine-test.sh runs it as native-host-input-<host> for each host it has
built, and skips it for one that is not; examples/native-host/README.md has the
commands for the GTK, Qt and winit hosts.
"""
import ctypes as C
import os
from pathlib import Path
import re
import subprocess
import sys
import tempfile
import time

sys.path.insert(0, str(Path(__file__).resolve().parent))
from harness import Cdp, check, finish  # noqa: E402

WHAT = 'native toolkit X11 input: focus, typing, backspace, button, select popup'


def main():
    x = C.CDLL('libX11.so.6')
    test = C.CDLL('libXtst.so.6')
    x.XOpenDisplay.argtypes = [C.c_char_p]
    x.XOpenDisplay.restype = C.c_void_p
    x.XDefaultRootWindow.argtypes = [C.c_void_p]
    x.XDefaultRootWindow.restype = C.c_ulong
    x.XQueryTree.argtypes = [C.c_void_p, C.c_ulong, C.POINTER(C.c_ulong), C.POINTER(C.c_ulong),
                            C.POINTER(C.POINTER(C.c_ulong)), C.POINTER(C.c_uint)]
    x.XInternAtom.argtypes = [C.c_void_p, C.c_char_p, C.c_int]
    x.XInternAtom.restype = C.c_ulong
    x.XGetWindowProperty.argtypes = [C.c_void_p, C.c_ulong, C.c_ulong, C.c_long, C.c_long, C.c_int, C.c_ulong,
                                     C.POINTER(C.c_ulong), C.POINTER(C.c_int), C.POINTER(C.c_ulong),
                                     C.POINTER(C.c_ulong), C.POINTER(C.POINTER(C.c_ubyte))]
    x.XFree.argtypes = [C.c_void_p]
    x.XTranslateCoordinates.argtypes = [C.c_void_p, C.c_ulong, C.c_ulong, C.c_int, C.c_int,
                                       C.POINTER(C.c_int), C.POINTER(C.c_int), C.POINTER(C.c_ulong)]
    x.XKeysymToKeycode.argtypes = [C.c_void_p, C.c_ulong]
    x.XKeysymToKeycode.restype = C.c_uint
    x.XSetInputFocus.argtypes = [C.c_void_p, C.c_ulong, C.c_int, C.c_ulong]
    x.XFlush.argtypes = [C.c_void_p]
    x.XCloseDisplay.argtypes = [C.c_void_p]
    test.XTestFakeMotionEvent.argtypes = [C.c_void_p, C.c_int, C.c_int, C.c_int, C.c_ulong]
    test.XTestFakeButtonEvent.argtypes = [C.c_void_p, C.c_uint, C.c_int, C.c_ulong]
    test.XTestFakeKeyEvent.argtypes = [C.c_void_p, C.c_uint, C.c_int, C.c_ulong]
    server = subprocess.Popen(['Xvfb', '-displayfd', '1', '-screen', '0', '3000x1800x24', '-nolisten', 'tcp'],
                              stdout=subprocess.PIPE, stderr=subprocess.DEVNULL, text=True)
    process = None
    display = None
    try:
        display_name = ':' + server.stdout.readline().strip()
        display = x.XOpenDisplay(display_name.encode())
        if not display:
            raise RuntimeError('Cannot open the private Xvfb display')
        with tempfile.TemporaryDirectory(prefix='zebkit-native-input-') as work:
            log_path = Path(work) / 'host.log'
            with log_path.open('w') as log:
                process = subprocess.Popen([sys.argv[1], *sys.argv[2:], '--print-bounds', '--remote-debugging-port=0',
                                            '--user-data-dir=' + work + '/profile'],
                                           env=dict(os.environ, DISPLAY=display_name, GDK_BACKEND="x11", QT_QPA_PLATFORM="xcb", WINIT_UNIX_BACKEND="x11"),
                                           stdout=log, stderr=subprocess.STDOUT)
                endpoint = bounds = None
                until = time.monotonic() + 15
                while time.monotonic() < until:
                    text = log_path.read_text()
                    endpoint = re.search(r'ws://\S+', text)
                    bounds = re.search(r'host-web-bounds: (\d+) (\d+) ([\d.]+)', text)
                    if endpoint and bounds:
                        break
                    if process.poll() is not None:
                        raise RuntimeError(text)
                    time.sleep(.02)
                if not endpoint or not bounds:
                    raise RuntimeError('Host did not initialize: ' + log_path.read_text())
                cdp = Cdp(endpoint[0])
                target = None
                until = time.monotonic() + 5
                while time.monotonic() < until and target is None:
                    targets = cdp.call('Target.getTargets')['targetInfos']
                    target = next((t['targetId'] for t in targets if t['type'] == 'page'), None)
                    if target is None:
                        time.sleep(.01)
                if target is None:
                    raise RuntimeError('No web-view target appeared')
                session = cdp.call('Target.attachToTarget', {'targetId': target, 'flatten': True})['sessionId']

                def evaluate(expression):
                    result = cdp.call('Runtime.evaluate', {'expression': expression, 'returnByValue': True}, session=session)
                    if 'exceptionDetails' in result:
                        raise RuntimeError(result['exceptionDetails'])
                    return result['result'].get('value')

                def wait(expression, expected, seconds=5):
                    end = time.monotonic() + seconds
                    value = None
                    while time.monotonic() < end:
                        try:
                            value = evaluate(expression)
                        except RuntimeError as error:
                            # The target can exist before its default context is ready.
                            if str(error) != 'Cannot find default execution context':
                                raise
                            value = str(error)
                        if value == expected:
                            return
                        time.sleep(.01)
                    raise AssertionError(f'{expression}: expected {expected!r}, got {value!r}')

                wait('!!document.querySelector("input")', True)
                root = x.XDefaultRootWindow(display)
                ancestor = C.c_ulong()
                parent = C.c_ulong()
                children = C.POINTER(C.c_ulong)()
                count = C.c_uint()
                x.XQueryTree(display, root, C.byref(ancestor), C.byref(parent), C.byref(children), C.byref(count))
                window = None
                def title(child):
                    # Whatever the title's encoding: XFetchName gives STRING only,
                    # and a title past Latin-1 (the hosts' em dash) is
                    # COMPOUND_TEXT from GTK and UTF8_STRING from Qt.
                    for atom in (b'_NET_WM_NAME', b'WM_NAME'):
                        kind, size, items, left = C.c_ulong(), C.c_int(), C.c_ulong(), C.c_ulong()
                        data = C.POINTER(C.c_ubyte)()
                        if x.XGetWindowProperty(display, child, x.XInternAtom(display, atom, 0), 0, 1024, 0, 0,
                                                C.byref(kind), C.byref(size), C.byref(items), C.byref(left),
                                                C.byref(data)) == 0 and data:
                            value = C.string_at(data, items.value) if size.value == 8 else b''
                            x.XFree(data)
                            if value:
                                return value
                    return b''

                for child in children[:count.value]:
                    if title(child).startswith(b'zebkit'):
                        window = child
                x.XFree(children)
                if window is None:
                    raise RuntimeError('No toolkit-owned X11 window')
                origin_x, origin_y, child = C.c_int(), C.c_int(), C.c_ulong()
                x.XTranslateCoordinates(display, window, root, 0, 0, C.byref(origin_x), C.byref(origin_y), C.byref(child))
                offset_x, offset_y, scale = map(float, bounds.groups())

                def click(selector):
                    point = evaluate(f"(()=>{{const r=document.querySelector({selector!r}).getBoundingClientRect();return [r.x+r.width/2,r.y+r.height/2]}})()")
                    px = origin_x.value + round((offset_x + point[0]) * scale)
                    py = origin_y.value + round((offset_y + point[1]) * scale)
                    test.XTestFakeMotionEvent(display, -1, px, py, 0)
                    test.XTestFakeButtonEvent(display, 1, 1, 0)
                    test.XTestFakeButtonEvent(display, 1, 0, 0)
                    x.XFlush(display)

                def key(symbol):
                    code = x.XKeysymToKeycode(display, symbol)
                    test.XTestFakeKeyEvent(display, code, 1, 0)
                    test.XTestFakeKeyEvent(display, code, 0, 0)
                    x.XFlush(display)

                x.XSetInputFocus(display, window, 2, 0)
                x.XFlush(display)
                # The first click can come before the host's view takes input
                # (winit lays it out after its first frame): click again until
                # it is focused, a click still being what focuses it.
                end = time.monotonic() + 15
                while True:
                    click('input')
                    try:
                        wait('document.activeElement.tagName', 'INPUT', seconds=1)
                        break
                    except AssertionError:
                        if time.monotonic() > end:
                            raise
                for character in 'zebkit':
                    key(ord(character))
                wait('document.querySelector("input").value', 'zebkit')
                key(0xff08)  # BackSpace
                wait('document.querySelector("input").value', 'zebki')
                click('button')
                wait('document.querySelector("button").textContent', 'Clicked')
                click('select')
                key(0xff54)  # Down
                key(0xff0d)  # Return
                wait('document.querySelector("select").selectedIndex', 1)
                check(True, WHAT)
                cdp.close()
    except Exception as error:  # noqa: BLE001
        check(False, WHAT, repr(error))
    finally:
        if process and process.poll() is None:
            process.terminate()
            try:
                process.wait(timeout=5)
            except subprocess.TimeoutExpired:
                process.kill()
                process.wait()
        if display:
            x.XCloseDisplay(display)
        server.terminate()
        server.wait()
    return finish()


if __name__ == '__main__':
    sys.exit(main())
