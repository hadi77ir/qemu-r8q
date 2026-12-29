#!/usr/bin/env python3
"""Read-only CDC ACM AT probe over the DWC3 virtual-host bridge.

Enumerates the guest gadget (usb-peer.py), finds the CDC ACM
data interface, does the standard host line-coding/DTR setup,
then sends only read-only AT commands (default AT, ATI,
AT+DEVCONINFO) and records response/stall/silence per command
as JSON.  No state-changing or unlock commands: anything
outside the allowlist is refused before it reaches the guest.
"""
import argparse
import importlib.util
import json
import struct
import sys
import time
from pathlib import Path

READ_ONLY = ("AT", "ATI", "AT+DEVCONINFO", "AT+CGMI", "AT+CGMM",
             "AT+CGMR", "AT+CSQ", "AT+CREG?", "AT+CEREG?")


def load_peer():
    spec = importlib.util.spec_from_file_location(
        "usb_peer", Path(__file__).with_name("usb-peer.py"))
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod


def find_acm(info):
    """CDC data interface (class 0x0a) bulk pair + control iface."""
    data = next((i for i in info["interfaces"]
                 if i["class"] == 0x0a), None)
    if data is None:
        return None
    ep_in = next((e["addr"] for e in data["endpoints"]
                  if e["addr"] & 0x80), None)
    ep_out = next((e["addr"] for e in data["endpoints"]
                   if not e["addr"] & 0x80), None)
    ctrl = next((i["number"] for i in info["interfaces"]
                 if i["class"] == 0x02), data["number"] - 1)
    return {"ctrl_iface": ctrl, "data_iface": data["number"],
            "ep_in": ep_in, "ep_out": ep_out}


def classify(resp):
    if not resp:
        return "silence"
    up = resp.upper()
    if b"OK" in up or b"+DEVCONINFO" in up or b"SAMSUNG" in up:
        return "response"
    if b"ERROR" in up:
        return "error-response"
    return "data"


def probe(peer, acm, commands, wait_s=20.0):
    for c in commands:
        if c.upper() not in READ_ONLY:
            raise ValueError(f"refused non-read-only command {c!r}")
    results = []
    # Standard CDC ACM host setup: 115200 8N1 + DTR/RTS asserted.
    # Class requests to the control interface; a stall here is
    # recorded, not fatal -- some gadget functions ignore them.
    setup = []
    line = struct.pack("<IBBB", 115200, 0, 0, 8)
    for name, req, value, data in (
            ("SET_LINE_CODING", 0x20, 0, line),
            ("SET_CONTROL_LINE_STATE", 0x22, 0x03, b"")):
        try:
            peer.control_out(0x21, req, value, acm["ctrl_iface"], data)
            setup.append({"request": name, "status": "ok"})
        except Exception as e:  # stall/timeout: truthful record
            setup.append({"request": name, "status": str(e)})
    for c in commands:
        entry = {"command": c}
        try:
            peer.bulk_out(acm["ep_out"], (c + "\r").encode())
            entry["bulk_out"] = "ok"
        except Exception as e:
            entry["bulk_out"] = str(e)
            entry["verdict"] = "out-failed"
            results.append(entry)
            continue
        resp = b""
        deadline = time.time() + wait_s
        while time.time() < deadline:
            try:
                chunk = peer.bulk_in(acm["ep_in"], 4096, retries=4)
            except Exception as e:
                # NAK = guest has nothing queued yet; on a
                # time-dilated guest a response can take many
                # wall seconds, so poll the full wait budget.
                entry["bulk_in_error"] = str(e)
                time.sleep(0.5)
                continue
            if chunk:
                resp += chunk
                if b"OK" in resp.upper() or \
                        b"ERROR" in resp.upper():
                    break
            else:
                time.sleep(0.5)
        entry["response_hex"] = resp.hex()
        entry["response_text"] = resp.decode("utf-8", "replace")
        entry["verdict"] = classify(resp)
        results.append(entry)
    return {"setup": setup, "results": results}


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--socket", default="/work/usb0.sock")
    ap.add_argument("--wait-pullup", type=float, default=4500.0)
    ap.add_argument("--wait-response", type=float, default=20.0)
    ap.add_argument("--command", action="append",
                    help="read-only AT command (repeatable); "
                         "default AT, ATI, AT+DEVCONINFO")
    args = ap.parse_args()
    commands = args.command or ["AT", "ATI", "AT+DEVCONINFO"]
    up = load_peer()
    peer = up.Peer(args.socket)
    st, _ = peer.cmd(up.ATTACH, 0, 1)
    print(f"at-probe: attach status={up.STATUS[st]}, "
          "waiting pullup", flush=True)
    if not peer.wait_pullup(args.wait_pullup):
        print(json.dumps({"verdict": "no-pullup"}), flush=True)
        return 1
    info = up.enumerate_gadget(peer)
    print(json.dumps({"enumeration": info}, indent=1), flush=True)
    acm = find_acm(info)
    if acm is None or acm["ep_in"] is None:
        print(json.dumps({"verdict": "no-acm-interface"}),
              flush=True)
        return 1
    out = {"acm": acm}
    out.update(probe(peer, acm, commands, args.wait_response))
    verdicts = [r["verdict"] for r in out["results"]]
    out["verdict"] = ("at-parser-live" if any(
        v in ("response", "error-response", "data")
        for v in verdicts) else "at-absent-silence")
    print(json.dumps(out, indent=1), flush=True)
    return 0


if __name__ == "__main__":
    sys.exit(main())
