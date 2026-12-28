#!/usr/bin/env python3
"""Unit tests for guest-usb-daemon.py, synthetic guest only.

No live guest/adb claim.  Run:
python3 contrib/r8q/test_guest_usb_daemon.py
"""
import importlib.util
import json
import os
import socket
import struct
import tempfile
import threading
import time
import unittest

HERE = os.path.dirname(os.path.abspath(__file__))
spec = importlib.util.spec_from_file_location(
    "guest_usb_daemon", os.path.join(HERE,
                                     "guest-usb-daemon.py"))
gd = importlib.util.module_from_spec(spec)
spec.loader.exec_module(gd)
up, ui = gd.up, gd.ui

DEV = bytes.fromhex("1201100200000040e8046068000c01020301")


def iface(num, cls, sub, proto, eps):
    out = struct.pack("BBBBBBBBB", 9, 4, num, 0, len(eps),
                      cls, sub, proto, 0)
    for addr, typ, mp in eps:
        out += struct.pack("<BBBBHB", 7, 5, addr, typ, mp, 0)
    return out


def config(with_adb):
    ifaces = [
        iface(0, 6, 1, 1, [(0x81, 2, 512), (0x01, 2, 512),
                           (0x82, 3, 28)]),
        iface(1, 2, 2, 1, [(0x84, 3, 16)]),
        iface(2, 10, 0, 0, [(0x83, 2, 512), (0x02, 2, 512)]),
    ]
    if with_adb:
        ifaces.append(iface(3, 0xff, 0x42, 1,
                            [(0x85, 2, 512), (0x03, 2, 512)]))
    else:
        ifaces.append(iface(3, 0xff, 0x40, 2,
                            [(0x85, 2, 512), (0x03, 2, 512)]))
    body = b"".join(ifaces)
    return struct.pack("<BBHBBBBB", 9, 2, 9 + len(body), 4, 1,
                       0, 0xc0, 50) + body


def usb_string(s):
    raw = s.encode("utf-16-le")
    return bytes([len(raw) + 2, 3]) + raw


class FakePeer:
    def __init__(self, with_adb=False):
        self.pullup = False
        self.events = []
        self.cfg = config(with_adb)
        self.cmds = []

    def cmd(self, op, ep=0, flags=0, payload=b"", retries=200):
        self.cmds.append(op)
        return up.OK, b""

    def wait_pullup(self, timeout=600.0):
        return self.pullup

    def control_in(self, bm, req, value, index, length):
        if value == 0x0100:
            return DEV[:length]
        if value == 0x0200:
            return self.cfg[:length]
        if value >> 8 == 3:
            return usb_string(
                {1: "SAMSUNG", 2: "SAMSUNG_Android",
                 3: "00000000afafaf00"}[value & 0xff])[:length]
        raise IOError("unexpected control_in")

    def control_out(self, bm, req, value, index, data=b""):
        pass


class FakeBridge:
    """Bridge + fake guest adbd on bulk eps 3(out)/5(in)."""

    def __init__(self, with_adb=False, auth=False):
        self.peer = FakePeer(with_adb)
        self.info = None
        self.max_packet = {}
        self.lock = threading.Lock()
        self.auth = auth
        self.guest_in = bytearray()   # guest -> daemon
        self.cond = threading.Condition()
        self.guest_got = []           # daemon -> guest packets
        self.disarms = 0

    def disarm(self):
        self.disarms += 1
        self.info = None

    def poll_pullup(self):
        return self.peer.pullup

    def transfer(self, ep, direction, data_out, length,
                 flags, abort):
        if direction == ui.DIR_OUT:
            packets, _ = gd.parse_adb_packets(data_out)
            for cmd, arg0, arg1, payload in packets:
                self.guest_got.append((cmd, arg0, arg1, payload))
                with self.cond:
                    if cmd == gd.ADB_CNXN:
                        if self.auth:
                            self.guest_in += gd.adb_packet(
                                gd.ADB_AUTH, 1, 0, b"\0" * 20)
                        else:
                            self.guest_in += gd.adb_packet(
                                gd.ADB_CNXN, gd.ADB_VERSION,
                                gd.ADB_MAXDATA,
                                b"device::ro.product.name=r8q\0")
                    elif cmd == gd.ADB_OPEN:
                        self.guest_in += gd.adb_packet(
                            gd.ADB_OKAY, 99, arg0)
                        self.guest_in += gd.adb_packet(
                            gd.ADB_WRTE, 99, arg0, b"hello\n")
                        self.guest_in += gd.adb_packet(
                            gd.ADB_CLSE, 99, arg0)
                    self.cond.notify_all()
            return 0, b""
        with self.cond:
            while not self.guest_in:
                if abort is not None and abort.is_set():
                    return None, b""
                self.cond.wait(0.02)
            data = bytes(self.guest_in[:length])
            del self.guest_in[:len(data)]
            return 0, data


