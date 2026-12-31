"""Run twice with PYTHONPATH=bindings/python python3 examples/persistent_context.py.
Each account keeps a different counter at the same origin. Use a dedicated
demo directory. The first run saves the assigned loopback port for later runs.
"""
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path
import sys
import threading
import time

import zebkit


class Page(BaseHTTPRequestHandler):
    def do_GET(self):
        self.send_response(200)
        self.send_header("Content-Type", "text/html")
        self.end_headers()
        self.wfile.write(b"<!doctype html><title>Visits</title>")


def main():
    root = Path.home() / ".zebkit-context-demo"
    root.mkdir(mode=0o700, exist_ok=True)
    saved_port = root / "example-port"
    port = int(saved_port.read_text()) if saved_port.exists() else 0
    with ThreadingHTTPServer(("127.0.0.1", port), Page) as server:
        if not port:
            saved_port.write_text(str(server.server_port))
        url = f"http://127.0.0.1:{server.server_port}/"
        threading.Thread(target=server.serve_forever, daemon=True).start()
        zebkit.set_cookie_storage("file")
        code = zebkit.init(["context-demo", "--headless", "--user-data-dir=" + str(root),
                            *sys.argv[1:]])
        if code:
            raise SystemExit(code)

        def wait(ready):
            deadline = time.monotonic() + 15
            while not ready():
                if time.monotonic() > deadline:
                    raise TimeoutError("account operation timed out")
                zebkit.pump()
                time.sleep(.005)

        accounts = {}
        results = {}
        closed = set()

        def open_account(name, increment):
            context = zebkit.Context({"storage": {"mode": "persistent", "name": name}})
            view = zebkit.View(context=context)
            accounts[name] = (context, view)

            def loaded(event, address):
                if address == url and event == zebkit.LOAD_FINISHED:
                    view.on_load(None)
                    view.evaluate(f"localStorage.visits = Number(localStorage.visits || 0) + {increment}",
                                  lambda value, error: results.update({name: (value, error)}))

            view.on_load(loaded)
            view.load(url)

        try:
            open_account("alice", 1)
            open_account("bob", 10)
            wait(lambda: len(results) == len(accounts))
            for name in accounts:
                value, error = results[name]
                if error:
                    raise RuntimeError(error)
                print(name, value)
        finally:
            try:
                for name, (context, _) in accounts.items():
                    context.close_async(lambda name=name: closed.add(name))
                wait(lambda: len(closed) == len(accounts))
            finally:
                zebkit.shutdown()
                server.shutdown()


if __name__ == "__main__":
    main()
