#!/usr/bin/env python3
"""Stand-ins for a Klipper (Moonraker), an OctoPrint and a PrusaLink printer, for
trying the HTTP drivers without the machines: python3 printer_stubs.py [base_port]

  base_port      Moonraker   (no key)
  base_port + 1  OctoPrint   (X-Api-Key: test-key)
  base_port + 2  PrusaLink   (Digest, user maker, password test-pass)

Each prints the requests it gets, so a check can see the commands arrive. The
answers follow the published APIs; the job moves on with time and the pause,
resume and stop commands change the state."""
import hashlib
import json
import os
import sys
import threading
import time
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from urllib.parse import urlparse

T0 = time.time()
LOCK = threading.Lock()


def log(who, msg):
    print(f"[{who}] {msg}", flush=True)


class Job:
    def __init__(self, length):
        self.state = "printing"  # printing / paused / cancelled
        self.length = length
        self.base = time.time()
        self.paused_at = None

    def elapsed(self):
        now = self.paused_at or time.time()
        return min(self.length, now - self.base)

    def pause(self):
        if self.state == "printing":
            self.state, self.paused_at = "paused", time.time()

    def resume(self):
        if self.state == "paused":
            self.base += time.time() - self.paused_at
            self.state, self.paused_at = "printing", None

    def cancel(self):
        self.state = "cancelled"


class Base(BaseHTTPRequestHandler):
    who = "?"

    def log_message(self, *a):
        pass

    def body(self):
        n = int(self.headers.get("Content-Length") or 0)
        return self.rfile.read(n).decode() if n else ""

    def send(self, code, obj=None, extra=None):
        data = b"" if obj is None else json.dumps(obj).encode()
        self.send_response(code)
        if obj is not None:
            self.send_header("Content-Type", "application/json")
        for k, v in (extra or {}).items():
            self.send_header(k, v)
        self.send_header("Content-Length", str(len(data)))
        self.end_headers()
        self.wfile.write(data)


# ---- Moonraker -----------------------------------------------------------------
KJOB = Job(1500)
KLIGHT = [0.0]


class Moonraker(Base):
    who = "klipper"

    def do_GET(self):
        u = urlparse(self.path)
        log(self.who, f"GET {self.path}")
        if u.path == "/printer/objects/list":
            return self.send(200, {"result": {"objects": [
                "webhooks", "print_stats", "virtual_sdcard", "display_status", "toolhead",
                "extruder", "heater_bed", "temperature_sensor chamber", "output_pin caselight"]}})
        if u.path == "/server/files/metadata":
            return self.send(200, {"result": {"filename": "benchy.gcode", "estimated_time": KJOB.length,
                                              "layer_count": 100}})
        self.send(404, {"error": {"code": 404, "message": "Not Found"}})

    def do_POST(self):
        u = urlparse(self.path)
        b = self.body()
        log(self.who, f"POST {self.path} {b}")
        with LOCK:
            if u.path == "/printer/objects/query":
                e = KJOB.elapsed()
                st = {"printing": "printing", "paused": "paused", "cancelled": "cancelled"}[KJOB.state]
                status = {
                    "webhooks": {"state": "ready", "state_message": "Printer is ready"},
                    "print_stats": {"state": st, "filename": "benchy.gcode", "print_duration": e,
                                    "total_duration": e + 20, "message": "",
                                    "info": {"current_layer": int(e / KJOB.length * 100), "total_layer": 100}},
                    "virtual_sdcard": {"progress": e / KJOB.length, "is_active": KJOB.state == "printing"},
                    "display_status": {"progress": e / KJOB.length, "message": None},
                    "toolhead": {"extruder": "extruder"},
                    "extruder": {"temperature": 214.6, "target": 215.0},
                    "heater_bed": {"temperature": 59.8, "target": 60.0},
                    "temperature_sensor chamber": {"temperature": 31.5},
                    "output_pin caselight": {"value": KLIGHT[0]},
                }
                return self.send(200, {"result": {"eventtime": time.time() - T0, "status": status}})
            if u.path == "/printer/print/pause":
                KJOB.pause()
            elif u.path == "/printer/print/resume":
                KJOB.resume()
            elif u.path == "/printer/print/cancel":
                KJOB.cancel()
            elif u.path == "/printer/gcode/script":
                script = ""
                try:
                    script = json.loads(b).get("script", "")
                except ValueError:
                    script = urlparse("?" + b).query
                if "caselight" in script.lower():
                    KLIGHT[0] = 0.0 if "VALUE=0" in script.upper() else 1.0
            else:
                return self.send(404, {"error": {"code": 404, "message": "Not Found"}})
        self.send(200, {"result": "ok"})


# ---- OctoPrint -----------------------------------------------------------------
OJOB = Job(3000)
OKEY = "test-key"


