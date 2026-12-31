#!/usr/bin/env python3
"""The native hosts' PDF pane: wheeled through a long document with XTest.

    native_host_pdf_scroll.py [--self] <host> <document.pdf | generated[:pages]> [engine switches...]

A private Xvfb (Linux). What the pane did is its own report (NATIVE_HOST_PDF_REPORT=1):
positions, pages rendered and kept, a checksum of the pane's pixels. With --self the
host wheels itself (--scroll-test): winit's, which drops XTest's wheel, and AppKit's.
scripts/engine-test.sh runs it for the hosts examples/native-host/README.md builds.
ZEBKIT_TEST_PDF_SCROLL_LIMIT=<seconds> cuts the scroll down the document short.
"""
import atexit
import ctypes as C
import os
from pathlib import Path
import re
import subprocess
import sys
import tempfile
import time

sys.path.insert(0, str(Path(__file__).resolve().parent))
from harness import check, failures, finish, knob, note  # noqa: E402
from pdf_long import long_pdf  # noqa: E402

LINE = re.compile(r"pdf-pane: position=(\d+) total=(\d+) page=(\d+) pages=(\d+) visible=(\d+)-(\d+) "
                  r"renders=(\d+) kept=(\d+) bytes=(\d+) checksum=(\w+)")


def reports(text):
    # The host may still be writing the last line. Parse it on the next
    # poll once the newline arrives. A malformed full report is a failure.
    result = []
    for line in text.splitlines(keepends=True):
        if "pdf-pane:" in line and line.endswith("\n"):
            match = LINE.search(line)
            if not match:
                raise ValueError("malformed PDF pane report: " + line.rstrip())
            result.append(match)
    return result


