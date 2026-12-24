#!/usr/bin/env python3
"""Tests for qmi-sim.py (synthetic QMI modem)."""
import importlib.util, struct, subprocess, sys, unittest
from pathlib import Path

HERE = Path(__file__).parent
spec = importlib.util.spec_from_file_location("qmi_sim", HERE / "qmi-sim.py")
q = importlib.util.module_from_spec(spec)
spec.loader.exec_module(q)


def req(modem, service, client, msg_id, tlvs=(), txn=7):
    frame = q.encode_message(q.Message(service, client, q.REQ, txn,
                                       msg_id, list(tlvs)))
    return [q.decode_message(f) for f in modem.handle_frame(frame)]

def alloc(modem, service):
    out = req(modem, q.CTL, 0, 0x0022, [q.tlv_u8(0x01, service)])
    assert q.result_error(out[0].tlvs) == 0
    return q.get_tlv(out[0].tlvs, 0x01).value[1]

def call_states(msgs):
    return [q.get_tlv(m.tlvs, 0x10).value[2] for m in msgs
            if m.is_indication and m.msg_id == 0x002E]


class Codec(unittest.TestCase):
    def test_qmux_roundtrip(self):
        m = q.Message(q.NAS, 3, q.REQ, 0x1234, 0x0024,
                      [q.tlv_u8(0x01, 1), q.TLV(0x10, b"ab")])
        frame = q.encode_message(m)
        self.assertEqual(frame[0], 1)
        self.assertEqual(struct.unpack_from("<H", frame, 1)[0],
                         len(frame) - 1)
        d = q.decode_message(frame)
        self.assertEqual((d.service, d.client, d.txn, d.msg_id),
                         (q.NAS, 3, 0x1234, 0x0024))
        self.assertEqual([(t.type, t.value) for t in d.tlvs],
                         [(1, b"\x01"), (0x10, b"ab")])
        self.assertEqual(q.encode_message(d), frame)

    def test_ctl_header_is_shorter(self):
        m = q.Message(q.CTL, 0, q.CTL_REQ, 0xAB, 0x0022,
                      [q.tlv_u8(0x01, q.DMS)])
        d = q.decode_message(q.encode_message(m))
        self.assertEqual((d.txn, d.msg_id), (0xAB, 0x0022))

    def test_bare_qrtr_roundtrip(self):
        m = q.Message(q.VOICE, 1, q.REQ, 9, 0x0020,
                      [q.TLV(0x01, b"+10000000002")])
        bare = q.encode_bare(m)
        self.assertNotEqual(bare[0], 1)          # no QMUX IF byte
        d = q.decode_bare(q.VOICE, 1, bare)
        self.assertEqual((d.txn, d.msg_id), (9, 0x0020))

    def test_decode_rejects_garbage(self):
        for bad in (b"", b"\x02\x05\x00\x00\x02\x01",
                    b"\x01\xff\xff\x00\x02\x01", b"\x01\x05\x00\x00\x02\x01\x00"):
            with self.assertRaises(ValueError):
                q.decode_message(bad)

    def test_bcd_and_imsi_ef(self):
        self.assertEqual(q.bcd_swapped("890001"),
                         bytes([0x98, 0x00, 0x10]))
        ef = q.ef_imsi()
        self.assertEqual(ef[0], len(ef) - 1)
        self.assertEqual(ef[1] >> 4, int(q.IMSI[0]))


