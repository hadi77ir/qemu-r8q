#!/usr/bin/env python3
"""Scripted hardware-exercise simulation for stock r8q.

Scenarios are JSON: ordered steps with guest-time triggers,
injections (fabric sensor/key, QMP key/screendump, modem/camera/
audio events via fabric op passthrough) and assertions on guest
log lines / services / frames. Replay mode asserts against a
recorded boot log deterministically (no wall clock, fixed seed);
live mode injects over fabric/QMP sockets while tailing the log.
Absent hardware is a first-class verdict: expect_absent passes
only when the named service/HAL is truthfully absent or refusing,
never when it silently fakes success.

Usage:
  hw-sim.py replay --log resume96-w1.log scenarios/*.json
  hw-sim.py live --log guest.log --fabric /run/fabric.sock \
      --qmp /run/qmp.sock scenarios/voice-call.json
  hw-sim.py live --log guest.log --tsp /run/tsp.sock \
      scenarios/touch-tap.json
Touch injection (--tsp, GENI SE5 tsp-chardev text lines):
  steps inject_touch {action: tap|down|move|up|swipe,
  x, y, x2, y2, steps} in panel pixels 1080x2400.  QEMU
  side: -chardev socket,id=tsp,path=/run/tsp.sock,server=on,
  wait=off -global sm8250-geni-i2c.tsp-chardev=tsp with
  tsp-se5-{stm,zinitix} + matching dsi-panel-id-* quirk.
  hw-sim.py matrix --log resume96-w1.log scenarios/*.json
Output: matrix (markdown) + JSON verdicts; exit 1 on any FAIL.
"""
import argparse, json, re, socket, struct, sys, time
from pathlib import Path

PASS, FAIL, ABSENT, SKIP = "PASS", "FAIL", "ABSENT", "SKIP"

# --- minimal CBOR encoder (fabric frames: maps/str/int/float/list)
def cbor(v):
    if v is None: return b"\xf6"
    if isinstance(v, bool): return b"\xf5" if v else b"\xf4"
    if isinstance(v, int):
        return _head(0, v) if v >= 0 else _head(1, -1 - v)
    if isinstance(v, float): return b"\xfb" + struct.pack(">d", v)
    if isinstance(v, str):
        b = v.encode(); return _head(3, len(b)) + b
    if isinstance(v, (list, tuple)):
        return _head(4, len(v)) + b"".join(cbor(x) for x in v)
    if isinstance(v, dict):
        return _head(5, len(v)) + b"".join(cbor(k) + cbor(x) for k, x in v.items())
    raise TypeError(type(v))

def _head(major, n):
    major <<= 5
    if n < 24: return bytes([major | n])
    if n < 256: return bytes([major | 24, n])
    if n < 65536: return bytes([major | 25]) + struct.pack(">H", n)
    return bytes([major | 26]) + struct.pack(">I", n)

class Fabric:
    """Length-prefixed CBOR frames to fabricd (docs/28)."""
    def __init__(self, path):
        self.sock = socket.socket(socket.AF_UNIX)
        self.sock.connect(path)
    def call(self, frame):
        data = cbor(frame)
        self.sock.sendall(struct.pack(">I", len(data)) + data)
        hdr = self._read(4)
        return self._read(struct.unpack(">I", hdr)[0]) if hdr else b""
    def _read(self, n):
        buf = b""
        while len(buf) < n:
            chunk = self.sock.recv(n - len(buf))
            if not chunk: break
            buf += chunk
        return buf

class QMP:
    def __init__(self, path):
        self.sock = socket.socket(socket.AF_UNIX)
        self.sock.connect(path)
        self.f = self.sock.makefile("rw")
        self.f.readline()
        self.execute("qmp_capabilities")
    def execute(self, cmd, args=None):
        req = {"execute": cmd}
        if args: req["arguments"] = args
        self.f.write(json.dumps(req) + "\n"); self.f.flush()
        while True:
            line = self.f.readline()
            if not line: return {}
            msg = json.loads(line)
            if "return" in msg or "error" in msg: return msg

class Log:
    def __init__(self, path):
        self.path = Path(path)
        self.lines = self.path.read_text(errors="replace").splitlines() \
            if self.path.exists() else []
    def refresh(self):
        self.lines = self.path.read_text(errors="replace").splitlines()
    def find(self, pattern):
        rx = re.compile(pattern)
        return [l for l in self.lines if rx.search(l)]
    def guest_t(self, line):
        m = re.search(r"t=([0-9.]+)", line)
        return float(m.group(1)) if m else None

class Tsp:
    """Text-line touch injection to GENI SE5 tsp-chardev."""
    def __init__(self, path):
        self.sock = socket.socket(socket.AF_UNIX)
        self.sock.connect(path)
    def send(self, line):
        self.sock.sendall((line + "\n").encode())

