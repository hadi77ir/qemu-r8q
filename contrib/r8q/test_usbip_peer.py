#!/usr/bin/env python3
"""Unit tests for usbip-peer.py with a synthetic vhci client.

Fake bridge only; no live guest enumeration is claimed.
Run: python3 contrib/r8q/test_usbip_peer.py
"""
import errno
import importlib.util
import os
import socket
import struct
import threading
import unittest

HERE = os.path.dirname(os.path.abspath(__file__))
spec = importlib.util.spec_from_file_location(
    "usbip_peer", os.path.join(HERE, "usbip-peer.py"))
ui = importlib.util.module_from_spec(spec)
spec.loader.exec_module(ui)

DEV = bytes.fromhex("1201100200000040e8046068000c01020301")
CFG = bytes.fromhex(
    "09028800040100c032"          # config, total 0x88, 4 ifaces
    "0904000002ff000000"          # placeholder replaced below
)
# Build a config with MTP + CDC ACM shapes like run239.
def iface(num, cls, sub, proto, eps):
    out = struct.pack("BBBBBBBBB", 9, 4, num, 0, len(eps),
                      cls, sub, proto, 0)
    for addr, typ, mp in eps:
        out += struct.pack("<BBBBHB", 7, 5, addr, typ, mp, 0)
    return out

_body = b"".join([
    iface(0, 6, 1, 1, [(0x81, 2, 512), (0x01, 2, 512),
                       (0x82, 3, 28)]),
    iface(1, 2, 2, 1, [(0x84, 3, 16)]),
    iface(2, 10, 0, 0, [(0x83, 2, 512), (0x02, 2, 512)]),
    iface(3, 0xff, 0x40, 2, [(0x85, 2, 512), (0x03, 2, 512)]),
])
CFG = struct.pack("<BBHBBBBB", 9, 2, 9 + len(_body), 4, 1, 0,
                  0xc0, 50) + _body


class FakeBridge:
    def __init__(self):
        self.info = {
            "vid": "04e8", "pid": "6860", "config_value": 1,
            "device_desc": DEV.hex(), "config_desc": CFG.hex(),
            "interfaces": ui.up.parse_config(CFG),
            "product": "SAMSUNG_Android",
        }
        self.out = []
        self.block_in = threading.Event()

    def arm(self, wait_pullup=900.0):
        return self.info

    def disarm(self):
        pass

    def control(self, setup, data_out, abort):
        bm, req, val, _idx, wlen = struct.unpack("<BBHHH", setup)
        if bm & 0x80 and req == 6 and val == 0x0100:
            return 0, DEV[:wlen]
        if req == 0xfe:  # stall probe
            return -errno.EPIPE, b""
        return 0, b""

    def transfer(self, ep, direction, data_out, length,
                 flags, abort):
        if direction == ui.DIR_OUT:
            self.out.append((ep, data_out))
            return 0, b""
        if ep == 4:  # interrupt IN that only unlink ends
            while not abort.is_set():
                abort.wait(0.01)
            return None, b""
        return 0, b"bulk-in-data"[:length]


def recvn(conn, n):
    buf = b""
    while len(buf) < n:
        chunk = conn.recv(n - len(buf))
        if not chunk:
            raise ConnectionError("closed")
        buf += chunk
    return buf


