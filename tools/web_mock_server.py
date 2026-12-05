#!/usr/bin/env python3
"""PC mock of the node's web API, for developing the UI in web/ without flashing.

    python tools/web_mock_server.py [--port 8080]      then open http://127.0.0.1:8080/

It serves web/ and fakes /api/status, /api/config, /api/confirm, /api/identify and /api/restart with
the same JSON shapes (and the same refusals: JSON-only POSTs, Host / Origin checks) as the firmware
in src/interface.cpp. Keep the two in step when the API changes.
"""
import argparse
import json
import pathlib
import random
import time
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

WEB = pathlib.Path(__file__).resolve().parent.parent / "web"
T0 = time.time()

state = {
    "cfg": {
        "ipbase": "2.0.0.100", "subnet": "255.0.0.0", "gateway": "0.0.0.0", "colororder": "GRB",
        "updateSpeed": 60, "startuni": 0, "shortname": "", "longname": "", "remoteprog": True,
    },
    "offset": 1, "upo": 4, "mode": 0, "dip": 0xC1,
    "pending_until": 0, "locate_until": 0,
    "shown": 0, "dmx": 0, "polls": 0, "last_dmx": 0,
    "safe": False, "defaults": False, "streaming": True,
}


def node_ip():
    p = state["cfg"]["ipbase"].split(".")
    return ".".join(p[:3] + [str(min(254, int(p[3]) + state["offset"]))])


def status():
    now = time.time()
    if state["streaming"]:
        dt = now - state.get("t_prev", now)
        state["t_prev"] = now
        state["dmx"] += int(dt * 40 * 8 * state["upo"])
        state["shown"] += int(dt * min(state["cfg"]["updateSpeed"], 48))
        state["last_dmx"] = now
        state["polls"] += random.choice([0, 0, 1])
    leds = 170 * state["upo"]
    pending = state["pending_until"] > now
    return {
        "node": {"name": "SkyLED-18A1", "hostname": "skyled-18a1", "mac": "18:A1:61:5D:18:A1", "fw": "mock 1.0",
                 "uptime": int(now - T0), "config": "saved in internal flash", "defaults": state["defaults"],
                 "safe": state["safe"], "recovery": "safe" if state["safe"] else "none", "dip": state["dip"],
                 "remote": state["cfg"]["remoteprog"]},
        "net": {"ip": node_ip(), "mask": state["cfg"]["subnet"], "gw": state["cfg"]["gateway"],
                "base": state["cfg"]["ipbase"], "offset": state["offset"], "link": True, "mbps": 100,
                "pending": pending, "secs": max(0, int(state["pending_until"] - now)), "byArtnet": False},
        "out": {"mode": state["mode"], "upo": state["upo"], "first": state["cfg"]["startuni"], "ports": 8, "leds": leds,
                "hz": state["cfg"]["updateSpeed"], "maxHz": int(1e6 / (leds * 30 + 300)),
                "active": 0xFF if state["streaming"] else 0, "locate": state["locate_until"] > now,
                "shown": state["shown"], "dmx": state["dmx"], "polls": state["polls"],
                "lastDmx": int((now - state["last_dmx"]) * 1000) if state["last_dmx"] else -1,
                "controller": "2.0.0.10" if state["last_dmx"] else ""},
    }


def config():
    c = dict(state["cfg"])
    c["defaultShort"] = "SkyLED-18A1"
    c["defaultLong"] = "SkyLED-18A1 - 8 x Art-Net Outputs"
    return c