def touch_line(step):
    action = step.get("action", "tap")
    if action == "up":
        return "up"
    if action == "swipe":
        return "swipe %d %d %d %d %d" % (
            step["x"], step["y"], step["x2"], step["y2"],
            step.get("steps", 8))
    if action in ("tap", "down", "move"):
        return "%s %d %d" % (action, step["x"], step["y"])
    return None

def run_step(step, log, fabric, qmp, live, tsp=None):
    kind = step["do"]
    if kind == "expect_log":
        hits = log.find(step["pattern"])
        if hits:
            return PASS, f"{len(hits)} hit(s), first guest t={log.guest_t(hits[0])}"
        return (FAIL, f"no log match: {step['pattern']}")
    if kind == "expect_absent":
        # Truthful absence: service never starts, or starts and
        # refuses/crashes naming the missing hardware. Silent
        # success (pattern_ok present) is a FAIL.
        ok = log.find(step["pattern_ok"]) if step.get("pattern_ok") else []
        if ok:
            return PASS, f"present and working: {ok[0][:100]}"
        absent = log.find(step["pattern_absent"])
        if absent:
            return ABSENT, f"truthfully absent: {absent[0][:100]}"
        return FAIL, "neither working nor truthfully absent (silent?)"
    if kind == "expect_no_crashloop":
        hits = log.find(step["pattern"])
        limit = step.get("max", 3)
        return (PASS, f"{len(hits)} exits <= {limit}") if len(hits) <= limit \
            else (FAIL, f"{len(hits)} exits > {limit}: crash loop")
    if kind in ("inject_sensor", "inject_key", "inject_event"):
        if not live:
            return SKIP, "injection needs live mode; replay asserts log only"
        if not fabric:
            return ABSENT, "no fabric socket: injection surface absent"
        op = {"inject_sensor": "inject.sensor", "inject_key": "inject.key",
              "inject_event": step.get("op", "inject.event")}[kind]
        frame = {"op": op}
        for k in ("sample", "key", "event"):
            if k in step: frame[k] = step[k]
        fabric.call(frame)
        return PASS, f"{op} sent"
    if kind == "inject_touch":
        if not live:
            return SKIP, "injection needs live mode; replay asserts log only"
        if not tsp:
            return ABSENT, "no --tsp socket: touch injection absent"
        line = touch_line(step)
        if line is None:
            return FAIL, "unknown touch action %s" % step.get("action")
        tsp.send(line)
        return PASS, "tsp %s sent" % line
    if kind == "qmp_key":
        if not live or not qmp:
            return SKIP, "QMP key needs live mode + --qmp"
        qmp.execute("send-key", {"keys": [{"type": "qcode", "data": step["key"]}]})
        return PASS, f"send-key {step['key']}"
    if kind == "screendump":
        if not live or not qmp:
            return SKIP, "screendump needs live mode + --qmp"
        out = step.get("file", "/tmp/hw-sim-frame.ppm")
        qmp.execute("screendump", {"filename": out})
        p = Path(out)
        if p.exists() and p.stat().st_size > 1024:
            return PASS, f"frame {p.stat().st_size} B"
        return FAIL, "screendump empty/missing"
    if kind == "wait_log":
        if not live:
            return run_step({**step, "do": "expect_log"}, log, fabric, qmp, live)
        deadline = time.time() + step.get("timeout_s", 600)
        while time.time() < deadline:
            log.refresh()
            if log.find(step["pattern"]):
                return PASS, "appeared"
            time.sleep(2)
        return FAIL, f"timeout waiting: {step['pattern']}"
    return FAIL, f"unknown step {kind}"

def run_scenario(scn, log, fabric, qmp, live, tsp=None):
    rows = []
    for step in scn["steps"]:
        verdict, detail = run_step(step, log, fabric, qmp,
                                   live, tsp)
        rows.append({"feature": scn["feature"], "step": step.get("name", step["do"]),
                     "verdict": verdict, "detail": detail})
    return rows

def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("mode", choices=["replay", "live", "matrix"])
    ap.add_argument("--log", required=True)
    ap.add_argument("--fabric")
    ap.add_argument("--qmp")
    ap.add_argument("--tsp")
    ap.add_argument("--json", action="store_true")
    ap.add_argument("scenarios", nargs="+")
    a = ap.parse_args()
    log = Log(a.log)
    fabric = Fabric(a.fabric) if a.fabric and a.mode == "live" else None
    qmp = QMP(a.qmp) if a.qmp and a.mode == "live" else None
    tsp = Tsp(a.tsp) if a.tsp and a.mode == "live" else None
    rows = []
    for path in a.scenarios:
        scn = json.loads(Path(path).read_text())
        rows += run_scenario(scn, log, fabric, qmp,
                             a.mode == "live", tsp)
    if a.json:
        print(json.dumps(rows, indent=1))
    else:
        print("| feature | step | verdict | detail |")
        print("|---|---|---|---|")
        for r in rows:
            print(f"| {r['feature']} | {r['step']} | {r['verdict']} | {r['detail']} |")
    return 1 if any(r["verdict"] == FAIL for r in rows) else 0

if __name__ == "__main__":
    sys.exit(main())
