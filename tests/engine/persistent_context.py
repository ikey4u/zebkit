"""Run independent hosts against the same origin and data root."""
import ctypes
import http.server
import os
from pathlib import Path
import shutil
import signal
import subprocess
import sys
import tempfile
import threading
import time
import uuid


def options(name):
    return {"storage": {"mode": "persistent", "name": name}}


def child(stage, root, url, key, *flags):
    import zebkit as z

    if key == "host":
        assert z.set_cookie_encryption_key(bytes(range(32)))
    else:
        assert z.set_cookie_storage(key)
    directory = [] if stage == "temporary" else ["--user-data-dir=" + root]
    status = z.init(["context-test", "--headless", *directory, *flags])
    if stage == "missing-key":
        assert status != 0
        return
    assert status == 0

    def wait(condition):
        end = time.monotonic() + 15
        while not condition():
            assert time.monotonic() < end, "engine timeout"
            z.pump()
            time.sleep(.005)

    def refused(value, reason=""):
        try:
            z.Context(value)
        except z.Error as exc:
            assert str(exc).split(":")[0] in ("invalid", "busy", "unavailable") and reason in str(exc), str(exc)
            return
        raise AssertionError(value)

    def page(ctx):
        view = z.View(context=ctx)
        loaded = []
        view.on_load(lambda event, u: loaded.append(u) if event == z.LOAD_FINISHED else None)
        view.load(url)
        wait(lambda: url in loaded)
        return view

    def evaluate(view, script):
        result = []
        view.evaluate(script, lambda value, error: result.append((value, error)))
        wait(lambda: result)
        assert result[0][1] is None, result
        return result[0][0]

    def data(view, write=""):
        return evaluate(view, """(async value => {
          const db = await new Promise((resolve, reject) => {
            const req = indexedDB.open('context-test', 1);
            req.onupgradeneeded = () => req.result.createObjectStore('s');
            req.onsuccess = () => resolve(req.result);
            req.onerror = () => reject(req.error);
          });
          const tx = db.transaction('s', value ? 'readwrite' : 'readonly');
          const store = tx.objectStore('s');
          if (value) {
            store.put(value, 'id');
            localStorage.id = sessionStorage.id = value;
            document.cookie = 'saved=' + value + '; Max-Age=3600; Path=/';
            document.cookie = 'session=' + value + '; Path=/';
          }
          const read = store.get('id');
          await new Promise((resolve, reject) => {
            tx.oncomplete = resolve;
            tx.onabort = () => reject(tx.error);
          });
          db.close();
          return [localStorage.getItem('id'), read.result ?? null,
                  sessionStorage.getItem('id'), document.cookie.split('; ').filter(Boolean).sort()];
        })('%s')""" % write)

    try:
        if stage == "race":
            root_path = Path(root)
            token = str(os.getpid())
            (root_path / ("ready-" + token)).touch()
            wait(lambda: len(list(root_path.glob("ready-*"))) == 2)
            # Two different names must succeed even when both publishers
            # need the fallback lock on the same Contexts directory.
            z.Context(options("account-" + token)).close()
            (root_path / ("published-" + token)).touch()
            wait(lambda: len(list(root_path.glob("published-*"))) == 2)
            try:
                winner = z.Context(options("race"))
            except z.Error as exc:
                assert str(exc).startswith("busy:"), exc
                (root_path / "busy").touch()
            else:
                wait(lambda: (root_path / "busy").exists())
                winner.close()
            return
        if stage == "quit-key":
            # libsecret resolves asynchronously. Quit while the nested wait
            # dispatches tasks, before a worker is allowed to publish a path.
            assert z.post(z.quit)
            refused(options("cancelled"), "engine is shutting down")
            assert not Path(root, "Contexts").exists()
            return
        if stage == "no-key":
            for _ in range(2):
                refused(options("keyless"), "unavailable:")
            assert not Path(root, "Contexts").exists()
            return
        if stage == "temporary":
            refused(options("a"), "permanent")
            return
        if stage == "busy":
            refused(options("a"), "busy")
            return
        parent = Path(root, "Contexts")
        if stage == "crash":
            active = z.Context(options("b"))
            assert data(page(active))[:2] == ["b", "b"]
            if os.name == "nt":
                os._exit(77)  # Skip finally and engine shutdown, as on SIGKILL.
            os.kill(os.getpid(), signal.SIGKILL)
        if stage == "write":
            for bad in [b'{', b'{"storage":1,}', b'null', b'{"storage":true}']:
                error = ctypes.c_void_p()
                assert not z._context_new_with_options(bad, ctypes.byref(error))
                assert z._string(error.value).startswith("invalid:")
            for invalid in [float("nan"), object(), [], {"unknown": True}, {"storage": None}, {"storage": {"mode": 1}},
                            {"storage": {"mode": "persistent"}}, {"storage": {"name": "a"}},
                            {"storage": {"mode": "memory", "name": "a"}},
                            {"storage": {"extra": 1}}, {"storage": {"mode": "disk"}}]:
                refused(invalid)
            for name in ["", "A", "a/b", "../a", "com1", "nul", "a" * 65, "é", 123]:
                refused(options(name))
            assert not parent.exists()
            (parent / "foreign").mkdir(parents=True)
            refused(options("foreign"))
            assert not list((parent / "foreign").iterdir())
            # A crash before atomic publication leaves only an unrelated staging path.
            staged = parent / ".new-orphan"
            staged.mkdir()
            (staged / ".zebkit-context-v1").touch()
            def staging(old=True, extra=False):
                path = parent / (".new-" + str(uuid.uuid4()))
                path.mkdir()
                (path / ".zebkit-context-v1").write_bytes(b"zebkit-context-v1:recover")
                if extra:
                    (path / "keep").touch()
                if old:
                    then = time.time() - 2 * 86400
                    os.utime(path, (then, then))
                return path

            orphan, recent, mixed = staging(), staging(old=False), staging(extra=True)
            z.Context(options("recover")).close()
            assert not orphan.exists()
            assert all((d / ".zebkit-context-v1").exists() for d in [recent, mixed])
            if os.name == "posix":
                import fcntl
                locked = staging()
                with (locked / ".zebkit-context-v1").open("r+") as marker:
                    fcntl.flock(marker, fcntl.LOCK_EX)
                    z.Context(options("locked-test")).close()
                    assert locked.exists()

            # A posted task runs inside the synchronous directory wait.
            nested = []
            def interrupt():
                nested.append(z.pump())
                refused(None, "busy:")
                z.quit()
                nested.append("quit")

            assert z.post(interrupt)
            refused(options("interrupted"), "unavailable:")
            assert nested == [False, "quit"], nested
            assert z.pump()
            z.Context(options("interrupted")).close()
            assert not (staged / ".zebkit-context-v1").stat().st_size
            (parent / "corrupt").mkdir()
            (parent / "corrupt" / ".zebkit-context-v1").touch()
            refused(options("corrupt"), "invalid:")
            if os.name != "nt":
                (parent / "alias").symlink_to(root)
                refused(options("alias"))
                if os.geteuid() != 0:
                    parent.chmod(0o500)
                    try:
                        refused(options("readonly"))
                    finally:
                        parent.chmod(0o700)
            script = z.Script()
            answers = []
            script.evaluate("globalThis.a = new zebkit.Context({storage: "
                            "{mode: 'persistent', name: 'script'}}); true",
                            lambda value, error: answers.append((value, error)))
            wait(lambda: answers)
            assert answers == [(True, None)], answers
            refused(options("script"), "busy:")
            script.close()
            drained = []
            z.Context().close_async(lambda: drained.append(True))
            wait(lambda: drained)
            z.Context(options("script")).close()
        contexts = {"default": None, "temp": z.Context(), "empty": z.Context({})}
        for name in ("ab" if stage == "write" else "ba"):
            contexts[name] = z.Context(options(name))
        refused(options("a"), "busy")
        if stage == "write":
            if os.name == "posix":
                # Closing an unrelated descriptor must not drop the cross-process lock.
                assert (parent / "a" / ".zebkit-context-v1").read_bytes()
            subprocess.run([sys.executable, __file__, "busy", root, url, key, *flags],
                           check=True, timeout=35)
        views = {name: page(ctx) for name, ctx in contexts.items()}
        if stage == "write":
            for name, view in views.items():
                data(view, name)
            shared = page(contexts["a"])
            assert data(shared) == ["a", "a", None, ["saved=a", "session=a"]]
        for name, view in views.items():
            saved = stage == "write" or name not in ("temp", "empty")
            value = name if saved else None
            session = name if stage == "write" else None
            cookies = (["saved=" + name] if saved else []) + (["session=" + name] if session else [])
            actual = data(view)
            assert actual == [value, value, session, cookies], (stage, name, actual)
        done = []

        def close(*_):
            contexts["a"].close_async(lambda: done.append(True))
            refused(options("a"), "busy")

        views["a"].evaluate("1", close)
        wait(lambda: done)
        assert done == [True]
        reopened = z.Context(options("a"))
        assert data(page(reopened))[:2] == ["a", "a"]
        # Last writes just before shutdown. Leave one context live and close
        # the other without pumping even once before the engine stops.
        for name in ("unclosed", "immediate"):
            last = z.Context(options(name))
            current = page(last)
            if stage == "write":
                data(current, name)
            else:
                actual = data(current)
                assert actual == [name, name, None, ["saved=" + name]], (name, actual)
            if name == "immediate":
                last.close()
    finally:
        z.shutdown()


