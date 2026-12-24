#!/usr/bin/env python3
"""Router tests for mhi-qmi-bridge.py (no sockets, no QEMU)."""
import importlib.util
import os
import struct
import unittest

spec = importlib.util.spec_from_file_location(
    "bridge", os.path.join(os.path.dirname(__file__),
                           "mhi-qmi-bridge.py"))
bridge = importlib.util.module_from_spec(spec)
spec.loader.exec_module(bridge)


def qframe(chan, body):
    return bridge.frame(bytes([chan]) + body)


class RouterTest(unittest.TestCase):
    def setUp(self):
        self.log = []
        self.r = bridge.Router(qmi_out=12, qmi_in=13,
                               log=self.log.append)

    def test_qmi_out_reaches_sim(self):
        out = self.r.feed_qemu(qframe(12, b"\x01qmux"))
        self.assertEqual(out, [bridge.frame(b"\x01qmux")])
        self.assertEqual(self.r.dropped, 0)

    def test_other_chan_dropped_truthfully(self):
        out = self.r.feed_qemu(qframe(4, b"diag"))
        self.assertEqual(out, [])
        self.assertEqual(self.r.dropped, 1)
        self.assertIn("chan 4", self.log[0])

    def test_sim_answer_on_inbound_chan(self):
        out = self.r.feed_sim(bridge.frame(b"\x01resp"))
        self.assertEqual(out, [qframe(13, b"\x01resp")])

    def test_split_and_coalesced_frames(self):
        data = qframe(12, b"a") + qframe(12, b"bc")
        out = []
        for i in range(len(data)):
            out += self.r.feed_qemu(data[i:i + 1])
        self.assertEqual(out, [bridge.frame(b"a"),
                               bridge.frame(b"bc")])

    def test_bad_length_rejected(self):
        with self.assertRaises(ValueError):
            self.r.feed_qemu(struct.pack(">I", 0))


if __name__ == "__main__":
    unittest.main()
