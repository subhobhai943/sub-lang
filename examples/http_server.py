#!/usr/bin/env python3
"""
Python Example: Small HTTP/1.1 Backend Server (matches examples/http_server.sb)

Run:
    python3 examples/http_server.py [port]
"""

import http.server
import sys
import time
import urllib.parse


def run_server(port: int = 8080) -> None:
    started_at = time.monotonic()
    state = {"requests_served": 0, "running": True, "actual_port": port}

    class Handler(http.server.BaseHTTPRequestHandler):
        protocol_version = "HTTP/1.1"

        def log_message(self, format, *args):
            # Suppress per-request stderr logging to match examples/http_server.sb
            pass

        def _send(self, status: int, content_type: str, body: bytes) -> None:
            self.send_response(status)
            self.send_header("Content-Type", content_type)
            self.send_header("Content-Length", str(len(body)))
            self.send_header("Connection", "close")
            self.end_headers()
            self.wfile.write(body)

        def _handle_request(self) -> None:
            parsed = urllib.parse.urlsplit(self.path)
            path = parsed.path
            query = urllib.parse.parse_qs(parsed.query, keep_blank_values=True)

            length = int(self.headers.get("Content-Length", "0") or "0")
            body = self.rfile.read(length).decode("utf-8", errors="replace") if length > 0 else ""

            state["requests_served"] += 1
            actual_port = state["actual_port"]

            if self.command == "GET" and path == "/":
                html = f"<h1>Python HTTP Server</h1><p>Running on port {actual_port}</p>"
                self._send(200, "text/html; charset=utf-8", html.encode("utf-8"))
            elif self.command == "GET" and path == "/health":
                uptime_ms = int((time.monotonic() - started_at) * 1000)
                payload = (
                    f'{{"status":"ok","requests":{state["requests_served"]},'
                    f'"uptime_ms":{uptime_ms}}}'
                )
                self._send(200, "application/json", payload.encode("utf-8"))
            elif self.command == "GET" and path == "/greet":
                name = query["name"][0] if "name" in query else "world"
                payload = f'{{"greeting":"Hello, {name}!"}}'
                self._send(200, "application/json", payload.encode("utf-8"))
            elif self.command == "POST" and path == "/echo":
                body_part = body if len(body) > 0 else "null"
                payload = f'{{"method":"POST","body":{body_part}}}'
                self._send(200, "application/json", payload.encode("utf-8"))
            elif self.command == "GET" and path == "/quit":
                self._send(200, "text/plain; charset=utf-8", b"shutting down")
                state["running"] = False
            else:
                msg = f"404 Not Found: {self.command} {path}"
                self._send(404, "text/plain; charset=utf-8", msg.encode("utf-8"))

        def do_GET(self) -> None:
            self._handle_request()

        def do_POST(self) -> None:
            self._handle_request()

        def do_PUT(self) -> None:
            self._handle_request()

        def do_DELETE(self) -> None:
            self._handle_request()

    try:
        server = http.server.HTTPServer(("127.0.0.1", port), Handler)
    except OSError:
        print(f"Failed to listen on port {port}", flush=True)
        sys.exit(1)

    actual_port = server.server_address[1]
    state["actual_port"] = actual_port
    print(f"Python HTTP server listening on http://127.0.0.1:{actual_port}", flush=True)

    try:
        while state["running"]:
            server.handle_request()
    finally:
        server.server_close()

    print(f"Server stopped after {state['requests_served']} requests.", flush=True)


if __name__ == "__main__":
    cli_port = int(sys.argv[1]) if len(sys.argv) > 1 else 8080
    run_server(cli_port)
