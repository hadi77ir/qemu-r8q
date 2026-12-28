#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
import hashlib
import importlib.util
import json
import os
import struct
import tempfile
import unittest

spec = importlib.util.spec_from_file_location(
    "adb_usb_config", os.path.join(os.path.dirname(__file__), "adb-usb-config.py"))
mod = importlib.util.module_from_spec(spec)
spec.loader.exec_module(mod)
BS = mod.BS


def make_disk(path):
    # Layout (4096 blocks): super at block 16, vbmeta lun3 block 0
    # after a 1MiB lun0; product data 8 blocks + tree + pad.
    salt = bytes(range(32))
    data = bytearray(BS * 8)
    prop = mod.COMMENT_OLD + b"# from variable X\n" + mod.COMMENT_OLD + mod.PROP_OLD
    data[BS:BS + len(prop)] = prop
    tree, root = mod.hashtree(
        (bytes(data[i:i + BS]) for i in range(0, len(data), BS)), salt)
    prod = bytes(data) + tree
    prod = prod.ljust(BS * 16, b"\0")
    # liblp: geometry at +4096, metadata slot at +12288
    super_img = bytearray(BS * 64)
    geo = struct.pack("<II", 0x616C4467, 52) + b"\0" * 32 + struct.pack("<III", 65536, 2, BS)
    super_img[BS:BS + len(geo)] = geo
    tables = bytearray()
    # partitions table: one entry, name product, first extent 0
    part = b"product".ljust(36, b"\0") + struct.pack("<IIII", 1, 0, 1, 0)
    assert len(part) == 52
    ext = struct.pack("<QIQI", len(prod) // 512, 0, 64 * 8, 0)  # target sector: super+32KiB? set below
    # product placed right after super image in disk; extent target
    # is sector within super block device, so embed prod in super.
    super_img = bytearray(BS * 64 + len(prod))
    super_img[BS:BS + len(geo)] = geo
    ext = struct.pack("<QIQI", len(prod) // 512, 0, (BS * 64) // 512, 0)
    tables = part + ext
    hdr = bytearray(128)
    struct.pack_into("<IHHI", hdr, 0, 0x414C5030, 10, 0, 128)
    struct.pack_into("<I", hdr, 44, len(tables))
    struct.pack_into("<III", hdr, 80, 0, 1, 52)
    struct.pack_into("<III", hdr, 92, 52, 1, 24)
    super_img[3 * BS:3 * BS + 128] = hdr
    super_img[3 * BS + 128:3 * BS + 128 + len(tables)] = tables
    super_img[BS * 64:] = prod
    # vbmeta: header 256 + auth 0 + descriptors
    desc = bytearray()
    name = b"product"
    d = bytearray(struct.pack(">QQ", 1, 0))
    body = struct.pack(">IQQQ", 1, len(data), len(data), len(tree))
    body += struct.pack(">III", BS, BS, 2)
    body += struct.pack(">QQ", len(data) + len(tree), 0)
    body += b"sha256".ljust(32, b"\0")
    body += struct.pack(">IIII", len(name), len(salt), len(root), 0)
    body += b"\0" * 60 + name + salt + root
    d += body
    struct.pack_into(">Q", d, 8, len(d) - 16)
    desc += d
    vb = bytearray(256)
    vb[:4] = b"AVB0"
    struct.pack_into(">IIQQI", vb, 4, 1, 0, 0, len(desc), 2)
    struct.pack_into(">QQ", vb, 96, 0, len(desc))
    vb += desc
    lun0 = BS * 16
    disk = bytearray(lun0 + len(super_img))
    disk[lun0:] = super_img
    # vbmeta in lun3 after lun0+super region: geometry says so
    vb_off = len(disk)
    disk += vb.ljust(BS * 16, b"\0")
    with open(path, "wb") as f:
        f.write(disk)
    geometry = {
        "luns": [{"offset_bytes": 0}, {"offset_bytes": 0},
                 {"offset_bytes": 0}, {"offset_bytes": vb_off}],
        "partitions": [
            {"lun": 0, "name": "super", "start": 16, "blocks": len(super_img) // BS},
            {"lun": 3, "name": "vbmeta", "start": 0, "blocks": 16},
        ],
    }
    return geometry, root.hex()


class AdbUsbConfigTest(unittest.TestCase):
    def test_verify_and_apply(self):
        with tempfile.TemporaryDirectory() as td:
            src = os.path.join(td, "disk.img")
            out = os.path.join(td, "disk-adb.img")
            geometry, root = make_disk(src)
            info = mod.inspect(src, geometry)
            self.assertTrue(info["root_match"])
            self.assertTrue(info["tree_match"])
            self.assertEqual(info["root_descriptor"], root)
            self.assertEqual(info["prop_old_count"], 1)
            result = mod.apply(src, geometry, out)
            self.assertNotEqual(result["root_before"], result["root_after"])
            after = mod.inspect(out, geometry)
            self.assertTrue(after["root_match"] and after["tree_match"])
            self.assertEqual(after["prop_new_count"], 1)
            self.assertEqual(after["prop_old_count"], 0)
            # source untouched
            self.assertEqual(mod.inspect(src, geometry)["prop_old_count"], 1)

    def test_refuses_inplace_and_pristine(self):
        with tempfile.TemporaryDirectory() as td:
            src = os.path.join(td, "disk.img.pristine")
            geometry, _ = make_disk(src)
            with self.assertRaises(SystemExit):
                mod.apply(src, geometry, os.path.join(td, "out.img"))
            src2 = os.path.join(td, "disk2.img")
            geometry, _ = make_disk(src2)
            with self.assertRaises(SystemExit):
                mod.apply(src2, geometry, src2)


if __name__ == "__main__":
    unittest.main()
