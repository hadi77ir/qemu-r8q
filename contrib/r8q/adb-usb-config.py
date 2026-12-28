#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Labelled deviation: adb-bearing USB config on a stock disk copy.

Stock r8q sets persist.sys.usb.config=mtp,conn_gadget in
product/etc/build.prop (vendor default.prop agrees); vendor
init.qcom.usb.rc already has the mtp,conn_gadget,adb action
(start adbd, ffs.adb as f4).  This tool edits that one prop
value on a *copy* of the whole-UFS disk, rebuilds the product
dm-verity hashtree, and updates the vbmeta hashtree root digest
to match.  The vbmeta signature no longer verifies -- that is
the labelled deviation, reversible by deleting the copy; the
pristine/persist disks are never written.  Whether ABL/libavb
in the emulator tolerates the edited descriptor, and whether
framework UsbDeviceManager keeps adb with ADB_ENABLED unset,
are live-boot questions this tool does not prejudge.

Alternatives assessed (stage205 ledger): /data persistent
props and Settings adb_enabled sit behind FBE; kernel cmdline
androidboot.* only becomes ro.boot.* (no usb-config consumer);
build.prop surgery is the modder-standard surface and the only
one reachable offline.  ro.adb.secure stays 1: interface
appearance is the gate here, RSA auth is the next one.
"""
import argparse
import hashlib
import json
import os
import struct
import sys

BS = 4096
PROP_OLD = b"persist.sys.usb.config=mtp,conn_gadget\n"
PROP_NEW = b"persist.sys.usb.config=mtp,conn_gadget,adb\n"
# Same-size edit: shrink a comment line by the 4 added bytes so
# ext4 metadata (inode size/extents) stays untouched.
COMMENT_OLD = b"####################################\n"
COMMENT_NEW = b"################################\n"
assert len(PROP_NEW) - len(PROP_OLD) == len(COMMENT_OLD) - len(COMMENT_NEW)


def hash_level(blocks, salt):
    out, cur = [], b""
    for b in blocks:
        cur += hashlib.sha256(salt + b).digest()
        if len(cur) == BS:
            out.append(cur)
            cur = b""
    if cur:
        out.append(cur.ljust(BS, b"\0"))
    return out


def hashtree(data_blocks, salt):
    """dm-verity v1 tree, top level first; returns (tree, root)."""
    levels = [hash_level(data_blocks, salt)]
    while len(levels[-1]) > 1:
        levels.append(hash_level(iter(levels[-1]), salt))
    root = hashlib.sha256(salt + levels[-1][0]).digest()
    tree = b"".join(b for lvl in reversed(levels) for b in lvl)
    return tree, root


def partition(geometry, name):
    for p in geometry["partitions"]:
        if p["name"] == name:
            lun = geometry["luns"][p["lun"]]
            return lun["offset_bytes"] + p["start"] * BS, p["blocks"] * BS
    raise SystemExit(f"partition {name} not in geometry")


def product_extent(disk, super_off):
    disk.seek(super_off + BS)
    geo = disk.read(52)
    if struct.unpack_from("<I", geo, 0)[0] != 0x616C4467:
        raise SystemExit("super geometry magic mismatch")
    max_size = struct.unpack_from("<I", geo, 40)[0]
    disk.seek(super_off + 3 * BS)
    raw = disk.read(max_size)
    if struct.unpack_from("<I", raw, 0)[0] != 0x414C5030:
        raise SystemExit("liblp header magic mismatch")
    header_size, tables_size = struct.unpack_from("<I", raw, 8)[0], struct.unpack_from("<I", raw, 44)[0]
    tables = raw[header_size:header_size + tables_size]
    po, pn, pe = struct.unpack_from("<III", raw, 80)
    eo, en, ee = struct.unpack_from("<III", raw, 92)
    extents = [struct.unpack_from("<QIQI", tables, eo + i * ee) for i in range(en)]
    for i in range(pn):
        b = tables[po + i * pe:po + (i + 1) * pe]
        name = b[:36].split(b"\0")[0].decode()
        if name != "product":
            continue
        first, num = struct.unpack_from("<II", b, 40)
        if num != 1 or extents[first][1] != 0:
            raise SystemExit("product extent shape unsupported")
        sectors, _, target, _ = extents[first]
        return super_off + target * 512, sectors * 512
    raise SystemExit("product logical partition not found")


def vbmeta_product(disk, vbmeta_off):
    disk.seek(vbmeta_off)
    vb = disk.read(65536)
    if vb[:4] != b"AVB0":
        raise SystemExit("vbmeta magic mismatch")
    auth_size = struct.unpack_from(">Q", vb, 12)[0]
    desc_off, desc_size = struct.unpack_from(">QQ", vb, 96)
    base = 256 + auth_size + desc_off
    desc = vb[base:base + desc_size]
    i = 0
    while i < len(desc):
        tag, nbf = struct.unpack_from(">QQ", desc, i)
        d = desc[i:]
        if tag == 1:  # hashtree
            ver, img, toff, tsz = struct.unpack_from(">IQQQ", d, 16)
            dbs, hbs = struct.unpack_from(">II", d, 44)
            algo = d[72:104].split(b"\0")[0]
            pnl, sl, rdl, flags = struct.unpack_from(">IIII", d, 104)
            name = d[180:180 + pnl]
            if name == b"product":
                if (ver, dbs, hbs, algo) != (1, BS, BS, b"sha256"):
                    raise SystemExit(f"product hashtree shape unsupported: {ver} {dbs} {hbs} {algo}")
                return {
                    "image_size": img, "tree_offset": toff, "tree_size": tsz,
                    "salt": d[180 + pnl:180 + pnl + sl],
                    "root": d[180 + pnl + sl:180 + pnl + sl + rdl],
                    "root_disk_off": vbmeta_off + base + i + 180 + pnl + sl,
                    "flags": flags,
                }
        i += 16 + nbf
    raise SystemExit("product hashtree descriptor not found")


def product_data_blocks(disk, prod_off, size):
    disk.seek(prod_off)
    left = size
    while left:
        b = disk.read(min(BS, left))
        left -= len(b)
        yield b.ljust(BS, b"\0")


def inspect(disk_path, geometry):
    with open(disk_path, "rb") as disk:
        super_off, _ = partition(geometry, "super")
        vbmeta_off, _ = partition(geometry, "vbmeta")
        prod_off, prod_size = product_extent(disk, super_off)
        desc = vbmeta_product(disk, vbmeta_off)
        tree, root = hashtree(product_data_blocks(disk, prod_off, desc["image_size"]), desc["salt"])
        disk.seek(prod_off + desc["tree_offset"])
        tree_on_disk = disk.read(desc["tree_size"])
        disk.seek(prod_off)
        data = disk.read(desc["image_size"])
        return {
            "product_offset": prod_off, "product_size": prod_size,
            "image_size": desc["image_size"], "tree_size": desc["tree_size"],
            "root_descriptor": desc["root"].hex(), "root_computed": root.hex(),
            "root_match": root == desc["root"], "tree_match": tree == tree_on_disk,
            "prop_old_count": data.count(PROP_OLD), "prop_new_count": data.count(PROP_NEW),
            "_desc": desc, "_data": data,
        }


def sparse_copy(src, dst):
    size = os.path.getsize(src)
    with open(src, "rb") as r, open(dst, "wb") as w:
        done = 0
        while done < size:
            chunk = r.read(1 << 22)
            if chunk.strip(b"\0"):
                w.seek(done)
                w.write(chunk)
            done += len(chunk)
        w.truncate(size)


def apply(src, geometry, out):
    if os.path.abspath(src) == os.path.abspath(out):
        raise SystemExit("refusing in-place edit; --out must be a copy")
    if ".pristine" in src:
        raise SystemExit("refusing pristine disk as source")
    info = inspect(src, geometry)
    if not (info["root_match"] and info["tree_match"]):
        raise SystemExit("stock hashtree does not verify; refusing to edit")
    if info["prop_old_count"] != 1 or info["prop_new_count"] != 0:
        raise SystemExit(f"prop shape unexpected: old={info['prop_old_count']} new={info['prop_new_count']}")
    data = info["_data"]
    if data.count(COMMENT_OLD) < 1:
        raise SystemExit("comment slack line not found")
    # Edit only inside the build.prop neighbourhood: prop line and
    # the nearest preceding comment banner.
    prop_at = data.index(PROP_OLD)
    comment_at = data.rindex(COMMENT_OLD, 0, prop_at)
    edited = bytearray(data)
    edited[prop_at:prop_at + len(PROP_OLD)] = PROP_NEW
    # PROP_NEW is 4 bytes longer; bytearray slice assignment grew
    # the buffer -- shrink the comment to restore exact size.
    del edited[comment_at:comment_at + len(COMMENT_OLD)]
    edited[comment_at:comment_at] = COMMENT_NEW
    assert len(edited) == len(data)
    desc = info["_desc"]
    tree, root = hashtree((bytes(edited[i:i + BS]) for i in range(0, len(edited), BS)), desc["salt"])
    if len(tree) != desc["tree_size"]:
        raise SystemExit("rebuilt tree size mismatch")
    sparse_copy(src, out)
    with open(out, "r+b") as disk:
        # Write only changed data blocks, the tree, and the root.
        changed = 0
        for i in range(0, len(data), BS):
            if edited[i:i + BS] != data[i:i + BS]:
                disk.seek(info["product_offset"] + i)
                disk.write(edited[i:i + BS])
                changed += 1
        disk.seek(info["product_offset"] + desc["tree_offset"])
        disk.write(tree)
        disk.seek(desc["root_disk_off"])
        disk.write(root)
    after = inspect(out, geometry)
    if not (after["root_match"] and after["tree_match"] and after["prop_new_count"] == 1):
        raise SystemExit("post-edit verification failed")
    return {"changed_data_blocks": changed, "root_before": info["root_descriptor"],
            "root_after": after["root_computed"], "out": out,
            "deviation": "product build.prop usb config + hashtree + vbmeta root digest; vbmeta signature invalidated"}


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("mode", choices=["verify", "apply"])
    ap.add_argument("--disk", required=True)
    ap.add_argument("--geometry", required=True)
    ap.add_argument("--out")
    args = ap.parse_args(argv)
    with open(args.geometry) as f:
        geometry = json.load(f)
    if args.mode == "verify":
        info = inspect(args.disk, geometry)
        print(json.dumps({k: v for k, v in info.items() if not k.startswith("_")}, indent=2))
        return 0 if info["root_match"] and info["tree_match"] else 1
    if not args.out:
        ap.error("apply needs --out")
    print(json.dumps(apply(args.disk, geometry, args.out), indent=2))
    return 0


if __name__ == "__main__":
    sys.exit(main())
