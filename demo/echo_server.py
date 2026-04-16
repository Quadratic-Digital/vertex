#!/usr/bin/env python3
"""
Tiny HTTP echo server for demo / integration testing.
Returns request info as JSON on any path.
Optionally burns CPU to simulate load (GET /load?pct=60&sec=10).
"""

import http.server
import json
import os
import sys
import threading
import time

PORT = int(os.environ.get("APP_PORT", "8080"))

class EchoHandler(http.server.BaseHTTPRequestHandler):
    def do_GET(self):
        if self.path.startswith("/load"):
            self._handle_load()
            return
        self._echo()

    def do_POST(self):
        self._echo()

    def _echo(self):
        body = {
            "container_id": os.environ.get("CONTAINER_ID", "unknown"),
            "method": self.command,
            "path": self.path,
            "host": self.headers.get("Host", ""),
            "timestamp": time.time(),
        }
        payload = json.dumps(body).encode()
        self.send_response(200)
        self.send_header("Content-Type", "application/json")
        self.send_header("Content-Length", str(len(payload)))
        self.end_headers()
        self.wfile.write(payload)

    def _handle_load(self):
        """Burn CPU for testing scale-out triggers."""
        params = {}
        if "?" in self.path:
            for kv in self.path.split("?", 1)[1].split("&"):
                if "=" in kv:
                    k, v = kv.split("=", 1)
                    params[k] = v

        duration = int(params.get("sec", "5"))

        def burn():
            end = time.time() + duration
            while time.time() < end:
                _ = sum(i * i for i in range(10000))

        threads = []
        n_threads = int(params.get("threads", "2"))
        for _ in range(n_threads):
            t = threading.Thread(target=burn, daemon=True)
            t.start()
            threads.append(t)

        body = json.dumps({
            "status": "burning",
            "duration_sec": duration,
            "threads": n_threads,
        }).encode()
        self.send_response(200)
        self.send_header("Content-Type", "application/json")
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        self.wfile.write(body)

    def log_message(self, fmt, *args):
        pass  # suppress access logs

if __name__ == "__main__":
    server = http.server.HTTPServer(("0.0.0.0", PORT), EchoHandler)
    print(f"Echo server on :{PORT}", file=sys.stderr, flush=True)
    server.serve_forever()
