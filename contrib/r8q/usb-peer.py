#!/usr/bin/env python3
"""USB host peer for the DWC3 virtual-host bridge.

Enumerates the guest gadget over the R8VH chardev protocol
(USB-SENSORS-KEYS.md), prints descriptors as JSON, and can
run one adb shell command when an adb function is present.
No descriptors are invented: everything printed came from
the guest configfs gadget.
"""
import argparse
import json
import socket
import struct
import sys
import time

MAGIC = 0x48563852
ATTACH, DETACH, RESET, SETUP, DATA_OUT, DATA_IN_REQ = 1, 2, 3, 4, 5, 6
REPLY, EVENT = 0x81, 0x82
OK, NAK, STALL, NOT_ATTACHED, OVERFLOW, BAD, QUEUED = range(7)
STATUS = ["ok", "nak", "stall", "not-attached", "overflow",
          "bad", "queued"]


class Peer:
    def __init__(self, path, timeout=30.0, connect_wait=1900.0):
        # Peer may start before QEMU creates the socket.
        deadline = time.time() + connect_wait
        while True:
            self.sock = socket.socket(socket.AF_UNIX,
                                      socket.SOCK_STREAM)
            self.sock.settimeout(timeout)
            try:
                self.sock.connect(path)
                break
            except (FileNotFoundError, ConnectionRefusedError):
                self.sock.close()
                if time.time() > deadline:
                    raise
                time.sleep(0.5)
        self.seq = 0
        self.pullup = None
        self.events = []

    def _recvn(self, n):
        buf = b""
        while len(buf) < n:
            chunk = self.sock.recv(n - len(buf))
            if not chunk:
                raise ConnectionError("bridge closed")
            buf += chunk
        return buf

    def _send(self, op, ep, flags, payload=b""):
        self.seq += 1
        hdr = struct.pack("<IBBBBII", MAGIC, 1, op, ep, flags,
                          len(payload), self.seq)[:16]
        # pack above is 4+1+1+1+1+4+4=16 with alignment off via <
        self.sock.sendall(hdr + payload)
        return self.seq

    def _recv_frame(self):
        hdr = self._recvn(16)
        magic, ver, op, ep, flags, length, seq = struct.unpack(
            "<IBBBBII", hdr)
        if magic != MAGIC or ver != 1:
            raise ConnectionError(f"bad frame magic={magic:x} ver={ver}")
        payload = self._recvn(length) if length else b""
        return op, ep, flags, seq, payload

    def cmd(self, op, ep=0, flags=0, payload=b"", retries=200):
        """One bridge command; NAK retries (guest TRB not queued)."""
        for attempt in range(retries):
            seq = self._send(op, ep, flags, payload)
            while True:
                rop, _rep, status, rseq, data = self._recv_frame()
                if rop == EVENT:
                    self.events.append(status)
                    self.pullup = (status == 1)
                    continue
                if rop == REPLY and rseq == seq:
                    break
            if status in (NAK, NOT_ATTACHED) and \
                    attempt + 1 < retries:
                # NOT_ATTACHED right after pullup/RESET is
                # the guest still processing connect events
                # (run221); bounded retry, truthful after.
                time.sleep(0.5)
                continue
            return status, data
        return NAK, b""

    def wait_pullup(self, timeout=600.0):
        if self.pullup:
            return True  # event consumed during ATTACH cmd
        deadline = time.time() + timeout
        self.sock.settimeout(5.0)
        try:
            while time.time() < deadline:
                try:
                    op, _ep, flags, _seq, _data = self._recv_frame()
                except (socket.timeout, TimeoutError):
                    continue
                if op == EVENT:
                    self.events.append(flags)
                    self.pullup = (flags == 1)
                    if self.pullup:
                        return True
            return False
        finally:
            self.sock.settimeout(30.0)

    def control_in(self, bm, req, value, index, length):
        setup = struct.pack("<BBHHH", bm, req, value, index, length)
        st, _ = self.cmd(SETUP, 0, 0, setup, retries=1200)
        # QUEUED: setup held until guest queues EP0 TRB
        # (run221 pullup race); data stage retries on NAK.
        if st not in (OK, QUEUED):
            raise IOError(f"setup in req={req} status={STATUS[st]}")
        data = b""
        while len(data) < length:
            want = length - len(data)
            st, chunk = self.cmd(DATA_IN_REQ, 0x80, 0,
                                 struct.pack("<I", want), retries=1200)
            if st != OK:
                raise IOError(f"data in req={req} status={STATUS[st]}")
            if not chunk:
                break
            data += chunk
            # Bridge replies are transfer-level, not packet-level:
            # the model returns min(want, TRB chain remaining), so
            # a short reply means the data stage is exhausted
            # (short packet/ZLP on the wire), whatever its size.
            # Breaking only below the 64-byte EP0 maxpacket left
            # a 64..254-byte reply to a wLength=255 string fetch
            # polling DATA_IN on NAK for the full retry budget.
            if len(chunk) < want:
                break
        st, _ = self.cmd(DATA_OUT, 0, 0, b"")  # status stage
        if st not in (OK, QUEUED):
            raise IOError(f"status out req={req} status={STATUS[st]}")
        return data

    def control_out(self, bm, req, value, index, data=b""):
        setup = struct.pack("<BBHHH", bm, req, value, index, len(data))
        st, _ = self.cmd(SETUP, 0, 0, setup, retries=1200)
        if st not in (OK, QUEUED):
            raise IOError(f"setup out req={req} status={STATUS[st]}")
        if data:
            st, _ = self.cmd(DATA_OUT, 0, 0, data)
            if st not in (OK, QUEUED):
                raise IOError(f"data out req={req} status={STATUS[st]}")
        st, _ = self.cmd(DATA_IN_REQ, 0x80, 0, struct.pack("<I", 0))
        if st != OK:
            raise IOError(f"status in req={req} status={STATUS[st]}")

    def bulk_out(self, ep, data):
        for off in range(0, max(len(data), 1), 16384):
            st, _ = self.cmd(DATA_OUT, ep, 0, data[off:off + 16384])
            if st not in (OK, QUEUED):
                raise IOError(f"bulk out ep={ep:#x} status={STATUS[st]}")

    def bulk_in(self, ep, want, retries=200):
        st, data = self.cmd(DATA_IN_REQ, ep, 0,
                            struct.pack("<I", want), retries=retries)
        if st != OK:
            raise IOError(f"bulk in ep={ep:#x} status={STATUS[st]}")
        return data