class Modem(unittest.TestCase):
    def setUp(self):
        self.modem = q.Modem()
        self.c = {s: alloc(self.modem, s) for s in q.SUPPORTED}

    def test_ctl_version_alloc_release(self):
        ver = req(self.modem, q.CTL, 0, 0x0021)[0]
        body = q.get_tlv(ver.tlvs, 0x01).value
        self.assertEqual(body[0], len(q.SUPPORTED))
        services = [body[1 + 5 * i] for i in range(body[0])]
        self.assertEqual(services, list(q.SUPPORTED))
        cid = alloc(self.modem, q.DMS)
        out = req(self.modem, q.CTL, 0, 0x0023,
                  [q.TLV(0x01, bytes([q.DMS, cid]))])[0]
        self.assertEqual(q.result_error(out.tlvs), 0)
        # released client is now truthfully invalid
        out = req(self.modem, q.DMS, cid, 0x0025)[0]
        self.assertEqual(q.result_error(out.tlvs), q.ERR_INVALID_CLIENT)

    def test_wds_not_offered(self):
        out = req(self.modem, q.CTL, 0, 0x0022, [q.tlv_u8(0x01, q.WDS)])[0]
        self.assertEqual(q.result_error(out.tlvs), q.ERR_INVALID_SERVICE)

    def test_dms_ids_and_operating_mode(self):
        ids = req(self.modem, q.DMS, self.c[q.DMS], 0x0025)[0]
        self.assertEqual(q.get_tlv(ids.tlvs, 0x11).value.decode(), q.IMEI)
        mode = req(self.modem, q.DMS, self.c[q.DMS], 0x002D)[0]
        self.assertEqual(q.get_tlv(mode.tlvs, 0x01).value[0],
                         q.MODE_ONLINE)
        self.assertEqual(q.get_tlv(
            req(self.modem, q.DMS, self.c[q.DMS], 0x003C)[0].tlvs,
            0x01).value.decode(), q.ICCID)
        self.assertEqual(q.get_tlv(
            req(self.modem, q.DMS, self.c[q.DMS], 0x0043)[0].tlvs,
            0x01).value.decode(), q.IMSI)
        # offline: NAS deregisters, voice refuses, both truthfully
        req(self.modem, q.DMS, self.c[q.DMS], 0x002E,
            [q.tlv_u8(0x01, q.MODE_OFFLINE)])
        serving = req(self.modem, q.NAS, self.c[q.NAS], 0x0024)[0]
        self.assertEqual(q.get_tlv(serving.tlvs, 0x01).value[0], 0)
        dial = req(self.modem, q.VOICE, self.c[q.VOICE], 0x0020,
                   [q.TLV(0x01, b"+10000000002")])[0]
        self.assertEqual(q.result_error(dial.tlvs),
                         q.ERR_DEVICE_NOT_READY)

    def test_uim_card_status_and_read_transparent(self):
        card = req(self.modem, q.UIM, self.c[q.UIM], 0x002F)[0]
        body = q.get_tlv(card.tlvs, 0x10).value
        self.assertEqual(struct.unpack_from("<HHHHB", body),
                         (0, 0xFFFF, 0xFFFF, 0xFFFF, 1))
        self.assertEqual(body[9], 1)             # card present
        self.assertIn(q.USIM_AID, body)
        for file_id, want in ((0x2FE2, q.bcd_swapped(q.ICCID)),
                              (0x6F07, q.ef_imsi())):
            read = req(self.modem, q.UIM, self.c[q.UIM], 0x0020,
                       [q.TLV(0x02, struct.pack("<HBH", file_id, 1,
                                                0x3F00))])[0]
            self.assertEqual(q.result_error(read.tlvs), 0)
            self.assertEqual(q.get_tlv(read.tlvs, 0x10).value,
                             bytes([0x90, 0x00]))
            self.assertEqual(q.get_tlv(read.tlvs, 0x11).value[2:], want)
        missing = req(self.modem, q.UIM, self.c[q.UIM], 0x0020,
                      [q.TLV(0x02, struct.pack("<H", 0x6FFF))])[0]
        self.assertNotEqual(q.result_error(missing.tlvs), 0)

    def test_nas_home_registration_and_signal(self):
        serving = req(self.modem, q.NAS, self.c[q.NAS], 0x0024)[0]
        s = q.get_tlv(serving.tlvs, 0x01).value
        self.assertEqual(s[:4], bytes([1, 1, 1, 2]))   # reg, CS/PS, 3GPP
        self.assertEqual(q.get_tlv(serving.tlvs, 0x10).value[0], 1)
        plmn = q.get_tlv(serving.tlvs, 0x12).value
        self.assertEqual(struct.unpack_from("<HH", plmn), (q.MCC, q.MNC))
        self.assertIn(b"SYNTHETIC", plmn)
        sig = req(self.modem, q.NAS, self.c[q.NAS], 0x0020)[0]
        self.assertEqual(struct.unpack_from(
            "<bB", q.get_tlv(sig.tlvs, 0x01).value), (-75, 8))
        info = req(self.modem, q.NAS, self.c[q.NAS], 0x004F)[0]
        self.assertEqual(struct.unpack_from(
            "<bbhh", q.get_tlv(info.tlvs, 0x14).value),
            (-75, -10, -95, 120))
        home = req(self.modem, q.NAS, self.c[q.NAS], 0x0025)[0]
        self.assertEqual(struct.unpack_from(
            "<HH", q.get_tlv(home.tlvs, 0x01).value), (1, 1))

    def test_voice_mo_lifecycle(self):
        dial = req(self.modem, q.VOICE, self.c[q.VOICE], 0x0020,
                   [q.TLV(0x01, b"+10000000002")])
        self.assertEqual(q.result_error(dial[0].tlvs), 0)
        self.assertEqual(call_states(dial),
                         [q.CALL_ORIGINATION, q.CALL_ALERTING,
                          q.CALL_CONVERSATION])
        call_id = q.get_tlv(dial[0].tlvs, 0x10).value[0]
        info = req(self.modem, q.VOICE, self.c[q.VOICE], 0x0024)[0]
        self.assertEqual(q.get_tlv(info.tlvs, 0x10).value[0], 1)
        # second dial while busy: truthful refusal, no fake call
        busy = req(self.modem, q.VOICE, self.c[q.VOICE], 0x0020,
                   [q.TLV(0x01, b"+10000000003")])[0]
        self.assertEqual(q.result_error(busy.tlvs), q.ERR_DEVICE_IN_USE)
        end = req(self.modem, q.VOICE, self.c[q.VOICE], 0x0021,
                  [q.tlv_u8(0x01, call_id)])
        self.assertEqual(call_states(end), [q.CALL_END])
        self.assertEqual(self.modem.calls, {})
        again = req(self.modem, q.VOICE, self.c[q.VOICE], 0x0021,
                    [q.tlv_u8(0x01, call_id)])[0]
        self.assertEqual(q.result_error(again.tlvs), q.ERR_OUT_OF_CALL)

    def test_voice_mt_answer_lifecycle(self):
        ind = self.modem.inject_incoming_call("+10000000000")
        self.assertEqual(call_states(ind), [q.CALL_INCOMING])
        call_id = ind[0].tlvs[0].value[1]
        ans = req(self.modem, q.VOICE, self.c[q.VOICE], 0x0022,
                  [q.tlv_u8(0x01, call_id)])
        self.assertEqual(call_states(ans), [q.CALL_CONVERSATION])
        # answering an active call is an error, not fake success
        ans2 = req(self.modem, q.VOICE, self.c[q.VOICE], 0x0022,
                   [q.tlv_u8(0x01, call_id)])[0]
        self.assertEqual(q.result_error(ans2.tlvs),
                         q.ERR_INVALID_OPERATION)
        end = req(self.modem, q.VOICE, self.c[q.VOICE], 0x0021,
                  [q.tlv_u8(0x01, call_id)])
        self.assertEqual(call_states(end), [q.CALL_END])

    def test_unsupported_is_truthful_error(self):
        for service, msg_id in ((q.DMS, 0x7FFF), (q.NAS, 0x0021),
                                (q.UIM, 0x0022), (q.VOICE, 0x0025),
                                (q.WDS, 0x0020)):
            out = req(self.modem, service, self.c.get(service, 1),
                      msg_id)[0]
            self.assertTrue(out.is_response)
            self.assertNotEqual(q.result_error(out.tlvs), 0,
                                (service, msg_id))

    def test_supported_messages_lists_only_implemented(self):
        for service in q.SUPPORTED:
            out = req(self.modem, service, self.c[service], 0x001E)[0]
            body = q.get_tlv(out.tlvs, 0x10).value
            n = struct.unpack_from("<H", body)[0]
            ids = struct.unpack_from(f"<{n}H", body, 2)
            self.assertIn(0x001E, ids)
            for msg_id in ids:      # each listed id must not error
                # as unsupported (may error for missing args/state)
                r = req(self.modem, service, self.c[service], msg_id)[0]
                self.assertNotEqual(q.result_error(r.tlvs),
                                    q.ERR_INVALID_QMI_CMD,
                                    (service, hex(msg_id)))

    def test_bare_handle_without_alloc(self):
        modem = q.Modem()
        frame = q.encode_bare(q.Message(q.NAS, 1, q.REQ, 3, 0x0024))
        out = [q.decode_bare(q.NAS, 1, f)
               for f in modem.handle_bare(q.NAS, 1, frame)]
        self.assertEqual(q.result_error(out[0].tlvs), 0)


