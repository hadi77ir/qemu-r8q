#!/usr/bin/env python3
"""Unit tests for return-check.py.

All fixtures are SYNTHETIC, shaped from BOOTCHAIN-STATUS.md
stage 145-147 descriptions of runs 237/238 and usb-peer.py's
output format.  No fixture is a live log; nothing here claims
enumeration or OEM state was observed on the container.

Run: python3 contrib/r8q/test_return_check.py
"""
import importlib.util
import json
import os
import tempfile
import unittest

HERE = os.path.dirname(os.path.abspath(__file__))
spec = importlib.util.spec_from_file_location(
    "return_check", os.path.join(HERE, "return-check.py"))
rc = importlib.util.module_from_spec(spec)
spec.loader.exec_module(rc)


def peer_json(ifaces, **kw):
    info = {"vid": "04e8", "pid": "6860", "class": 0, "subclass": 0,
            "protocol": 0, "ep0_max": 64, "num_configs": 1,
            "device_desc": "12" + "00" * 17, "config_value": 1,
            "config_desc": "09", "interfaces": ifaces,
            "manufacturer": "samsung", "product": "SM-G781B",
            "serial": "synthetic"}
    info.update(kw)
    return json.dumps(info, indent=1)


MTP = {"number": 0, "alt": 0, "class": 6, "subclass": 1,
       "protocol": 1, "string": "MTP", "endpoints": []}
ADB = {"number": 1, "alt": 0, "class": 255, "subclass": 66,
       "protocol": 1, "string": "ADB", "endpoints": []}


class EnumCase(unittest.TestCase):
    def test_run237_shape_stalls_at_set_address(self):
        # Synthetic: descriptor fetched, SET_ADDRESS status stage
        # never completed (stage 145).
        usb = ("usb-peer: attach status=ok, waiting pullup\n"
               "IOError: setup out req=5 status=nak\n")
        drv = ("sys.boot_completed=1 guest t=214.2\n"
               "pullup wall1503 configfs mtp,conn_gadget\n"
               "EP1 CONTROL_DATA TRB size0x12\n"
               "pullup off t218.3 timed out waiting for SETUP phase\n"
               "sys.usb.config=mtp,conn_gadget\n")
        v = rc.check_enum({"usb": usb, "drv": drv})
        self.assertFalse(v["complete"])
        self.assertEqual(v["stall_point"], "set_address")
        self.assertEqual(v["steps"]["device_descriptor"], "seen")
        self.assertIsNone(v["adb_iface"])  # no config parsed: unknown
        self.assertIsNone(v["mtp_iface"])
        self.assertEqual(v["guest_usb_config"], "mtp,conn_gadget")
        self.assertTrue(any("SETUP phase" in e for e in v["errors"]))

    def test_complete_mtp_no_adb(self):
        # Synthetic run238-success shape: mtp,conn_gadget config.
        v = rc.check_enum({"usb": peer_json([MTP])})
        self.assertTrue(v["complete"])
        self.assertIsNone(v["stall_point"])
        self.assertTrue(v["mtp_iface"])
        self.assertFalse(v["adb_iface"])  # parsed config: definitive
        self.assertEqual(v["vid_pid"], "04e8:6860")
        self.assertEqual(v["steps"]["set_config"], "seen")
        self.assertEqual(v["steps"]["strings"], "seen")

    def test_complete_with_adb_and_shell(self):
        text = peer_json([MTP, ADB]) + "\n--- adb shell ---\nuid=0\n"
        v = rc.check_enum({"usb": text})
        self.assertTrue(v["complete"])
        self.assertTrue(v["adb_iface"])
        self.assertTrue(v["adb_shell_ran"])

    def test_no_pullup_truthful_absent(self):
        v = rc.check_enum({"usb": "usb-peer: no pullup "
                                  "(truthful absent)\n"})
        self.assertFalse(v["complete"])
        self.assertEqual(v["stall_point"], "boot_completed")
        self.assertEqual(v["steps"]["pullup"], "not_seen")

    def test_null_strings_still_complete(self):
        # usb-peer string() returns None on error; SET_CONFIG ran.
        v = rc.check_enum({"usb": peer_json(
            [dict(MTP, string=None)], manufacturer=None,
            product=None, serial=None)})
        self.assertTrue(v["complete"])
        self.assertEqual(v["steps"]["strings"], "not_seen")
        self.assertTrue(v["mtp_iface"])  # by class, not string