class OctoPrint(Base):
    who = "octoprint"

    def authed(self):
        if self.headers.get("X-Api-Key") != OKEY:
            self.send(403, {"error": "Invalid API key"})
            return False
        return True

    def do_GET(self):
        log(self.who, f"GET {self.path} key={self.headers.get('X-Api-Key')}")
        if not self.authed():
            return
        p = urlparse(self.path).path
        st = OJOB.state
        text = {"printing": "Printing", "paused": "Paused", "cancelled": "Operational"}[st]
        if p == "/api/connection":
            return self.send(200, {"current": {"state": text, "port": "/dev/ttyACM0", "baudrate": 115200,
                                               "printerProfile": "_default"}, "options": {}})
        if p == "/api/printer":
            flags = {"operational": True, "printing": st == "printing", "paused": st == "paused",
                     "pausing": False, "cancelling": False, "error": False, "ready": st == "cancelled",
                     "closedOrError": False, "sdReady": True}
            return self.send(200, {"state": {"text": text, "flags": flags},
                                   "temperature": {"tool0": {"actual": 209.7, "target": 210.0, "offset": 0},
                                                   "bed": {"actual": 64.9, "target": 65.0, "offset": 0}}})
        if p == "/api/job":
            e = OJOB.elapsed()
            active = st != "cancelled"
            return self.send(200, {
                "job": {"file": {"name": "phone_stand.gcode" if active else None,
                                 "display": "phone_stand.gcode" if active else None, "origin": "local"},
                        "estimatedPrintTime": OJOB.length},
                "progress": {"completion": e / OJOB.length * 100 if active else None,
                             "printTime": int(e) if active else None,
                             "printTimeLeft": int(OJOB.length - e) if active else None},
                "state": text})
        self.send(404, {"error": "Not found"})

    def do_POST(self):
        b = self.body()
        log(self.who, f"POST {self.path} {b} key={self.headers.get('X-Api-Key')}")
        if not self.authed():
            return
        if urlparse(self.path).path != "/api/job":
            return self.send(404, {"error": "Not found"})
        cmd = json.loads(b or "{}")
        with LOCK:
            if cmd.get("command") == "pause":
                act = cmd.get("action", "toggle")
                if act == "resume" or (act == "toggle" and OJOB.state == "paused"):
                    OJOB.resume()
                else:
                    OJOB.pause()
            elif cmd.get("command") == "cancel":
                OJOB.cancel()
            else:
                return self.send(400, {"error": "bad command"})
        self.send(204)


# ---- PrusaLink ------------------------------------------------------------------
PJOB = Job(2400)
PUSER, PPASS, REALM = "maker", "test-pass", "Printer API"
NONCE = hashlib.md5(os.urandom(8)).hexdigest()


def md5(s):
    return hashlib.md5(s.encode()).hexdigest()


class PrusaLink(Base):
    who = "prusalink"

    def authed(self):
        h = self.headers.get("Authorization", "")
        if h.startswith("Digest "):
            f = {}
            for part in h[7:].split(","):
                if "=" in part:
                    k, v = part.strip().split("=", 1)
                    f[k] = v.strip('"')
            ha1 = md5(f"{f.get('username')}:{REALM}:{PPASS}")
            ha2 = md5(f"{self.command}:{f.get('uri')}")
            if f.get("qop"):
                want = md5(f"{ha1}:{f.get('nonce')}:{f.get('nc')}:{f.get('cnonce')}:{f.get('qop')}:{ha2}")
            else:
                want = md5(f"{ha1}:{f.get('nonce')}:{ha2}")
            if f.get("username") == PUSER and f.get("nonce") == NONCE and f.get("response") == want:
                return True
            log(self.who, "digest refused")
        self.send(401, {"title": "Unauthorized"}, {
            "WWW-Authenticate": f'Digest realm="{REALM}", nonce="{NONCE}", qop="auth", algorithm=MD5'})
        return False

    def do_GET(self):
        log(self.who, f"GET {self.path} auth={'yes' if self.headers.get('Authorization') else 'no'}")
        if not self.authed():
            return
        p = urlparse(self.path).path
        st = {"printing": "PRINTING", "paused": "PAUSED", "cancelled": "STOPPED"}[PJOB.state]
        e = PJOB.elapsed()
        if p == "/api/v1/status":
            s = {"printer": {"state": st, "temp_nozzle": 239.6, "target_nozzle": 240.0, "temp_bed": 84.7,
                             "target_bed": 85.0, "axis_z": 3.2, "flow": 100, "speed": 100, "fan_hotend": 3800,
                             "fan_print": 2500, "status_printer": {"ok": True, "message": "OK"}}}
            if PJOB.state != "cancelled":
                s["job"] = {"id": 42, "progress": round(e / PJOB.length * 100, 1),
                            "time_remaining": int(PJOB.length - e), "time_printing": int(e)}
            return self.send(200, s)
        if p == "/api/v1/job":
            if PJOB.state == "cancelled":
                return self.send(204)
            return self.send(200, {"id": 42, "state": st, "progress": round(e / PJOB.length * 100, 1),
                                   "time_remaining": int(PJOB.length - e), "time_printing": int(e),
                                   "file": {"name": "LAMPSH~1.BGC", "display_name": "lamp_shade.bgcode",
                                            "path": "/usb", "size": 123456}})
        self.send(404, {"title": "Not Found"})

    def do_PUT(self):
        log(self.who, f"PUT {self.path}")
        if not self.authed():
            return
        p = urlparse(self.path).path
        with LOCK:
            if p == "/api/v1/job/42/pause":
                PJOB.pause()
            elif p == "/api/v1/job/42/resume":
                PJOB.resume()
            else:
                return self.send(404, {"title": "Not Found"})
        self.send(204)

    def do_DELETE(self):
        log(self.who, f"DELETE {self.path}")
        if not self.authed():
            return
        if urlparse(self.path).path != "/api/v1/job/42":
            return self.send(404, {"title": "Not Found"})
        with LOCK:
            PJOB.cancel()
        self.send(204)


def serve(port, cls):
    ThreadingHTTPServer(("127.0.0.1", port), cls).serve_forever()


if __name__ == "__main__":
    base = int(sys.argv[1]) if len(sys.argv) > 1 else 17125
    for i, cls in enumerate((Moonraker, OctoPrint, PrusaLink)):
        threading.Thread(target=serve, args=(base + i, cls), daemon=True).start()
        log(cls.who, f"listening on 127.0.0.1:{base + i}")
    while True:
        time.sleep(3600)