class Cli(unittest.TestCase):
    def test_selftest(self):
        r = subprocess.run([sys.executable, str(HERE / "qmi-sim.py"),
                            "--selftest"], capture_output=True, text=True)
        self.assertEqual(r.returncode, 0, r.stderr)
        self.assertIn("PASS", r.stdout)

    def test_length_prefixed_frames(self):
        modem_req = q.encode_message(q.Message(
            q.CTL, 0, q.CTL_REQ, 1, 0x0022, [q.tlv_u8(0x01, q.VOICE)]))
        inp = struct.pack(">I", len(modem_req)) + modem_req
        inp += struct.pack(">I", 3) + b"bad"     # dropped, no reply
        r = subprocess.run([sys.executable, str(HERE / "qmi-sim.py"),
                            "--inject-incoming", "+10000000000"],
                           input=inp, capture_output=True)
        self.assertEqual(r.returncode, 0, r.stderr)
        frames, off = [], 0
        while off < len(r.stdout):
            (ln,) = struct.unpack_from(">I", r.stdout, off)
            off += 4
            frames.append(q.decode_message(r.stdout[off:off + ln]))
            off += ln
        self.assertEqual(len(frames), 2)         # alloc resp + incoming
        self.assertTrue(frames[0].is_response)
        self.assertEqual(call_states(frames), [q.CALL_INCOMING])


if __name__ == "__main__":
    unittest.main()
