#!/usr/bin/env python3
"""Build all four stock UFS LUN images for r8q from a Samsung PIT.

Inputs are the user's own stock package, extracted OUTSIDE this repo
(BL/AP/CP/CSC tar members, usually *.lz4); no Samsung/Qualcomm
binaries belong in the repo.  The PIT (from the CSC tar, e.g.
R8Q_EUR_OPEN.pit) gives every partition's LUN, start block and block
count (4096-byte blocks); this writes sparse raw LUN images with a
GPT whose entries sit at exactly those LBAs, populated with the
decompressed partition images where present and zero-filled (with a
printed list) where the package has no image for a partition
(e.g. EFS/KEYSTORE are provisioned per-device, USERDATA is sized
by --userdata-gib).

GPT partition names are the PIT names lower-cased, matching the
on-device GPT (xbl, abl, boot, ...); ABL/XBL look partitions up by
name.  PGPT*/SGPT* PIT entries describe the GPT itself and are not
emitted as partitions.  GUIDs are deterministic (UUIDv5).

Example:
  make-stock-luns.py --pit ~/workspace/ingredients/r8q-stock/csc/R8Q_EUR_OPEN.pit \
      --images ~/workspace/ingredients/r8q-stock/bl \
      --images ~/workspace/ingredients/r8q-stock/ap \
      --images ~/workspace/ingredients/r8q-stock/cp \
      --images ~/workspace/ingredients/r8q-stock/csc \
      -o ~/workspace/ingredients/r8q-stock/luns
"""
import argparse, binascii, hashlib, json, os, struct, sys, uuid

BLOCK = 4096
GPT_ENTRIES = 128
GPT_ENTRY_SIZE = 128
TYPE_GUID = uuid.UUID("EBD0A0A2-B9E5-4433-87C0-68B6B72699C7")
NS = uuid.UUID("72685f71-0000-4000-8000-000000000001")

def parse_pit(path):
    d = open(path, "rb").read()
    magic, count = struct.unpack_from("<II", d, 0)
    if magic != 0x12349876:
        raise SystemExit(f"{path}: bad PIT magic {magic:#x}")
    parts = []
    for i in range(count):
        e = d[28 + i * 132:28 + (i + 1) * 132]
        vals = struct.unpack_from("<IIIIIIIII", e, 0)
        name = e[36:68].split(b"\0")[0].decode()
        fn = e[68:100].split(b"\0")[0].decode()
        parts.append(dict(idx=i, part_id=vals[2], start=vals[5],
                          blocks=vals[6], lun=vals[7], name=name, file=fn))
    return parts

def find_image(fn, dirs):
    """Return (path, is_lz4) for a PIT file name, or (None, False)."""
    if not fn:
        return None, False
    for d in dirs:
        for cand, lz4 in ((fn, False), (fn + ".lz4", True)):
            p = os.path.join(d, cand)
            if os.path.exists(p):
                return p, lz4
    return None, False

def image_bytes(path, is_lz4):
    data = open(path, "rb").read()
    if is_lz4:
        import lz4.frame
        data = lz4.frame.decompress(data)
    return data

def gpt_header(my_lba, alt_lba, first_usable, last_usable, disk_guid,
               entries_lba, entries_crc):
    hdr = bytearray(BLOCK)
    struct.pack_into("<8sIIIIQQQQ16sQIII", hdr, 0,
                     b"EFI PART", 0x00010000, 92, 0, 0,
                     my_lba, alt_lba, first_usable, last_usable,
                     disk_guid.bytes_le, entries_lba,
                     GPT_ENTRIES, GPT_ENTRY_SIZE, entries_crc)
    crc = binascii.crc32(bytes(hdr[:92])) & 0xffffffff
    struct.pack_into("<I", hdr, 16, crc)
    return bytes(hdr)