class OemCase(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.addCleanup(self.tmp.cleanup)

    def snap(self, label, files):
        root = os.path.join(self.tmp.name, label)
        os.makedirs(root)
        for name, data in files.items():
            path = os.path.join(root, name)
            os.makedirs(os.path.dirname(path), exist_ok=True)
            with open(path, "wb") as fh:
                fh.write(data)
        return label, rc.snapshot_hashes(root)

    def base(self, **over):
        files = {f"{p}.img": p.encode() * 8
                 for p in rc.WATCH[:9] + rc.CONTROLS}
        files.update(over)
        return files

    def test_watch_change_valid(self):
        s0 = self.snap("S0", self.base())
        s1 = self.snap("S1", self.base(**{"persistent.img": b"on"}))
        v = rc.diff_snapshots([s0, s1])
        self.assertTrue(v["valid"])
        self.assertEqual(v["transitions"][0]["watch_changed"],
                         ["persistent"])

    def test_control_change_invalid(self):
        s0 = self.snap("S0", self.base())
        s3 = self.snap("S3", self.base(**{"vbmeta.img": b"flags3",
                                          "abl.img": b"tampered"}))
        v = rc.diff_snapshots([s0, s3])
        self.assertFalse(v["valid"])
        self.assertIn("S0->S3: control abl changed",
                      v["invalid_reasons"])
        self.assertEqual(v["transitions"][0]["watch_changed"],
                         ["vbmeta"])

    def test_appeared_disappeared_missing(self):
        s0 = self.snap("S0", {"param": b"a", "boot.img": b"b"})
        s1 = self.snap("S1", {"steady.img": b"c", "boot.img": b"b"})
        v = rc.diff_snapshots([s0, s1])
        rows = v["transitions"][0]["rows"]
        self.assertEqual(rows["param"]["state"], "disappeared")
        self.assertEqual(rows["steady"]["state"], "appeared")
        self.assertEqual(rows["frp"]["state"], "missing_both")
        self.assertTrue(v["valid"])  # control boot same
        self.assertIn("frp", v["transitions"][0]["watch_missing"])

    def test_control_disappeared_invalid(self):
        s0 = self.snap("S0", self.base())
        files = self.base()
        del files["tz.img"]
        s1 = self.snap("S1", files)
        self.assertFalse(rc.diff_snapshots([s0, s1])["valid"])

    def test_nested_and_unknown_ignored(self):
        s = self.snap("S0", {"sub/param.img": b"x",
                             "param.img": b"top", "junk.img": b"j"})
        _label, hashes = s
        self.assertTrue(hashes["param"]["path"].endswith("param.img"))
        self.assertNotIn("junk", hashes)


class ExtractTransplantCase(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.addCleanup(self.tmp.cleanup)
        self.disk = os.path.join(self.tmp.name, "diskcopy")
        os.makedirs(self.disk)
        geo = {"luns": [{"lun": 0, "offset_bytes": 0},
                        {"lun": 3, "offset_bytes": 8192}],
               "partitions": [
                   {"lun": 0, "name": "persistent", "start": 0,
                    "blocks": 1},
                   {"lun": 3, "name": "devinfo", "start": 0,
                    "blocks": 1},
                   {"lun": 0, "name": "abl", "start": 1,
                    "blocks": 1}]}
        with open(os.path.join(self.disk, "geometry.json"), "w") as fh:
            json.dump(geo, fh)
        with open(os.path.join(self.disk, "disk.img"), "wb") as fh:
            fh.write(b"\x00" * 16384)

    def test_extract_diff_transplant(self):
        out = os.path.join(self.tmp.name, "S0")
        done = rc.oem_extract(self.disk, out)
        self.assertEqual(sorted(done), ["abl", "devinfo",
                                        "persistent"])
        # mutate devinfo in snapshot, transplant range back
        path = os.path.join(out, "devinfo.img")
        with open(path, "r+b") as fh:
            fh.seek(13)
            fh.write(b"\x01")
        v = rc.diff_snapshots(
            [("S0", rc.snapshot_hashes(out)),
             ("S1", rc.snapshot_hashes(out))])
        self.assertTrue(v["valid"])
        r = rc.oem_transplant(out, self.disk, "devinfo",
                              byte_range=(13, 1))
        self.assertNotEqual(r["before"], r["after"])
        with open(os.path.join(self.disk, "disk.img"), "rb") as fh:
            fh.seek(8192 + 13)
            self.assertEqual(fh.read(1), b"\x01")

    def test_byte_ranges_and_pristine_refused(self):
        a = os.path.join(self.tmp.name, "a")
        b = os.path.join(self.tmp.name, "b")
        open(a, "wb").write(b"0123456789")
        open(b, "wb").write(b"01XX4567Y9")
        self.assertEqual(rc.byte_ranges(a, b), [[2, 4], [8, 9]])
        with self.assertRaises(ValueError):
            rc.oem_transplant(self.tmp.name,
                              self.disk + ".pristine", "devinfo")


if __name__ == "__main__":
    unittest.main()