def self_driven(host, document, switches):
    """On a Mac: the host wheels itself (--scroll-test); the person's input stays theirs."""
    # Its own private display where one is needed (Linux); on a Mac it is the person's desktop.
    display = None
    env = dict(os.environ, NATIVE_HOST_PDF_REPORT="1")
    if sys.platform.startswith("linux"):
        display = subprocess.Popen(["Xvfb", "-displayfd", "1", "-screen", "0", "1400x900x24", "-nolisten", "tcp"],
                                   stdout=subprocess.PIPE, stderr=subprocess.DEVNULL, text=True)
        env.update(DISPLAY=":" + display.stdout.readline().strip())
    with tempfile.TemporaryDirectory(prefix="zebkit-pdf-scroll-") as work:
        try:
            result = subprocess.run([host, "--scroll-test", "--pdf=" + str(document), *switches,
                                     "--user-data-dir=" + work + "/profile"],
                                    env=env, capture_output=True, text=True, timeout=420)
        finally:
            if display:
                display.terminate()
    lines = [LINE.search(line) for line in result.stdout.splitlines() if "pdf-pane:" in line]
    check(lines and int(lines[-1][4]) >= 30, "the pane has the document", result.stdout[-400:] + result.stderr[-400:])
    if lines:
        positions = [int(m[1]) for m in lines]
        top = max(positions)
        steps = [abs(b - a) for a, b in zip(positions, positions[1:])]
        check(int(lines[positions.index(top)][3]) >= int(lines[-1][4]) - 1, "the wheel reaches the end", top)
        check(len(set(m[10] for m in lines)) > 100, "the pixels change as it goes", len(lines))
        # The host wheels many notches a frame to finish in time: not a person's wheel.
        limit = 1500
        check(sorted(steps)[len(steps) // 2] < limit, "in steps", sorted(steps)[len(steps) // 2])
        check(positions[-1] < top, "and back up", positions[-1])
        check(int(lines[-1][8]) < int(lines[-1][4]) / 2 and int(lines[-1][9]) <= 160 << 20, "what is kept is bounded", lines[-1][0])
        note(f"{lines[-1][7]} renders of {lines[-1][4]} pages; {lines[-1][8]} kept, {lines[-1][9]} bytes")
    check(result.returncode == 0, "the host ends cleanly", result.returncode)
    return finish()


def main():
    self_drive = sys.argv[1] == "--self"
    if self_drive:
        del sys.argv[1]
    host, document = sys.argv[1:3]
    if document.startswith("generated"):
        generated = tempfile.NamedTemporaryFile(suffix=".pdf", delete=False)
        generated.write(long_pdf(int(document.partition(":")[2] or 300)))
        generated.close()
        document = generated.name
        # A 300-page PDF a run: gone with the test, whatever its end.
        atexit.register(os.unlink, document)
    if self_drive:
        return self_driven(host, document, sys.argv[3:])
    switches = sys.argv[3:]
    x = C.CDLL("libX11.so.6")
    test = C.CDLL("libXtst.so.6")
    x.XOpenDisplay.argtypes = [C.c_char_p]
    x.XOpenDisplay.restype = C.c_void_p
    x.XFlush.argtypes = [C.c_void_p]
    x.XCloseDisplay.argtypes = [C.c_void_p]
    test.XTestFakeMotionEvent.argtypes = [C.c_void_p, C.c_int, C.c_int, C.c_int, C.c_ulong]
    test.XTestFakeButtonEvent.argtypes = [C.c_void_p, C.c_uint, C.c_int, C.c_ulong]
    server = subprocess.Popen(["Xvfb", "-displayfd", "1", "-screen", "0", "1400x900x24", "-nolisten", "tcp"],
                              stdout=subprocess.PIPE, stderr=subprocess.DEVNULL, text=True)
    process = None
    display = None
    try:
        name = ":" + server.stdout.readline().strip()
        display = x.XOpenDisplay(name.encode())
        with tempfile.TemporaryDirectory(prefix="zebkit-pdf-scroll-") as work:
            log_path = Path(work) / "host.log"
            with log_path.open("w") as log:
                process = subprocess.Popen(
                    [host, "--pdf=" + str(Path(document).resolve()), *switches, "--user-data-dir=" + work + "/profile"],
                    env=dict(os.environ, DISPLAY=name, GDK_BACKEND="x11", QT_QPA_PLATFORM="xcb", NATIVE_HOST_PDF_REPORT="1"),
                    stdout=log, stderr=subprocess.STDOUT)

            def lines():
                return reports(log_path.read_text(errors="replace"))

            def still(seconds=5, quiet=.25):
                """The last line, once the pane has said nothing new for quiet seconds."""
                end = time.monotonic() + seconds
                said, since = len(lines()), time.monotonic()
                while time.monotonic() < end and time.monotonic() - since < quiet:
                    time.sleep(.02)
                    if len(lines()) != said:
                        said, since = len(lines()), time.monotonic()
                return lines()[-1]

            end = time.monotonic() + 30
            while time.monotonic() < end and not lines():
                if process.poll() is not None:
                    raise RuntimeError(log_path.read_text())
                time.sleep(.02)
            check(bool(lines()), "the pane draws", log_path.read_text()[-500:])
            first = lines()[-1]
            pages = int(first[4])
            check(pages >= 300, f"{pages} pages in the document")
            # The pointer in the right half of the window, over the PDF pane.
            test.XTestFakeMotionEvent(display, 0, 900, 400, 0)
            x.XFlush(display)
            still()

            def notch(down, count, gap=.02):
                for _ in range(count):
                    button = 5 if down else 4
                    test.XTestFakeButtonEvent(display, button, 1, 0)
                    test.XTestFakeButtonEvent(display, button, 0, 0)
                    x.XFlush(display)
                    time.sleep(gap)

            notch(True, 1)
            # A smooth notch is several steps: done when they stop.
            still()
            after = lines()
            positions = [int(m[1]) for m in after]
            distinct = sorted(set(positions))
            check(positions[-1] > int(first[1]), "one notch moves the document", positions[-5:])
            steps = [b - a for a, b in zip(distinct, distinct[1:])]
            check(len(distinct) >= 4 and max(steps) < 110, "one notch is smooth: several small steps", distinct)
            check(lines()[-1][10] != first[10], "the pixels changed", first[10])

            if failures:
                print(log_path.read_text(errors="replace")[-800:])
                return finish()
            # Down through the whole document, as far as it goes: seconds of it.
            limit = knob("PDF_SCROLL_LIMIT")
            end = time.monotonic() + float(limit or 180)
            last = lines()[-1]
            while time.monotonic() < end and int(last[1]) + 900 < int(last[2]) - 1:
                notch(True, 40, .005)
                time.sleep(.05)
                last = lines()[-1]
                if int(last[3]) >= pages:
                    break
            last = still()
            check(int(last[3]) >= pages - 1, "the wheel reaches the end of the document", last[0])
            renders = int(last[7])
            kept = int(last[8])
            bytes_kept = int(last[9])
            note(f"{renders} renders of {pages} pages; {kept} kept, {bytes_kept} bytes")
            check(kept < pages / 2 and bytes_kept <= 160 << 20, "what is kept is bounded", last[0])
            top = int(last[1])
            notch(False, 5)
            still()
            check(int(lines()[-1][1]) < top, "back up", lines()[-1][0])
            process.terminate()
            try:
                process.wait(20)
            except subprocess.TimeoutExpired:
                process.kill()
                check(False, "the host stops")
    finally:
        if process and process.poll() is None:
            process.kill()
        if display:
            x.XCloseDisplay(display)
        server.terminate()
    return finish()


if __name__ == "__main__":
    sys.exit(main())
