#!/usr/bin/env python3
"""Unit tests for make-ufs-image.py (r8q UFS LUN GPT builder).

Run: python3 -m unittest contrib.r8q.test_make_ufs_image
     python3 contrib/r8q/test_make_ufs_image.py
"""
import hashlib
import importlib.util
import json
import os
import struct
import subprocess
import sys
import tempfile
import unittest

HERE = os.path.dirname(os.path.abspath(__file__))
SCRIPT = os.path.join(HERE, "make-ufs-image.py")

spec = importlib.util.spec_from_file_location("make_ufs_image", SCRIPT)
mui = importlib.util.module_from_spec(spec)
spec.loader.exec_module(mui)


def run_cli(*args):
    return subprocess.run([sys.executable, SCRIPT, *args],
                          capture_output=True, text=True)


class TestHelpers(unittest.TestCase):
    def test_align_up(self):
        self.assertEqual(mui.align_up(0, 4096), 0)
        self.assertEqual(mui.align_up(1, 4096), 4096)
        self.assertEqual(mui.align_up(4096, 4096), 4096)
        self.assertEqual(mui.align_up(4097, 4096), 8192)

    def test_deterministic_guid_stable_and_distinct(self):
        a = mui.deterministic_guid("partition", "boot")
        self.assertEqual(a, mui.deterministic_guid("partition", "boot"))
        self.assertNotEqual(a, mui.deterministic_guid("partition", "super"))
        self.assertNotEqual(a, mui.deterministic_guid("disk", "boot"))
        self.assertEqual(mui.guid_bytes(a), a.bytes_le)

    def test_protective_mbr(self):
        mbr = mui.protective_mbr(4096, 1000)
        self.assertEqual(len(mbr), 4096)
        self.assertEqual(mbr[446 + 4], 0xEE)
        start, size = struct.unpack_from("<II", mbr, 446 + 8)
        self.assertEqual((start, size), (1, 999))
        self.assertEqual(mbr[510:512], b"\x55\xaa")


class TestPlanPartitions(unittest.TestCase):
    def plan(self, manifest, images=".", allow=False, lbs=4096,
             alignment=1048576):
        return mui.plan_partitions(manifest, images, allow, lbs, alignment)

    def test_alignment_and_lbas(self):
        manifest = {"partitions": [
            {"name": "boot", "size_bytes": 1048576, "image": None},
            {"name": "super", "size_bytes": 2097152, "image": None},
        ]}
        parts, first_usable, cursor = self.plan(manifest)
        # GPT entries: 128*128/4096 = 4 blocks; first usable = 2+4.
        self.assertEqual(first_usable, 6)
        # First partition aligned to 1 MiB = LBA 256 at 4K blocks.
        self.assertEqual(parts[0]["first_lba"], 256)
        self.assertEqual(parts[0]["last_lba"], 256 + 256 - 1)
        self.assertEqual(parts[1]["first_lba"], 512)
        self.assertEqual(cursor, 512 + 512)

    def test_missing_image_rejected_unless_allowed(self):
        manifest = {"partitions": [{"name": "xbl", "size_bytes": 4096}]}
        with tempfile.TemporaryDirectory() as d:
            with self.assertRaises(SystemExit):
                self.plan(manifest, images=d)
            parts, _, _ = self.plan(manifest, images=d, allow=True)
            self.assertIsNone(parts[0]["image_path"])

    def test_bad_sizes_rejected(self):
        for size in (0, -4096, 4097):
            manifest = {"partitions": [
                {"name": "boot", "size_bytes": size, "image": None}]}
            with self.assertRaises(SystemExit):
                self.plan(manifest)

    def test_image_larger_than_partition_rejected(self):
        with tempfile.TemporaryDirectory() as d:
            with open(os.path.join(d, "boot.img"), "wb") as f:
                f.write(b"x" * 8192)
            manifest = {"partitions": [
                {"name": "boot", "size_bytes": 4096}]}
            with self.assertRaises(SystemExit):
                self.plan(manifest, images=d)

    def test_size_from_image_rounded_up(self):
        with tempfile.TemporaryDirectory() as d:
            with open(os.path.join(d, "boot.img"), "wb") as f:
                f.write(b"x" * 5000)
            manifest = {"partitions": [
                {"name": "boot", "size_bytes": None}]}
            parts, _, _ = self.plan(manifest, images=d)
            self.assertEqual(parts[0]["size_bytes"], 1048576)


class TestBuildVerifyCli(unittest.TestCase):
    def build_image(self, d, lbs=4096):
        images = os.path.join(d, "images")
        os.mkdir(images)
        with open(os.path.join(images, "boot.img"), "wb") as f:
            f.write(b"BOOT" * 1024)
        manifest = {
            "logical_block_size": lbs,
            "partitions": [
                {"name": "boot", "size_bytes": 1048576},
                {"name": "xbl", "size_bytes": 1048576, "image": None},
            ],
        }
        mpath = os.path.join(d, "manifest.json")
        with open(mpath, "w") as f:
            json.dump(manifest, f)
        out = os.path.join(d, "lun.img")
        r = run_cli("--manifest", mpath, "--images", images, "-o", out)
        self.assertEqual(r.returncode, 0, r.stderr)
        return out

    def test_build_verify_roundtrip_4k_and_512(self):
        for lbs in (4096, 512):
            with tempfile.TemporaryDirectory() as d:
                out = self.build_image(d, lbs)
                r = run_cli("--verify", "-o", out)
                self.assertEqual(r.returncode, 0, r.stderr)
                self.assertIn("GPT primary+backup CRCs OK", r.stdout)
                self.assertIn("boot", r.stdout)
                self.assertIn("xbl", r.stdout)
                # Partition payload landed at the 1 MiB-aligned LBA.
                with open(out, "rb") as f:
                    f.seek(1048576)
                    self.assertEqual(f.read(4), b"BOOT")

    def test_deterministic_output(self):
        hashes = []
        for _ in range(2):
            with tempfile.TemporaryDirectory() as d:
                out = self.build_image(d)
                with open(out, "rb") as f:
                    hashes.append(hashlib.sha256(f.read()).hexdigest())
        self.assertEqual(hashes[0], hashes[1])

    def test_refuses_overwrite(self):
        with tempfile.TemporaryDirectory() as d:
            out = self.build_image(d)
            manifest = os.path.join(d, "manifest.json")
            r = run_cli("--manifest", manifest, "--images",
                        os.path.join(d, "images"), "-o", out)
            self.assertNotEqual(r.returncode, 0)
            self.assertIn("refusing to overwrite", r.stderr + r.stdout)

    def test_verify_rejects_corruption(self):
        with tempfile.TemporaryDirectory() as d:
            out = self.build_image(d)
            with open(out, "r+b") as f:
                f.seek(4096 + 40)  # inside primary GPT header
                f.write(b"\xff")
            r = run_cli("--verify", "-o", out)
            self.assertNotEqual(r.returncode, 0)

    def test_duplicate_names_rejected(self):
        with tempfile.TemporaryDirectory() as d:
            mpath = os.path.join(d, "m.json")
            with open(mpath, "w") as f:
                json.dump({"partitions": [
                    {"name": "boot", "size_bytes": 4096, "image": None},
                    {"name": "boot", "size_bytes": 4096, "image": None},
                ]}, f)
            r = run_cli("--manifest", mpath, "-o", os.path.join(d, "o.img"))
            self.assertNotEqual(r.returncode, 0)


if __name__ == "__main__":
    unittest.main()
