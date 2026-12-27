#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""sdx55-sim separate-hardware state machine tests."""
import importlib.util
import json
import os
import struct
import unittest

HERE = os.path.dirname(os.path.abspath(__file__))


def load(name, fn):
    spec = importlib.util.spec_from_file_location(
        name, os.path.join(HERE, fn))
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod


sdx = load("sdx55_sim", "sdx55-sim.py")
qmi = load("qmi_sim", "qmi-sim.py")


def states(frames):
    out = []
    for f in frames:
        (ln,) = struct.unpack(">I", f[:4])
        assert ln == len(f) - 4
        if f[4] == sdx.CONTROL_CHAN:
            out.append(json.loads(f[5:]))
    return out


def ctl(sim, obj):
    return states(sim.feed_control(obj))


def boot_to_amss(sim):
    ctl(sim, {"type": "ap2mdm_status", "level": True})
    ctl(sim, {"type": "tick", "virtual_ms": 50})     # pbl -> sbl
    ctl(sim, {"type": "bhi_image", "addr": 0x80000000,
              "size": 1234, "seq": 6})
    out = ctl(sim, {"type": "tick", "virtual_ms": 150})
    assert out[-1]["ee"] == 1  # SBL after first descriptor
    ctl(sim, {"type": "perst_asserted", "level": False})
    ctl(sim, {"type": "ltssm_en", "level": True})
    frames = sim.feed_control({"type": "mhi_state",
                               "state": "m0"})
    # Dwell in SBL: Sahara HELLO on chan3, AMSS only
    # after DONE (esoc req=1 IMG transfer, run217).
    assert sim.boot == "sbl"
    assert any(f[4] == sdx.SAHARA_DL for f in frames)
    sim.feed_mhi(sdx.SAHARA_UL, struct.pack(
        "<12I", sdx.SAHARA_HELLO_RESP, 48, 2, 1, 0, 0,
        0, 0, 0, 0, 0, 0))
    sim.feed_mhi(sdx.SAHARA_UL, bytes(sdx.SAHARA_READ_LEN))
    done = sim.feed_mhi(sdx.SAHARA_UL, struct.pack(
        "<2I", sdx.SAHARA_DONE, 8))
    assert sim.boot == "amss"
    frames = sim.feed_control({"type": "mhi_state",
                               "state": "m0"})
    assert any(f[4] == sdx.EFS_DL for f in frames)
    sim.feed_mhi(sdx.EFS_UL, struct.pack(
        "<12I", sdx.SAHARA_HELLO_RESP, 48, 2, 1, 0, 2,
        0, 0, 0, 0, 0, 0))
    sim.feed_mhi(sdx.EFS_UL, struct.pack(
        "<4I", sdx.SAHARA_MEM_READ, 16,
        sdx.EFS_TABLE_ADDR, 52))
    sim.feed_mhi(sdx.EFS_UL, struct.pack(
        "<4I", sdx.SAHARA_MEM_READ, 16,
        sdx.EFS_REGION_ADDR, sdx.EFS_REGION_LEN))
    sim.feed_mhi(sdx.EFS_UL, struct.pack(
        "<2I", sdx.SAHARA_RESET, 8))
    assert sim.sahara_stage == "efs-done"
    return states(done)


