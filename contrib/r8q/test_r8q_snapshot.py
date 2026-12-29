#!/usr/bin/env python3
"""Unit tests for r8q-snapshot.py check mode and guards.

Run: python3 contrib/r8q/test_r8q_snapshot.py
"""
import argparse
import gzip
import hashlib
import importlib.util
import json
import os
import stat
import tempfile
import unittest

HERE = os.path.dirname(os.path.abspath(__file__))
SCRIPT = os.path.join(HERE, "r8q-snapshot.py")

spec = importlib.util.spec_from_file_location("r8q_snapshot", SCRIPT)
snap = importlib.util.module_from_spec(spec)
spec.loader.exec_module(snap)

FAKE_QEMU = """#!/bin/sh
for a in "$@"; do
  case "$a" in *quirks=bogus*) echo "quirks: unknown" >&2; exit 1;; esac
done
echo "info: quirks: spec 'x' resolved to {pbl-auth-stub}" >&2
cat >/dev/null
"""


class CheckCase(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        root = self.tmp.name
        self.qemu = os.path.join(root, "qemu-system-aarch64")
        with open(self.qemu, "w") as fh:
            fh.write(FAKE_QEMU)
        os.chmod(self.qemu, os.stat(self.qemu).st_mode
                 | stat.S_IXUSR)
        with open(os.path.join(root, "qemu-img"), "w") as fh:
            fh.write("#!/bin/sh\n")
        os.chmod(os.path.join(root, "qemu-img"), 0o755)
        self.ing = os.path.join(root, "ing")
        os.makedirs(os.path.join(self.ing, "bl"))
        with open(os.path.join(self.ing, "bl/xbl.elf"), "wb") as fh:
            fh.write(b"\x7fELF")
        self.snapshot = os.path.join(root, "snap.vmstate.gz")
        with gzip.open(self.snapshot, "wb") as fh:
            fh.write(b"state")
        self.disk = os.path.join(root, "ufs")
        os.makedirs(self.disk)
        with open(os.path.join(self.disk, "disk.img"), "wb") as fh:
            fh.truncate(8192)
        self.write_geo([{"lun": 0, "offset_bytes": 0,
                         "size_bytes": 4096},
                        {"lun": 1, "offset_bytes": 4096,
                         "size_bytes": 4096}])
        self.args = argparse.Namespace(
            qemu=self.qemu, ingredients=self.ing,
            scratch=os.path.join(root, "scratch"),
            snapshot=self.snapshot, snapshot_sha256=None,
            ufs_disk=self.disk, ufs_mode="persistent",
            smp=4, cap=1700, poll=15, after_init=100000,
            icount_shift=3, gdb_port=14721, accel=None,
            no_icount=False, quirks="stock-hyj1-slowhost")

    def tearDown(self):
        self.tmp.cleanup()

    def write_geo(self, luns):
        with open(os.path.join(self.disk, "geometry.json"),
                  "w") as fh:
            json.dump({"luns": luns}, fh)

    def errors(self):
        return snap.check_resume(self.args)[0]

    def test_good_config_passes(self):
        errors, notes = snap.check_resume(self.args)
        self.assertEqual(errors, [])
        self.assertTrue(any("resolves to" in n for n in notes))

    def test_sha256_pin(self):
        with open(self.snapshot, "rb") as fh:
            pin = hashlib.sha256(fh.read()).hexdigest()
        self.args.snapshot_sha256 = pin
        self.assertEqual(self.errors(), [])
        self.args.snapshot_sha256 = "0" * 64
        self.assertTrue(any("sha256" in e
                            for e in self.errors()))

    def test_missing_and_nongzip_snapshot(self):
        self.args.snapshot = os.path.join(self.tmp.name, "no.gz")
        self.assertTrue(any("snapshot missing" in e
                            for e in self.errors()))
        with open(self.snapshot, "wb") as fh:
            fh.write(b"not gzip")
        self.args.snapshot = self.snapshot
        self.assertTrue(any("not gzip" in e
                            for e in self.errors()))

    def test_geometry_out_of_bounds_overlap_duplicate(self):
        self.write_geo([{"lun": 0, "offset_bytes": 0,
                         "size_bytes": 16384}])
        self.assertTrue(any("outside disk.img" in e
                            for e in self.errors()))
        self.write_geo([{"lun": 0, "offset_bytes": 0,
                         "size_bytes": 4096},
                        {"lun": 1, "offset_bytes": 2048,
                         "size_bytes": 4096}])
        self.assertTrue(any("overlap" in e
                            for e in self.errors()))
        self.write_geo([{"lun": 0, "offset_bytes": 0,
                         "size_bytes": 4096},
                        {"lun": 0, "offset_bytes": 4096,
                         "size_bytes": 4096}])
        self.assertTrue(any("duplicated" in e
                            for e in self.errors()))

    def test_quirks_rejected_and_unrideable(self):
        self.args.quirks = "bogus"
        self.assertTrue(any("rejected by qemu" in e
                            for e in self.errors()))
        self.args.quirks = "stock-hyj1,-ack-ram-catchall"
        self.assertTrue(any("cannot ride" in e
                            for e in self.errors()))

    def test_path_shapes_and_numbers(self):
        self.args.snapshot = "/tmp/a b/snap.gz"
        self.assertTrue(any("whitespace" in e
                            for e in self.errors()))
        self.args.snapshot = self.snapshot
        self.args.ufs_disk = "/tmp/a,b"
        self.assertTrue(any("contains ','" in e
                            for e in self.errors()))
        self.args.ufs_disk = self.disk
        self.args.poll = self.args.cap
        self.assertTrue(any("--cap" in e for e in self.errors()))

    def test_launch_persistent_disk_command(self):
        # Regression: stage 91 left a check-mode variable in
        # launch(), so every whole-disk resume died NameError
        # before QEMU started.  Stub the spawn, keep the argv.
        os.makedirs(self.args.scratch)
        seen = {}

        class FakeProc:
            returncode = None

            def poll(self):
                return None

        def fake_popen(cmd, stdout=None, stderr=None):
            seen["cmd"] = cmd
            return FakeProc()

        orig = (snap.subprocess.Popen, snap.Qmp, snap.time.sleep)
        snap.subprocess.Popen = fake_popen
        snap.Qmp = lambda path: ("qmp", path)
        snap.time.sleep = lambda _: None
        try:
            proc, _ = snap.launch(self.args, "t", [],
                                  paused=False, gdb=False)
        finally:
            snap.subprocess.Popen, snap.Qmp, snap.time.sleep = orig
        self.assertIsNotNone(proc)
        joined = " ".join(seen["cmd"])
        self.assertIn("node-name=ufsfile0,locking=off", joined)
        self.assertIn("node-name=lun1", joined)


class ScreendumpCase(unittest.TestCase):
    def test_parse_screendump_at(self):
        self.assertEqual(snap.parse_screendump_at(""), [])
        self.assertEqual(snap.parse_screendump_at(None), [])
        self.assertEqual(
            snap.parse_screendump_at("120, 30,60"),
            [30.0, 60.0, 120.0])

    def test_screendump_qmp_shape(self):
        seen = {}

        class FakeQmp:
            def cmd(self, execute, arguments=None):
                seen[execute] = arguments
                with open(arguments["filename"], "wb") as fh:
                    fh.write(b"\x89PNG")
                return {"return": {}}

        with tempfile.TemporaryDirectory() as root:
            path = snap.screendump(FakeQmp(), root, "t30")
            self.assertEqual(
                path, os.path.join(root, "screendump-t30.png"))
            self.assertEqual(seen["screendump"]["format"], "png")


if __name__ == "__main__":
    unittest.main()