def parse_config(data):
    ifaces, cur = [], None
    off = 0
    while off + 2 <= len(data):
        ln, typ = data[off], data[off + 1]
        if ln < 2 or off + ln > len(data):
            break
        d = data[off:off + ln]
        if typ == 4 and ln >= 9:  # interface
            cur = {"number": d[2], "alt": d[3], "class": d[5],
                   "subclass": d[6], "protocol": d[7],
                   "string_idx": d[8], "endpoints": []}
            ifaces.append(cur)
        elif typ == 5 and ln >= 7 and cur is not None:  # endpoint
            cur["endpoints"].append(
                {"addr": d[2], "type": d[3] & 3,
                 "max_packet": struct.unpack("<H", d[4:6])[0]})
        off += ln
    return ifaces


def enumerate_gadget(peer, bus_reset=False):
    # No bus RESET by default: pullup announce already sent
    # USBRESET+CONNDONE.  A second RESET races the guest
    # re-queueing its ep0 SETUP TRB and can drop pullup
    # (run221 setup not-attached / DATA_IN NAK deadlock).
    if bus_reset:
        peer.cmd(RESET)
    dev = peer.control_in(0x80, 6, 0x0100, 0, 18)
    if len(dev) < 18:
        raise IOError(f"short device descriptor {dev.hex()}")
    vid, pid = struct.unpack("<HH", dev[8:12])
    info = {"vid": f"{vid:04x}", "pid": f"{pid:04x}",
            "class": dev[4], "subclass": dev[5], "protocol": dev[6],
            "ep0_max": dev[7], "num_configs": dev[17],
            "device_desc": dev.hex()}
    peer.control_out(0x00, 5, 1, 0)  # SET_ADDRESS 1
    cfg_head = peer.control_in(0x80, 6, 0x0200, 0, 9)
    total = struct.unpack("<H", cfg_head[2:4])[0]
    cfg = peer.control_in(0x80, 6, 0x0200, 0, total)
    info["config_value"] = cfg[5]
    info["config_desc"] = cfg.hex()
    info["interfaces"] = parse_config(cfg)

    def string(idx):
        if not idx:
            return None
        try:
            raw = peer.control_in(0x80, 6, 0x0300 | idx, 0x0409, 255)
            return raw[2:].decode("utf-16-le", "replace")
        except (IOError, ConnectionError):
            return None

    info["manufacturer"] = string(dev[14])
    info["product"] = string(dev[15])
    info["serial"] = string(dev[16])
    for iface in info["interfaces"]:
        iface["string"] = string(iface.pop("string_idx"))
    peer.control_out(0x00, 9, info["config_value"], 0)  # SET_CONFIG
    return info