class H(BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.1"

    def log_message(self, fmt, *a):
        pass

    def send(self, code, body, ctype="application/json"):
        data = body if isinstance(body, bytes) else json.dumps(body).encode()
        self.send_response(code)
        self.send_header("Content-Type", ctype)
        self.send_header("Content-Length", str(len(data)))
        self.send_header("Cache-Control", "no-store")
        self.end_headers()
        self.wfile.write(data)

    def err(self, code, msg):
        self.send(code, {"ok": False, "error": msg})

    def do_GET(self):
        path = self.path.split("?")[0]
        if path == "/api/status":
            return self.send(200, status())
        if path == "/api/config":
            return self.send(200, config())
        files = {"/": ("index.html", "text/html; charset=utf-8"), "/index.html": ("index.html", "text/html; charset=utf-8"),
                 "/app.css": ("app.css", "text/css"), "/app.js": ("app.js", "text/javascript")}
        if path in files:
            name, ct = files[path]
            return self.send(200, (WEB / name).read_bytes(), ct)
        if path == "/confirm":
            self.send_response(302)
            self.send_header("Location", "/#confirm")
            self.send_header("Content-Length", "0")
            self.end_headers()
            return
        self.err(404, "Not found")

    def do_POST(self):
        if (self.headers.get("Content-Type", "").split(";")[0].strip().lower()) != "application/json":
            return self.err(415, "POST bodies must be application/json")
        origin = self.headers.get("Origin", "")
        if origin and origin != "http://" + self.headers.get("Host", ""):
            return self.err(403, "Cross-site request refused")
        n = int(self.headers.get("Content-Length", "0"))
        try:
            body = json.loads(self.rfile.read(n) or b"{}")
        except ValueError:
            return self.err(400, "Body is not valid JSON")
        path = self.path.split("?")[0]
        now = time.time()

        if path == "/api/config":
            new = dict(state["cfg"])
            keep = body.pop("keep", False)
            if not isinstance(keep, bool):
                return self.err(400, "keep must be true or false.")
            for k, v in body.items():
                if k not in new:
                    return self.err(400, "Unknown field '%s'" % k)
                new[k] = v
            if not (1 <= int(new["updateSpeed"]) <= 120):
                return self.err(400, "Update speed must be 1-120 Hz.")
            if new["colororder"] not in ("GRB", "RGB", "BRG"):
                return self.err(400, "Color order must be GRB, RGB or BRG.")
            parts = str(new["ipbase"]).split(".")
            if len(parts) != 4 or not all(x.isdigit() and int(x) < 256 for x in parts):
                return self.err(400, "Base IP is not a valid address (use four numbers 0-255, e.g. 2.0.0.100).")
            net = any(new[k] != state["cfg"][k] for k in ("ipbase", "subnet", "gateway"))
            restart = new["colororder"] != state["cfg"]["colororder"]
            state["cfg"] = new
            kept = net and keep  # "keep": saved at once, no confirmation window
            if net and not kept:
                state["pending_until"] = now + 60
            ip = node_ip()
            return self.send(200, {"ok": True, "net": net, "restart": restart and not net, "kept": kept, "runtime": True, "newIp": ip,
                                   "newUrl": "http://%s/#confirm" % self.headers.get("Host", ip)})
        if path == "/api/confirm":
            was = state["pending_until"] > now
            state["pending_until"] = 0
            return self.send(200, {"ok": True, "confirmed": was})
        if path == "/api/identify":
            state["locate_until"] = now + int(body.get("seconds", 30)) if body.get("on") else 0
            return self.send(200, {"ok": True, "locate": state["locate_until"] > now})
        if path == "/api/restart":
            return self.send(200, {"ok": True})
        self.err(404, "Not found")


if __name__ == "__main__":
    ap = argparse.ArgumentParser()
    ap.add_argument("--port", type=int, default=8080)
    ap.add_argument("--safe", action="store_true", help="pretend the node is in SAFE mode")
    ap.add_argument("--idle", action="store_true", help="no Art-Net data")
    a = ap.parse_args()
    state["safe"] = a.safe
    state["streaming"] = not a.idle
    print("mock node on http://127.0.0.1:%d/" % a.port)
    ThreadingHTTPServer(("127.0.0.1", a.port), H).serve_forever()
