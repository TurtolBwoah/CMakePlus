#!/usr/bin/env python3
"""A tiny HTTP cache server with bazel-remote's protocol, for tests:

  GET/HEAD/PUT /cas/<sha256>   blobs; a PUT whose body does not hash to the name is refused
  GET/PUT      /ac/<key>       action results (stored as given)
  GET  /admin/stats            JSON counters
  POST /admin/corrupt          from now on, serve every CAS blob with a flipped byte

Prints the port it listens on, then serves until killed. With --token, every
request must carry "Authorization: Bearer <token>".
"""
import argparse
import hashlib
import json
import sys
import threading
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

STORE = {"ac": {}, "cas": {}}
STATS = {"get": 0, "put": 0, "head": 0, "hits": 0}
STATE = {"corrupt": False, "token": None}
LOCK = threading.Lock()


class Handler(BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.1"

    def log_message(self, *args):
        pass

    def reply(self, status, body=b""):
        self.send_response(status)
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        if self.command != "HEAD":
            self.wfile.write(body)

    def authorized(self):
        if STATE["token"] and self.headers.get("Authorization") != "Bearer " + STATE["token"]:
            self.reply(401)
            return False
        return True

    def split(self):
        parts = self.path.strip("/").split("/")
        if len(parts) != 2 or parts[0] not in STORE:
            return None, None
        return parts[0], parts[1]

    def do_GET(self):
        if self.path == "/admin/stats":
            with LOCK:
                return self.reply(200, json.dumps(dict(STATS, ac=len(STORE["ac"]), cas=len(STORE["cas"]))).encode())
        if not self.authorized():
            return
        area, key = self.split()
        with LOCK:
            STATS["get"] += 1
            body = STORE[area].get(key) if area else None
            if body is not None:
                STATS["hits"] += 1
        if body is None:
            return self.reply(404)
        if area == "cas" and STATE["corrupt"] and body:
            body = bytes([body[0] ^ 0xFF]) + body[1:]
        self.reply(200, body)

    def do_HEAD(self):
        if not self.authorized():
            return
        area, key = self.split()
        with LOCK:
            STATS["head"] += 1
            found = area is not None and key in STORE[area]
        self.reply(200 if found else 404)

    def do_PUT(self):
        length = int(self.headers.get("Content-Length", "0"))
        body = self.rfile.read(length)
        if not self.authorized():
            return
        area, key = self.split()
        if area is None:
            return self.reply(400)
        if area == "cas" and hashlib.sha256(body).hexdigest() != key:
            return self.reply(400, b"digest mismatch")
        with LOCK:
            STATS["put"] += 1
            STORE[area][key] = body
        self.reply(200)

    def do_POST(self):
        length = int(self.headers.get("Content-Length", "0"))
        self.rfile.read(length)
        if self.path == "/admin/corrupt":
            STATE["corrupt"] = True
            return self.reply(200)
        self.reply(404)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--token")
    a = ap.parse_args()
    STATE["token"] = a.token
    server = ThreadingHTTPServer(("127.0.0.1", 0), Handler)
    print(server.server_address[1], flush=True)
    server.serve_forever()


if __name__ == "__main__":
    sys.exit(main())