class UsbipCase(unittest.TestCase):
    def setUp(self):
        self.bridge = FakeBridge()
        self.server = ui.Server(self.bridge)
        self.srv = socket.socket()
        self.srv.setsockopt(socket.SOL_SOCKET,
                            socket.SO_REUSEADDR, 1)
        self.srv.bind(("127.0.0.1", 0))
        self.srv.listen(8)
        self.port = self.srv.getsockname()[1]
        self.thread = threading.Thread(target=self._accept,
                                       daemon=True)
        self.thread.start()

    def _accept(self):
        while True:
            try:
                conn, addr = self.srv.accept()
            except OSError:
                return
            threading.Thread(target=self.server._handle,
                             args=(conn, addr),
                             daemon=True).start()

    def tearDown(self):
        self.srv.close()

    def connect(self):
        c = socket.create_connection(("127.0.0.1", self.port),
                                     timeout=10)
        return c

    def import_dev(self):
        c = self.connect()
        c.sendall(struct.pack(">HHI", ui.VERSION,
                              ui.OP_REQ_IMPORT, 0) +
                  ui._pad("1-1", 32))
        ver, code, status = struct.unpack(">HHI", recvn(c, 8))
        self.assertEqual((code, status), (ui.OP_REP_IMPORT, 0))
        dev = recvn(c, 0x138)
        vid, pid = struct.unpack(">HH", dev[0x12c:0x130])
        self.assertEqual((vid, pid), (0x04e8, 0x6860))
        return c

    def submit(self, c, seq, direction, ep, length,
               setup=b"\0" * 8, payload=b"", num_packets=-1,
               flags=0):
        c.sendall(struct.pack(">IIIIIiiiiI8s", ui.CMD_SUBMIT,
                              seq, 0x00010001, direction, ep,
                              flags, length, 0, num_packets, 0,
                              setup) + payload)
        if num_packets > 0:
            c.sendall(b"\0" * (num_packets * 16))

    def read_ret(self, c):
        hdr = recvn(c, 48)
        cmd, seq, _d, _dir, _ep, status, actual = struct.unpack(
            ">IIIIIii", hdr[:28])
        data = recvn(c, actual) if cmd == ui.RET_SUBMIT \
            and actual > 0 and status == 0 else b""
        # OUT ret actual is bytes consumed, no payload follows;
        # caller distinguishes via direction it submitted.
        return cmd, seq, status, actual, data

    def test_devlist(self):
        c = self.connect()
        c.sendall(struct.pack(">HHI", ui.VERSION,
                              ui.OP_REQ_DEVLIST, 0))
        ver, code, status, n = struct.unpack(">HHII",
                                             recvn(c, 12))
        self.assertEqual((ver, code, status, n),
                         (ui.VERSION, ui.OP_REP_DEVLIST, 0, 1))
        dev = recvn(c, 0x138 + 4 * 4)
        self.assertEqual(dev[256:259], b"1-1")
        vid, pid = struct.unpack(">HH", dev[0x12c:0x130])
        self.assertEqual((vid, pid), (0x04e8, 0x6860))
        self.assertEqual(dev[0x137], 4)  # bNumInterfaces
        c.close()

    def test_import_unknown_busid_rejected(self):
        c = self.connect()
        c.sendall(struct.pack(">HHI", ui.VERSION,
                              ui.OP_REQ_IMPORT, 0) +
                  ui._pad("9-9", 32))
        _v, code, status = struct.unpack(">HHI", recvn(c, 8))
        self.assertEqual((code, status), (ui.OP_REP_IMPORT, 1))
        c.close()

    def test_control_get_descriptor_and_stall(self):
        c = self.import_dev()
        setup = struct.pack("<BBHHH", 0x80, 6, 0x0100, 0, 18)
        self.submit(c, 10, ui.DIR_IN, 0, 18, setup=setup)
        cmd, seq, status, actual, data = self.read_ret(c)
        self.assertEqual((cmd, seq, status, actual),
                         (ui.RET_SUBMIT, 10, 0, 18))
        self.assertEqual(data, DEV)
        setup = struct.pack("<BBHHH", 0x80, 0xfe, 0, 0, 4)
        self.submit(c, 11, ui.DIR_IN, 0, 4, setup=setup)
        cmd, seq, status, actual, _ = self.read_ret(c)
        self.assertEqual((seq, status), (11, -errno.EPIPE))
        c.close()

    def test_bulk_out_and_in(self):
        c = self.import_dev()
        self.submit(c, 20, ui.DIR_OUT, 1, 5, payload=b"hello")
        hdr = recvn(c, 48)
        cmd, seq, _d, _dir, _ep, status, actual = struct.unpack(
            ">IIIIIii", hdr[:28])
        self.assertEqual((cmd, seq, status, actual),
                         (ui.RET_SUBMIT, 20, 0, 5))
        self.assertEqual(self.bridge.out, [(1, b"hello")])
        self.submit(c, 21, ui.DIR_IN, 1, 64)
        cmd, seq, status, actual, data = self.read_ret(c)
        self.assertEqual((seq, status, data),
                         (21, 0, b"bulk-in-data"))
        c.close()

    def test_unlink_pending_interrupt_in(self):
        c = self.import_dev()
        self.submit(c, 30, ui.DIR_IN, 4, 16)
        c.sendall(struct.pack(">IIIIIi24s", ui.CMD_UNLINK, 31,
                              0x00010001, 0, 0, 30, b""))
        hdr = recvn(c, 48)
        cmd, seq, _d, _dir, _ep, status = struct.unpack(
            ">IIIIIi", hdr[:24])
        self.assertEqual((cmd, seq, status),
                         (ui.RET_UNLINK, 31, -errno.ECONNRESET))
        c.close()

    def test_unlink_before_submit_tombstone(self):
        c = self.import_dev()
        # vhci tx race: UNLINK for seq 41 before SUBMIT 41.
        c.sendall(struct.pack(">IIIIIi24s", ui.CMD_UNLINK, 40,
                              0x00010001, 0, 0, 41, b""))
        self.submit(c, 41, ui.DIR_IN, 1, 64)
        hdr = recvn(c, 48)
        cmd, seq, _d, _dir, _ep, status = struct.unpack(
            ">IIIIIi", hdr[:24])
        self.assertEqual((cmd, seq, status),
                         (ui.RET_UNLINK, 40, -errno.ECONNRESET))
        c.close()

    def test_iso_rejected_truthfully(self):
        c = self.import_dev()
        self.submit(c, 50, ui.DIR_IN, 1, 192, num_packets=3)
        hdr = recvn(c, 48)
        cmd, seq, _d, _dir, _ep, status, actual = struct.unpack(
            ">IIIIIii", hdr[:28])
        self.assertEqual((seq, status),
                         (50, -errno.EOPNOTSUPP))
        c.close()


if __name__ == "__main__":
    unittest.main()