def build_lun(lun, parts, dirs, out_path, userdata_blocks):
    # Resolve partition contents first so failures happen before writing.
    resolved, missing = [], []
    for p in parts:
        if p["name"].startswith(("PGPT", "SGPT")):
            continue
        blocks = p["blocks"]
        if blocks == 0:  # USERDATA/PAD: remainder on device
            blocks = userdata_blocks if p["name"] == "USERDATA" else 0
            if blocks == 0:
                continue
        path, is_lz4 = find_image(p["file"], dirs)
        data = image_bytes(path, is_lz4) if path else None
        if data is not None and len(data) > blocks * BLOCK:
            raise SystemExit(
                f"LUN{lun} {p['name']}: image {path} is {len(data)} B, "
                f"partition is {blocks * BLOCK} B")
        if data is None:
            missing.append(p["name"])
        resolved.append((p, blocks, data))
    resolved.sort(key=lambda t: t[0]["start"])
    last = max(p["start"] + b for p, b, _ in resolved)
    gpt_blocks = GPT_ENTRIES * GPT_ENTRY_SIZE // BLOCK
    total_blocks = last + gpt_blocks + 1  # backup entries + header
    first_usable = 2 + gpt_blocks
    last_usable = total_blocks - gpt_blocks - 2

    entries = bytearray(GPT_ENTRIES * GPT_ENTRY_SIZE)
    for i, (p, blocks, _) in enumerate(resolved):
        name = p["name"].lower()
        uniq = uuid.uuid5(NS, f"r8q-stock:lun{lun}:{name}")
        struct.pack_into("<16s16sQQQ", entries, i * GPT_ENTRY_SIZE,
                         TYPE_GUID.bytes_le, uniq.bytes_le,
                         p["start"], p["start"] + blocks - 1, 0)
        enc = name.encode("utf-16-le")
        entries[i * GPT_ENTRY_SIZE + 56:i * GPT_ENTRY_SIZE + 56 + len(enc)] = enc
    entries_crc = binascii.crc32(bytes(entries)) & 0xffffffff
    disk_guid = uuid.uuid5(NS, f"r8q-stock:lun{lun}:disk")

    if os.path.exists(out_path):
        raise SystemExit(f"refusing to overwrite {out_path}")
    with open(out_path, "wb") as f:
        f.truncate(total_blocks * BLOCK)
        # Protective MBR
        mbr = bytearray(BLOCK)
        mbr[446 + 4] = 0xEE
        struct.pack_into("<II", mbr, 446 + 8, 1, min(total_blocks - 1, 0xffffffff))
        mbr[510:512] = b"\x55\xaa"
        f.seek(0); f.write(mbr)
        f.seek(BLOCK)
        f.write(gpt_header(1, total_blocks - 1, first_usable, last_usable,
                           disk_guid, 2, entries_crc))
        f.seek(2 * BLOCK); f.write(entries)
        f.seek((total_blocks - 1 - gpt_blocks) * BLOCK); f.write(entries)
        f.seek((total_blocks - 1) * BLOCK)
        f.write(gpt_header(total_blocks - 1, 1, first_usable, last_usable,
                           disk_guid, total_blocks - 1 - gpt_blocks,
                           entries_crc))
        for p, blocks, data in resolved:
            if data:
                f.seek(p["start"] * BLOCK); f.write(data)
    print(f"LUN{lun}: {out_path} {total_blocks * BLOCK} B "
          f"({len(resolved)} partitions, zero-filled: "
          f"{', '.join(missing) if missing else 'none'})")
    return [dict(lun=lun, name=p["name"].lower(), start=p["start"],
                 blocks=b, populated=data is not None,
                 sha256=hashlib.sha256(data).hexdigest() if data else None,
                 image_size=len(data) if data else 0)
            for p, b, data in resolved]

def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--pit", required=True)
    ap.add_argument("--images", action="append", default=[],
                    help="directory of extracted stock images (repeatable)")
    ap.add_argument("-o", "--out-dir", required=True)
    ap.add_argument("--userdata-gib", type=float, default=8)
    args = ap.parse_args()
    parts = parse_pit(args.pit)
    os.makedirs(args.out_dir, exist_ok=True)
    manifest = []
    for lun in sorted({p["lun"] for p in parts}):
        manifest += build_lun(
            lun, [p for p in parts if p["lun"] == lun], args.images,
            os.path.join(args.out_dir, f"lun{lun}.img"),
            int(args.userdata_gib * 2**30) // BLOCK)
    with open(os.path.join(args.out_dir, "manifest.json"), "w") as f:
        json.dump(manifest, f, indent=1)
    print(f"manifest: {os.path.join(args.out_dir, 'manifest.json')}")

if __name__ == "__main__":
    main()