class Handler(http.server.BaseHTTPRequestHandler):
    def do_GET(self):
        self.send_response(200)
        self.send_header("Content-Type", "text/html")
        self.end_headers()
        self.wfile.write(b"<!doctype html><title>context</title>")


if __name__ == "__main__":
    if sys.argv[1:2] == ["sandbox"]:
        host, profile, module, url = sys.argv[2:]
        for phase in ("write", "read"):
            subprocess.run([host, "--headless", "--user-data-dir=" + profile, module, url, phase],
                           check=True, timeout=75)
    elif len(sys.argv) > 1 and sys.argv[1] in ("write", "read", "busy", "missing-key", "temporary", "crash", "no-key", "quit-key", "race"):
        child(*sys.argv[1:])
    else:
        with http.server.ThreadingHTTPServer(("127.0.0.1", 0), Handler) as server:
            threading.Thread(target=server.serve_forever, daemon=True).start()
            origin = "http://127.0.0.1:%d/" % server.server_port
            modes = ["file", "host"]
            if sys.platform in ("darwin", "win32") or os.environ.get("ENGINE_TEST_PERSISTENT_COOKIES") == "1":
                modes.append("os")
            if sys.platform.startswith("linux"):
                env = dict(os.environ, HOME="", XDG_CONFIG_HOME="")
                subprocess.run([sys.executable, __file__, "temporary", "", origin, "host",
                                *sys.argv[1:]], check=True, timeout=20, env=env)
                env = dict(os.environ, DBUS_SESSION_BUS_ADDRESS="unix:path=/nonexistent/zebkit-test")
                with tempfile.TemporaryDirectory() as empty:
                    subprocess.run([sys.executable, __file__, "no-key", empty, origin, "os",
                                    *sys.argv[1:], "--password-store=basic"], check=True,
                                   timeout=25, env=env)
                if "os" in modes:
                    with tempfile.TemporaryDirectory() as empty:
                        subprocess.run([sys.executable, __file__, "quit-key", empty, origin, "os",
                                        *sys.argv[1:], "--password-store=gnome-libsecret"],
                                       check=True, timeout=25)
            with tempfile.TemporaryDirectory() as race_root:
                args = [sys.executable, __file__, "race", race_root, origin, "host", *sys.argv[1:]]
                with subprocess.Popen(args) as first, subprocess.Popen(args) as second:
                    assert first.wait(timeout=40) == 0 and second.wait(timeout=40) == 0
                assert len(list(Path(race_root, "Contexts").glob("account-*/.zebkit-context-v1"))) == 2
                assert Path(race_root, "busy").exists()
                assert Path(race_root, "Contexts", "race", ".zebkit-context-v1").is_file()
            for mode in modes:
                with tempfile.TemporaryDirectory(prefix="账号-") as root:
                    for phase in ("write", "read"):
                        subprocess.run([sys.executable, __file__, phase, root, origin,
                                        mode, *sys.argv[1:]], check=True, timeout=65)
                        if phase == "write":
                            crash = subprocess.run([sys.executable, __file__, "crash", root,
                                                    origin, mode, *sys.argv[1:]], timeout=35)
                            assert crash.returncode == (77 if os.name == "nt" else -signal.SIGKILL), crash
                    if mode == "file":
                        # Only the nested cookie database should trigger key-loss protection.
                        keyfile = Path(root, "Secrets", "cookie.key")
                        shutil.rmtree(Path(root, "Network"))
                        assert Path(root, "Contexts", "a", "Network", "Cookies.host").is_file()
                        keyfile.unlink()
                        subprocess.run([sys.executable, __file__, "missing-key", root, origin,
                                        mode, *sys.argv[1:]], check=True, timeout=20)
                        assert not keyfile.exists()
                print("ok   persistent-context", mode, "isolation, locking and restart")
            server.shutdown()
        print(f"{len(modes)} of {len(modes)} checks passed")
