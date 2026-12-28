#!/usr/bin/env python3
"""Unit tests for usb-peer.py control-transfer chunking.

Synthetic bridge replies only; no live enumeration is claimed.
Run: python3 contrib/r8q/test_usb_peer.py
"""
import importlib.util
import os
import struct
import unittest

HERE = os.path.dirname(os.path.abspath(__file__))
spec = importlib.util.spec_from_file_location(
    "usb_peer", os.path.join(HERE, "usb-peer.py"))
up = importlib.util.module_from_spec(spec)
spec.loader.exec_module(up)


class FakePeer(up.Peer):
    """Peer with cmd() replaced by a scripted reply queue."""

    def __init__(self, replies):
        self.replies = list(replies)
        self.calls = []

    def cmd(self, op, ep=0, flags=0, payload=b"", retries=200):
        self.calls.append((op, ep, payload))
        return self.replies.pop(0)


class ControlInCase(unittest.TestCase):
    def fetch_string(self, payload):
        # SETUP ok, one DATA_IN reply, status OUT queued.
        peer = FakePeer([(up.OK, b""), (up.OK, payload),
                         (up.QUEUED, b"")])
        data = peer.control_in(0x80, 6, 0x0301, 0x0409, 255)
        self.assertEqual(data, payload)
        # Exactly one DATA_IN poll, then the status stage: a
        # short reply must not be followed by NAK polling.
        self.assertEqual([c[0] for c in peer.calls],
                         [up.SETUP, up.DATA_IN_REQ, up.DATA_OUT])
        want = struct.unpack("<I", peer.calls[1][2])[0]
        self.assertEqual(want, 255)

    def test_short_string_below_maxpacket(self):
        self.fetch_string(bytes(range(18)))

    def test_short_string_exactly_maxpacket(self):
        # 64 bytes is not < 64: the old break condition missed it.
        self.fetch_string(bytes(range(64)))

    def test_short_string_above_maxpacket(self):
        self.fetch_string(bytes(range(100)))

    def test_full_wlength_then_status(self):
        peer = FakePeer([(up.OK, b""), (up.OK, bytes(255)),
                         (up.OK, b"")])
        data = peer.control_in(0x80, 6, 0x0301, 0x0409, 255)
        self.assertEqual(len(data), 255)
        self.assertEqual([c[0] for c in peer.calls],
                         [up.SETUP, up.DATA_IN_REQ, up.DATA_OUT])

    def test_zlp_data_stage_then_status(self):
        self.fetch_string(b"")


if __name__ == "__main__":
    unittest.main()