ADB_CNXN, ADB_OPEN, ADB_OKAY, ADB_WRTE, ADB_CLSE = (
    0x4e584e43, 0x4e45504f, 0x59414b4f, 0x45545257, 0x45534c43)


def adb_packet(cmd, arg0, arg1, payload=b""):
    return struct.pack("<IIIIII", cmd, arg0, arg1, len(payload),
                       sum(payload) & 0xffffffff, cmd ^ 0xffffffff) + payload


def adb_shell(peer, info, command, timeout=120.0):
    iface = next((i for i in info["interfaces"]
                  if i["class"] == 0xff and i["subclass"] == 0x42
                  and i["protocol"] == 1), None)
    if iface is None:
        raise IOError("no adb interface in config")
    ep_in = next(e["addr"] for e in iface["endpoints"] if e["addr"] & 0x80)
    ep_out = next(e["addr"] for e in iface["endpoints"]
                  if not e["addr"] & 0x80)
    peer.bulk_out(ep_out, adb_packet(ADB_CNXN, 0x01000000, 256 * 1024,
                                     b"host::\0"))
    buf = b""
    local_id = 1
    opened = False
    out = b""
    deadline = time.time() + timeout
    while time.time() < deadline:
        chunk = peer.bulk_in(ep_in, 65536, retries=40)
        if not chunk:
            continue
        buf += chunk
        while len(buf) >= 24:
            cmd, arg0, arg1, ln = struct.unpack("<IIII", buf[:16])
            if len(buf) < 24 + ln:
                break
            payload = buf[24:24 + ln]
            buf = buf[24 + ln:]
            if cmd == ADB_CNXN and not opened:
                peer.bulk_out(ep_out, adb_packet(
                    ADB_OPEN, local_id, 0,
                    f"shell:{command}\0".encode()))
                opened = True
            elif cmd == ADB_OKAY:
                pass
            elif cmd == ADB_WRTE:
                out += payload
                peer.bulk_out(ep_out, adb_packet(ADB_OKAY, local_id, arg0))
            elif cmd == ADB_CLSE:
                return out.decode("utf-8", "replace")
    raise TimeoutError(f"adb shell timeout, partial={out!r}")


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--socket", default="/work/usb0.sock")
    ap.add_argument("--wait-pullup", type=float, default=900.0)
    ap.add_argument("--adb-shell", metavar="CMD")
    ap.add_argument("--bus-reset", action="store_true",
                    help="send bus RESET before enumeration "
                         "(default off: pullup announce did)")
    ap.add_argument("--attach-only", action="store_true",
                    help="attach and hold (cable present), no enumeration")
    args = ap.parse_args()
    peer = Peer(args.socket)
    # Cable first, as on hardware: ATTACH raises VBUS/CC in
    # the MAX77705 model; the guest Type-C manager then
    # enables the gadget and pullup follows.  Waiting for
    # pullup before attaching deadlocks that sequence.
    st, _ = peer.cmd(ATTACH, 0, 1)  # HS
    print(f"usb-peer: attach status={STATUS[st]}, "
          "waiting pullup", flush=True)
    if args.attach_only:
        while True:
            time.sleep(3600)
    if not peer.wait_pullup(args.wait_pullup):
        print("usb-peer: no pullup (truthful absent)", flush=True)
        return 1
    info = enumerate_gadget(peer, bus_reset=args.bus_reset)
    print(json.dumps(info, indent=1), flush=True)
    if args.adb_shell:
        print("--- adb shell ---", flush=True)
        print(adb_shell(peer, info, args.adb_shell), flush=True)
    return 0


if __name__ == "__main__":
    sys.exit(main())
