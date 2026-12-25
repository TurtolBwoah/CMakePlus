#!/usr/bin/env python3
"""A tiny HTTP cache server with bazel-remote's protocol, for tests:

  GET/HEAD/PUT /cas/<sha256>   blobs; a PUT whose body does not hash to the name is refused
  GET/PUT      /ac/<key>       action results (stored as given)
  GET  /admin/stats            JSON counters
  POST /admin/corrupt          from now on, serve everything with a flipped byte

Like bazel-remote, a CAS blob is sent zstd-compressed, in chunks and without a
Content-Length, to a client that accepts that (here: a zstd frame of raw blocks).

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


def zstd_frame(body):
    out = b"\x28\xb5\x2f\xfd\xe0" + len(body).to_bytes(8, "little")  # one segment, 8-byte size
    parts = [body[i:i + (1 << 17)] for i in range(0, len(body), 1 << 17)] or [b""]
    for i, part in enumerate(parts):
        out += ((len(part) << 3) | (i == len(parts) - 1)).to_bytes(3, "little") + part
    return out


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
        if STATE["corrupt"] and body:
            at = len(body) // 2
            body = body[:at] + bytes([body[at] ^ 0xFF]) + body[at + 1:]
        if area == "cas" and "zstd" in self.headers.get("Accept-Encoding", ""):
            self.send_response(200)
            self.send_header("Content-Encoding", "zstd")
            self.send_header("Transfer-Encoding", "chunked")
            self.end_headers()
            frame = zstd_frame(body)
            for i in range(0, len(frame), 50000):
                part = frame[i:i + 50000]
                self.wfile.write(b"%x\r\n" % len(part) + part + b"\r\n")
            self.wfile.write(b"0\r\n\r\n")
            return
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