def free_port():
    s = socket.socket()
    s.bind(("127.0.0.1", 0))
    port = s.getsockname()[1]
    s.close()
    return port


class DaemonCase(unittest.TestCase):
    def make(self, bridge):
        tmp = tempfile.mkdtemp()
        sock = os.path.join(tmp, "usb0.sock")
        open(sock, "w").close()  # existence check only
        self.status_file = os.path.join(tmp, "status.json")
        cfg = {"socket": sock,
               "usbip_listen": f"127.0.0.1:{free_port()}",
               "adb_listen": f"127.0.0.1:{free_port()}",
               "busid": "1-1", "status_file": self.status_file,
               "poll_s": 0.01, "backoff_min": 0.01,
               "backoff_max": 0.05, "adb_timeout": 5.0}
        self.daemon = gd.GuestUsbDaemon(
            cfg, bridge_factory=lambda path: bridge,
            log=lambda m: None)
        self.bridge = bridge
        return self.daemon

    def drive(self, want, steps=20):
        for _ in range(steps):
            if self.daemon.state == want:
                return
            self.daemon.step()
        self.assertEqual(self.daemon.state, want)

    def tearDown(self):
        if hasattr(self, "daemon"):
            self.daemon.stop_event.set()
            self.daemon.shutdown()

    def test_down_booting_enumerated_adb_absent(self):
        d = self.make(FakeBridge(with_adb=False))
        self.assertEqual(d.state, "down")
        d.step()
        self.assertEqual(d.state, "booting")
        d.step()  # no pullup yet: truthful booting
        self.assertEqual(d.state, "booting")
        self.bridge.peer.pullup = True
        self.drive("enumerated")
        self.assertEqual(d.adb.state, "absent")
        self.assertIn("no adb interface", d.adb.reason)
        self.assertTrue(d.server.ready)
        with open(self.status_file) as f:
            status = json.load(f)
        self.assertEqual(status["state"], "enumerated")
        self.assertEqual(status["guest"]["vid"], "04e8")
        self.assertEqual(status["adb"]["state"], "absent")
        self.assertTrue(status["usbip"]["ready"])

    def test_missing_socket_stays_down(self):
        d = self.make(FakeBridge())
        os.unlink(d.cfg["socket"])
        d.step()
        self.assertEqual(d.state, "down")
        self.assertIsNone(d.bridge)

    def test_bridge_connect_failure_backoff(self):
        d = self.make(FakeBridge())
        d.bridge_factory = lambda path: (_ for _ in ()).throw(
            ConnectionRefusedError("stale socket"))
        d.step()
        self.assertEqual(d.state, "down")
        self.assertIn("stale socket", d.last_error)
        self.assertGreater(d.next_try, time.time() - 1)

    def test_adb_ready_and_shell_proxy(self):
        d = self.make(FakeBridge(with_adb=True))
        d.start_servers()
        self.bridge.peer.pullup = True
        self.drive("adb-ready")
        self.assertEqual(d.adb.state, "ready")
        host, port = d.cfg["adb_listen"].rsplit(":", 1)
        c = socket.create_connection((host, int(port)),
                                     timeout=10)
        buf = b""

        def recv_pkt():
            nonlocal buf
            while True:
                packets, buf = gd.parse_adb_packets(buf)
                if packets:
                    # one at a time; keep the rest buffered
                    rest = b"".join(
                        gd.adb_packet(*p) for p in packets[1:])
                    buf = rest + buf
                    return packets[0]
                chunk = c.recv(65536)
                self.assertTrue(chunk, "adb endpoint closed")
                buf += chunk

        c.sendall(gd.adb_packet(gd.ADB_CNXN, gd.ADB_VERSION,
                                gd.ADB_MAXDATA, b"host::\0"))
        cmd, _a0, _a1, payload = recv_pkt()
        self.assertEqual(cmd, gd.ADB_CNXN)
        self.assertIn(b"r8q", payload)  # guest banner passthrough
        c.sendall(gd.adb_packet(gd.ADB_OPEN, 7, 0,
                                b"shell:id\0"))
        cmd, daemon_id, arg1, _ = recv_pkt()
        self.assertEqual((cmd, arg1), (gd.ADB_OKAY, 7))
        cmd, arg0, arg1, payload = recv_pkt()
        self.assertEqual((cmd, arg0, arg1, payload),
                         (gd.ADB_WRTE, daemon_id, 7, b"hello\n"))
        c.sendall(gd.adb_packet(gd.ADB_OKAY, 7, daemon_id))
        cmd, arg0, arg1, _ = recv_pkt()
        self.assertEqual((cmd, arg0, arg1),
                         (gd.ADB_CLSE, daemon_id, 7))
        c.close()
        # Client OKAY reached the guest with guest-side ids.
        okays = []
        for _ in range(100):
            okays = [p for p in self.bridge.guest_got
                     if p[0] == gd.ADB_OKAY]
            if okays:
                break
            time.sleep(0.02)
        self.assertEqual(len(okays), 1)
        self.assertEqual(okays[0][2], 99)

    def test_adb_auth_required_truthful(self):
        d = self.make(FakeBridge(with_adb=True, auth=True))
        self.bridge.peer.pullup = True
        self.drive("enumerated")
        self.assertEqual(d.adb.state, "auth-required")
        self.assertIn("no signing key", d.adb.reason)
        self.assertTrue(d.server.ready)  # USB/IP still serving

    def test_pullup_loss_cycles_and_reenumerates(self):
        d = self.make(FakeBridge(with_adb=False))
        self.bridge.peer.pullup = True
        self.drive("enumerated")
        self.bridge.peer.pullup = False
        d.step()
        self.assertEqual(d.state, "booting")
        self.assertFalse(d.server.ready)
        self.assertGreaterEqual(d.counters["cable_cycles"], 1)
        d.next_try = 0
        self.bridge.peer.pullup = True
        self.drive("enumerated")
        self.assertEqual(d.counters["enumerations"], 2)

    def test_usbip_import_pauses_container_adb(self):
        d = self.make(FakeBridge(with_adb=True))
        d.start_servers()
        self.bridge.peer.pullup = True
        self.drive("adb-ready")
        host, port = d.cfg["usbip_listen"].rsplit(":", 1)
        c = socket.create_connection((host, int(port)),
                                     timeout=10)
        c.sendall(struct.pack(">HHI", ui.VERSION,
                              ui.OP_REQ_IMPORT, 0) +
                  ui._pad("1-1", 32))
        hdr = b""
        while len(hdr) < 8:
            hdr += c.recv(8 - len(hdr))
        _ver, code, status = struct.unpack(">HHI", hdr)
        self.assertEqual((code, status), (ui.OP_REP_IMPORT, 0))
        dev = b""
        while len(dev) < 0x138:
            dev += c.recv(0x138 - len(dev))
        self.assertTrue(d.usbip_imported)
        # Container adb refused while host owns the gadget.
        ahost, aport = d.cfg["adb_listen"].rsplit(":", 1)
        a = socket.create_connection((ahost, int(aport)),
                                     timeout=10)
        a.sendall(gd.adb_packet(gd.ADB_CNXN, gd.ADB_VERSION,
                                gd.ADB_MAXDATA, b"host::\0"))
        self.assertEqual(a.recv(4096), b"")
        a.close()
        c.close()  # release -> cable cycle -> re-enumerate
        for _ in range(100):
            if d.state == "booting":
                break
            time.sleep(0.02)
        self.assertEqual(d.state, "booting")
        self.assertFalse(d.usbip_imported)
        d.next_try = 0
        self.drive("adb-ready")

    def test_adb_packet_parsing(self):
        pkt = gd.adb_packet(gd.ADB_WRTE, 1, 2, b"abc")
        packets, rest = gd.parse_adb_packets(pkt[:10])
        self.assertEqual((packets, rest), ([], pkt[:10]))
        packets, rest = gd.parse_adb_packets(pkt + b"x")
        self.assertEqual(packets, [(gd.ADB_WRTE, 1, 2, b"abc")])
        self.assertEqual(rest, b"x")
        bad = bytearray(pkt)
        bad[20] ^= 0xff
        with self.assertRaises(ValueError):
            gd.parse_adb_packets(bytes(bad))


if __name__ == "__main__":
    unittest.main()