class TestSdx55(unittest.TestCase):
    def test_absent_until_powered_and_booted(self):
        sim = sdx.Sdx55(14)
        st = sim.state()
        self.assertEqual((st["power"], st["boot"], st["link"]),
                         ("off", "off", "down"))
        self.assertFalse(st["mdm2ap_status"])
        self.assertEqual(st["wake_n"], 1)
        # QMI before boot: truthful drop, no fake answer.
        out = states(sim.feed_mhi(14, b"\x01\x00"))
        self.assertEqual(out[0]["type"], "drop")
        self.assertEqual(sim.counters["dropped"], 1)

    def test_boot_stages_status_and_wake(self):
        sim = sdx.Sdx55(14)
        ctl(sim, {"type": "ap2mdm_status", "level": True})
        self.assertEqual(sim.boot, "pbl")
        self.assertFalse(sim.mdm2ap_status)
        ctl(sim, {"type": "tick", "virtual_ms": 49})
        self.assertEqual(sim.boot, "pbl")
        ctl(sim, {"type": "tick", "virtual_ms": 50})
        self.assertEqual(sim.boot, "sbl")
        self.assertEqual(sim.wake_n, 0)      # WAKE# asserted
        self.assertFalse(sim.mdm2ap_status)  # not yet amss
        # No BHI: stays sbl forever, QMI absent.
        ctl(sim, {"type": "tick", "virtual_ms": 100000})
        self.assertEqual(sim.boot, "sbl")
        out = boot_to_amss(sdx.Sdx55(14))
        self.assertEqual(out[-1]["boot"], "amss")
        self.assertTrue(out[-1]["mdm2ap_status"])
        self.assertEqual(out[-1]["bhi_ack"], 6)
        self.assertEqual(out[-1]["ee"], 2)

    def test_wake_reedges_per_trial_while_link_down(self):
        sim = sdx.Sdx55(14, wake_reedge_ms=1000)
        ctl(sim, {"type": "ap2mdm_status", "level": True})
        ctl(sim, {"type": "tick", "virtual_ms": 50})   # sbl, edge 1
        self.assertEqual(sim.wake_n, 0)
        out = ctl(sim, {"type": "tick", "virtual_ms": 1050})
        self.assertEqual(sim.wake_n, 1)                # released
        self.assertEqual(out[-1]["wake_n"], 1)         # reported
        out = ctl(sim, {"type": "tick", "virtual_ms": 2050})
        self.assertEqual(sim.wake_n, 0)                # fresh edge
        self.assertEqual(out[-1]["wake_n"], 0)
        self.assertEqual(sim.counters["wake_edges"], 2)
        # Link up: steady asserted, no re-edge.
        ctl(sim, {"type": "perst_asserted", "level": False})
        ctl(sim, {"type": "ltssm_en", "level": True})
        ctl(sim, {"type": "tick", "virtual_ms": 3050})
        self.assertEqual(sim.wake_n, 0)

    def test_link_needs_perst_and_ltssm(self):
        sim = sdx.Sdx55(14, boot_to_amss=True)
        ctl(sim, {"type": "ap2mdm_status", "level": True})
        ctl(sim, {"type": "tick", "virtual_ms": 250})
        self.assertEqual(sim.boot, "amss")
        self.assertEqual(sim.link, "down")   # PERST# held
        ctl(sim, {"type": "perst_asserted", "level": False})
        self.assertEqual(sim.link, "down")   # LTSSM off
        ctl(sim, {"type": "ltssm_en", "level": True})
        self.assertEqual(sim.link, "up")
        # PERST# re-assert drops link + MHI, boot survives.
        ctl(sim, {"type": "mhi_state", "state": "m0"})
        ctl(sim, {"type": "perst_asserted", "level": True})
        self.assertEqual((sim.link, sim.mhi, sim.boot),
                         ("down", "reset", "amss"))

    def test_qmi_only_amss_link_m0(self):
        sim = sdx.Sdx55(14, boot_to_amss=True)
        ctl(sim, {"type": "ap2mdm_status", "level": True})
        ctl(sim, {"type": "tick", "virtual_ms": 250})
        ctl(sim, {"type": "perst_asserted", "level": False})
        ctl(sim, {"type": "ltssm_en", "level": True})
        req = qmi.encode_message(qmi.Message(
            qmi.CTL, 0, qmi.CTL_REQ, 1, 0x21, []))
        # Link up but MHI not M0: drop.
        self.assertEqual(states(sim.feed_mhi(14, req))[0]["type"],
                         "drop")
        ctl(sim, {"type": "mhi_state", "state": "m0"})
        out = sim.feed_mhi(14, req)
        self.assertEqual(out[0][4], 15)      # inbound chan pair
        resp = qmi.decode_message(out[0][5:])
        self.assertTrue(resp.is_response)
        # Unmodelled channel: counted drop, never faked.
        out = states(sim.feed_mhi(4, b"diag"))
        self.assertEqual(out[0]["reason"],
                         "no peer modelled for channel")

    def test_power_cycle_resets_qmi_clients(self):
        sim = sdx.Sdx55(14, boot_to_amss=True)
        ctl(sim, {"type": "ap2mdm_status", "level": True})
        ctl(sim, {"type": "tick", "virtual_ms": 250})
        first = sim.modem
        ctl(sim, {"type": "ap2mdm_status", "level": False})
        self.assertEqual((sim.power, sim.boot), ("off", "off"))
        self.assertIsNone(sim.modem)
        ctl(sim, {"type": "ap2mdm_status", "level": True})
        ctl(sim, {"type": "tick", "virtual_ms": 500})
        self.assertEqual(sim.boot, "amss")
        self.assertIsNot(sim.modem, first)
        self.assertEqual(sim.counters["power_cycles"], 2)

    def test_qrtr_hello_announce_and_qmi_data(self):
        sim = sdx.Sdx55(14)
        boot_to_amss(sim)
        hello = struct.pack("<8I", 1, sdx.QRTR_HELLO, 1,
                            sdx.QRTR_PORT_CTRL, 0, 20, 0xffffffff,
                            sdx.QRTR_PORT_CTRL) + struct.pack(
                                "<5I", sdx.QRTR_HELLO, 0, 0, 0, 0)
        out = sim.feed_mhi(sdx.IPCR_UL, hello)
        pkts = []
        for f in out:
            self.assertEqual(f[4], sdx.IPCR_DL)
            pkts.append(struct.unpack_from("<8I", f[5:]))
        self.assertEqual(pkts[0][1], sdx.QRTR_HELLO)
        servers = [struct.unpack_from("<5I", f[5 + 32:])
                   for f in out[1:]]
        self.assertTrue(all(p[1] == sdx.QRTR_NEW_SERVER
                            for p in pkts[1:]))
        # SSCTL service 43, instance ver2 | 0x10 << 8 (DT).
        self.assertIn((sdx.QRTR_NEW_SERVER, 43, 2 | 0x10 << 8,
                       3, 0x12b), servers)
        self.assertIn((sdx.QRTR_NEW_SERVER, qmi.DMS, 1 | 1 << 8,
                       3, 0x102), servers)
        # Bare QMI DMS get-ids over QRTR DATA to DMS port.
        req = qmi.encode_bare(qmi.Message(qmi.DMS, 0, qmi.REQ,
                                          7, 0x25, []))
        data = struct.pack("<8I", 1, sdx.QRTR_DATA, 1, 0x4000,
                           1, len(req), 3, 0x102) + req
        out = sim.feed_mhi(sdx.IPCR_UL, data)
        self.assertEqual(len(out), 2)   # response + RESUME_TX
        hdr = struct.unpack_from("<8I", out[0][5:])
        self.assertEqual((hdr[1], hdr[2], hdr[3], hdr[6], hdr[7]),
                         (sdx.QRTR_DATA, 3, 0x102, 1, 0x4000))
        resp = qmi.decode_bare(qmi.DMS, 0, out[0][5 + 32:])
        self.assertTrue(resp.is_response)
        self.assertEqual(resp.txn, 7)
        self.assertEqual(
            struct.unpack_from("<I", out[1][5:], 4)[0],
            sdx.QRTR_RESUME_TX)
        # SSCTL subsys-event request gets success result.
        req = qmi.encode_bare(qmi.Message(sdx.SSCTL, 0, qmi.REQ,
                                          3, 0x23, []))
        data = struct.pack("<8I", 1, sdx.QRTR_DATA, 1, 0x4001,
                           0, len(req), 3, 0x12b) + req
        out = sim.feed_mhi(sdx.IPCR_UL, data)
        resp = qmi.decode_bare(sdx.SSCTL, 0, out[0][5 + 32:])
        self.assertEqual(qmi.result_error(resp.tlvs), 0)
        # READY indication under same id follows the response;
        # vendor sysmon waits for it (run224 panic without).
        ind = qmi.decode_bare(sdx.SSCTL, 0, out[1][5 + 32:])
        self.assertTrue(ind.is_indication)
        self.assertEqual(ind.msg_id, 0x23)
        self.assertEqual(ind.tlvs, [])

    def test_qrtr_ap_service_announcements_recorded(self):
        sim = sdx.Sdx55(14)
        boot_to_amss(sim)
        pkt = struct.pack("<8I", 1, sdx.QRTR_NEW_SERVER, 1,
                          sdx.QRTR_PORT_CTRL, 0, 20, 3,
                          sdx.QRTR_PORT_CTRL) + struct.pack(
                              "<5I", sdx.QRTR_NEW_SERVER, 14,
                              1, 1, 0x4001)
        out = sim.feed_mhi(sdx.IPCR_UL, pkt)
        self.assertEqual(out, [])
        self.assertEqual(sim.qrtr_ap_services,
                         {(14, 1): (1, 0x4001)})
        pkt = struct.pack("<8I", 1, sdx.QRTR_DEL_SERVER, 1,
                          sdx.QRTR_PORT_CTRL, 0, 20, 3,
                          sdx.QRTR_PORT_CTRL) + struct.pack(
                              "<5I", sdx.QRTR_DEL_SERVER, 14,
                              1, 1, 0x4001)
        sim.feed_mhi(sdx.IPCR_UL, pkt)
        self.assertEqual(sim.qrtr_ap_services, {})

    def test_wake_steady_in_amss_link_down(self):
        sim = sdx.Sdx55(14, wake_reedge_ms=1000)
        boot_to_amss(sim)
        ctl(sim, {"type": "perst_asserted", "level": True})
        self.assertEqual(sim.link, "down")
        for t in (2000, 3000, 4000, 5000):
            ctl(sim, {"type": "tick", "virtual_ms": t})
            self.assertEqual(sim.wake_n, 0)  # no SSR toggling

    def test_errfatal_and_bad_control(self):
        sim = sdx.Sdx55(14, boot_to_amss=True)
        ctl(sim, {"type": "ap2mdm_status", "level": True})
        ctl(sim, {"type": "tick", "virtual_ms": 250})
        out = ctl(sim, {"type": "inject_errfatal"})
        self.assertTrue(out[-1]["mdm2ap_errfatal"])
        self.assertFalse(out[-1]["mdm2ap_status"])
        self.assertEqual(ctl(sim, {"type": "bogus"})[0]["type"],
                         "error")
        self.assertEqual(
            ctl(sim, {"type": "tick", "virtual_ms": 1})[0]["type"],
            "error")  # virtual time never goes backwards


if __name__ == "__main__":
    unittest.main()
