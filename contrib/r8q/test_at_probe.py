#!/usr/bin/env python3
import importlib.util
import unittest
from pathlib import Path

spec = importlib.util.spec_from_file_location(
    "at_probe", Path(__file__).with_name("at-probe.py"))
ap = importlib.util.module_from_spec(spec)
spec.loader.exec_module(ap)

INFO = {"interfaces": [
    {"number": 0, "class": 6, "endpoints": [{"addr": 0x81},
                                            {"addr": 0x01}]},
    {"number": 1, "class": 2, "endpoints": [{"addr": 0x84}]},
    {"number": 2, "class": 0x0a, "endpoints": [{"addr": 0x83},
                                                {"addr": 0x02}]},
    {"number": 3, "class": 0xff, "endpoints": [{"addr": 0x85},
                                                {"addr": 0x03}]},
]}


class FakePeer:
    def __init__(self, replies):
        self.replies = list(replies)
        self.sent = []

    def control_out(self, *a):
        pass

    def bulk_out(self, ep, data):
        self.sent.append((ep, data))

    def bulk_in(self, ep, want, retries=4):
        return self.replies.pop(0) if self.replies else b""


class TestAtProbe(unittest.TestCase):
    def test_find_acm(self):
        self.assertEqual(ap.find_acm(INFO),
                         {"ctrl_iface": 1, "data_iface": 2,
                          "ep_in": 0x83, "ep_out": 0x02})

    def test_no_acm(self):
        self.assertIsNone(ap.find_acm({"interfaces": []}))

    def test_classify(self):
        self.assertEqual(ap.classify(b""), "silence")
        self.assertEqual(ap.classify(b"\r\nOK\r\n"), "response")
        self.assertEqual(ap.classify(b"ERROR"), "error-response")

    def test_refuses_state_changing(self):
        with self.assertRaises(ValueError):
            ap.probe(FakePeer([]), ap.find_acm(INFO),
                     ["AT+SWATD=0"], wait_s=0.1)

    def test_probe_live_and_silence(self):
        peer = FakePeer([b"AT\r\r\nOK\r\n"])
        out = ap.probe(peer, ap.find_acm(INFO), ["AT"],
                       wait_s=2.0)
        self.assertEqual(out["results"][0]["verdict"], "response")
        self.assertEqual(peer.sent, [(0x02, b"AT\r")])
        out = ap.probe(FakePeer([]), ap.find_acm(INFO), ["ATI"],
                       wait_s=0.6)
        self.assertEqual(out["results"][0]["verdict"], "silence")


if __name__ == "__main__":
    unittest.main()
