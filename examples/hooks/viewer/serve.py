"""Serve one local JSONL log to the read-only Hook Viewer sample."""
import argparse
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
import os
from pathlib import Path
import re
import secrets
import stat
import threading
import webbrowser


class Viewer(BaseHTTPRequestHandler):
    def log_message(self, *args):
        pass

    def do_GET(self):
        host = "127.0.0.1:%d" % self.server.server_port
        if self.headers.get_all("Host") != [host]:
            return self.send_error(403)
        if self.headers.get("Origin", "http://" + host) != "http://" + host:
            return self.send_error(403)
        if self.path == "/":
            return self.respond(self.server.html, "text/html; charset=utf-8")
        match = re.fullmatch(r"/events\?offset=([0-9]{1,18})", self.path)
        if not match:
            return self.send_error(404)
        auth = self.headers.get("Authorization", "").encode("latin-1")
        if not secrets.compare_digest(auth, self.server.auth):
            return self.send_error(403)
        offset = int(match[1])
        with self.server.lock:
            log = self.server.log
            reset = os.fstat(log.fileno()).st_size < offset
            log.seek(0 if reset else offset)
            chunk = log.read(256 * 1024)
        self.respond(chunk, "application/octet-stream", reset)

    def respond(self, body, mime, reset=False):
        self.send_response(200)
        self.send_header("Content-Type", mime)
        self.send_header("Content-Length", str(len(body)))
        self.send_header("Cache-Control", "no-store")
        self.send_header("Referrer-Policy", "no-referrer")
        self.send_header("X-Content-Type-Options", "nosniff")
        self.send_header("Content-Security-Policy",
                         "default-src 'none'; script-src 'unsafe-inline'; "
                         "style-src 'unsafe-inline'; connect-src 'self'; "
                         "frame-ancestors 'none'; base-uri 'none'; form-action 'none'")
        if reset:
            self.send_header("X-Log-Reset", "1")
        self.end_headers()
        self.wfile.write(body)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("log", type=Path)
    parser.add_argument("--no-open", action="store_true",
                        help="Print the private URL instead of opening a browser")
    args = parser.parse_args()
    if not args.log.is_file():
        parser.error("Choose a regular JSONL file")
    with args.log.open("rb") as log, ThreadingHTTPServer(("127.0.0.1", 0), Viewer) as server:
        if not stat.S_ISREG(os.fstat(log.fileno()).st_mode):
            parser.error("Choose a regular JSONL file")
        server.log = log
        server.lock = threading.Lock()
        server.html = (Path(__file__).resolve().parents[3] / "src/engine/resources/hook_viewer.html").read_bytes()
        token = secrets.token_urlsafe(32)
        server.auth = ("Bearer " + token).encode("ascii")
        url = f"http://127.0.0.1:{server.server_port}/#{token}"
        def launch():
            if args.no_open or not webbrowser.open(url):
                print(url, flush=True)
        threading.Thread(target=launch, daemon=True).start()
        try:
            server.serve_forever()
        except KeyboardInterrupt:
            pass


if __name__ == "__main__":
    main()
