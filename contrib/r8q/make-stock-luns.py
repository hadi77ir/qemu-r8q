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
(e.g. KEYSTORE is provisioned per-device, USERDATA is sized
by --userdata-gib).  Exception, stage 78: EFS/SEC_EFS with no
image are formatted empty ext4 (labelled in the printout and
manifest as formatted-empty) -- stock fstab mounts them as
provisioned filesystems and never formats them itself, so
zero-fill left /efs read-only and init's mkdir/copy steps
failing.  Empty ext4 is honest provisioning, not faked
per-device data: IMEI/factory/carrier contents stay absent
and fail soft exactly as with zero-fill.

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
import argparse, binascii, hashlib, json, os, struct, subprocess
import sys, tempfile, uuid

BLOCK = 4096
GPT_ENTRIES = 128
GPT_ENTRY_SIZE = 128
TYPE_GUID = uuid.UUID("EBD0A0A2-B9E5-4433-87C0-68B6B72699C7")
# Qualcomm boot partitions are found by SBL1 by GPT *type* GUID, not
# by name: the GUID table in stock xbl.elf (SBL1) is, in order, xbl,
# uefi/abl, tz, hyp, ddr, cdt, secdata, devcfg, apdp, ?, aop,
# xbl_config, multiimgoem, multiimgqti, cpucp, ?, ?.  With every
# partition typed Microsoft Basic Data, SBL1's first open
# (partition id 27 -> multiimgoem) fails and boot stops at
# boot_elf_loader.c:1359.  GUIDs below are Qualcomm's published
# partition-label -> type-UUID mapping (Dragonwing partition-table
# doc); the _a variants are the ones SBL1's table carries.  Samsung
# partitions with no Qualcomm GUID keep Basic Data for now.
# abl is the exception: PILDxe in the abl FV auto-loads ABL by
# the PartiGuid in uefipil.cfg, compared against the GPT *type*
# GUID via PartitionDxe's type-GUID protocol (6848de61-...), and
# that GUID is Samsung's BD6928A1-..., not Qualcomm's
# 400FFDCD-... in SBL1's table.  SBL1 still finds/loads abl
# with the Samsung type (verified stock run to PILDxe), so it
# must fall back to name/PIT.  A second alias entry over the
# same LBAs does not work: PartitionDxe's GPT validation flags
# overlapping entries and creates no child for either.
TYPE_GUIDS = {k: uuid.UUID(v) for k, v in {
    "xbl": "DEA0BA2C-CBDD-4805-B4F9-F428251C3E98",
    "xbl_config": "5A325AE4-4276-B66D-0ADD-3494DF27706A",
    "abl": "BD6928A1-4CE0-A038-4F3A-1495E3EDDFFB",  # Samsung, see above
    "tz": "A053AA7F-40B8-4B1C-BA08-2F68AC71A4F4",
    "hyp": "E1A6A689-0C8D-4CC6-B4E8-55A4320FBD8A",
    "ddr": "20A0C19C-286A-42FA-9CE7-F64C3226A794",
    "secdata": "76CFC7EF-039D-4E2C-B81E-4DD8C2CB2A93",
    "devcfg": "F65D4B16-343D-4E25-AAFC-BE99B6556A6D",
    "apdp": "E6E98DA2-E22A-4D12-AB33-169E7DEAA507",
    "aop": "D69E90A5-4CAB-0071-F6DF-AB977F141A7F",
    "multiimgoem": "E126A436-757E-42D0-8D19-0F362F7A62B8",
    "multiimgqti": "846C6F05-EB46-4C0A-A1A3-3648EF3F9D0E",
    "keymaster": "A11D2A7C-D82A-4C2F-8A01-1805240E6626",
    "uefisecapp": "BE8A7E08-1B7A-4CAE-993A-D5B7FB55B3C2",
    "qupfw": "21D1219F-2ED1-4AB4-930A-41A16AE75F7F",
    "devinfo": "65ADDCF4-0C5C-4D9A-AC2D-D90B5CBFCD03",
    "spunvm": "E42E2B4C-33B0-429B-B1EF-D341C547022C",
    "limits": "10A0C19C-516A-5444-5CE3-664C3226A794",
    "logfs": "BC0330EB-3410-4951-A617-03898DBE3372",
    "toolsfv": "97745ABA-135A-44C3-9ADC-05616173C24C",
    "logdump": "5AF80809-AABB-4943-9168-CDFC38742598",
    "persist": "0FC63DAF-8483-4772-8E79-3D69D8477DE4",
}.items()}
NS = uuid.UUID("72685f71-0000-4000-8000-000000000001")
# Partitions stock mounts as provisioned ext4 and never formats
# itself; formatted empty when the package has no image (above).
# SPU is deliberately not here: ABL expects a Samsung block
# magic there, empty ext4 would not satisfy it.
FORMAT_EMPTY_EXT4 = {"EFS", "SEC_EFS"}

def format_empty_ext4(f, offset, blocks, name):
    """Write a fresh empty ext4 of blocks*BLOCK at offset in f.

    Returns (size, sha256).  Deterministic UUID from the same
    namespace as the GPT entries; mke2fs timestamps are not
    pinned, the manifest sha256 records what was written.
    """
    label = name.lower()
    fs_uuid = uuid.uuid5(NS, f"r8q-stock:formatted-empty:{label}")
    with tempfile.NamedTemporaryFile(suffix=".ext4") as tmp:
        tmp.truncate(blocks * BLOCK)
        subprocess.run(
            ["mke2fs", "-q", "-F", "-t", "ext4", "-b", str(BLOCK),
             "-L", label, "-U", str(fs_uuid), tmp.name, str(blocks)],
            check=True)
        h = hashlib.sha256()
        tmp.seek(0)
        f.seek(offset)
        while True:
            chunk = tmp.read(8 << 20)
            if not chunk:
                break
            h.update(chunk)
            f.write(chunk)
    return blocks * BLOCK, h.hexdigest()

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

SPARSE_MAGIC = 0xED26FF3A

def open_image(path, is_lz4):
    f = open(path, "rb")
    if is_lz4:
        import lz4.frame
        return lz4.frame.LZ4FrameFile(f, "rb")
    return f

def sparse_total_blocks(path, is_lz4):
    """Expanded size in blocks if the image is Android sparse, else None."""
    with open_image(path, is_lz4) as f:
        hdr = f.read(28)
    if len(hdr) < 28:
        return None
    magic, _, _, _, _, blk_sz, total_blks = struct.unpack_from("<IHHHHII", hdr)
    if magic != SPARSE_MAGIC:
        return None
    return total_blks * blk_sz // BLOCK

def _chunks(head, src):
    yield head
    while True:
        chunk = src.read(8 << 20)
        if not chunk:
            return
        yield chunk

def write_image(f, part_offset, path, is_lz4):
    """Stream a partition image into the LUN at part_offset, expanding
    Android sparse images (super/userdata/persist/... in the stock
    package are sparse, not raw).  Returns (expanded_size, sha256).
    Never loads a whole image into RAM."""
    h = hashlib.sha256()
    written = 0
    f.seek(part_offset)
    with open_image(path, is_lz4) as src:
        head = src.read(28)
        magic = struct.unpack_from("<I", head)[0] if len(head) >= 4 else 0
        if magic != SPARSE_MAGIC:
            for chunk in _chunks(head, src):
                if chunk:
                    f.write(chunk); h.update(chunk); written += len(chunk)
            return written, h.hexdigest()
        (_, _, _, file_hdr_sz, chunk_hdr_sz, blk_sz,
         total_blks, total_chunks) = struct.unpack_from("<IHHHHIII", head)
        if file_hdr_sz > 28:
            src.read(file_hdr_sz - 28)
        for _ in range(total_chunks):
            chdr = src.read(chunk_hdr_sz)
            ctype, _, chunk_blks, total_sz = struct.unpack_from("<HHII", chdr)
            data_sz = total_sz - chunk_hdr_sz
            if ctype == 0xCAC1:  # RAW
                remaining = data_sz
                while remaining:
                    chunk = src.read(min(remaining, 8 << 20))
                    if not chunk:
                        raise SystemExit(f"{path}: truncated sparse RAW chunk")
                    f.write(chunk); h.update(chunk)
                    written += len(chunk); remaining -= len(chunk)
            elif ctype == 0xCAC2:  # FILL
                fill = src.read(4)
                block = fill * (blk_sz // 4)
                for _ in range(chunk_blks):
                    f.write(block); h.update(block); written += blk_sz
            elif ctype == 0xCAC3:  # DONT_CARE: leave sparse zeros, but
                # the expanded hash must cover them
                zero = b"\0" * blk_sz
                for _ in range(chunk_blks):
                    h.update(zero); written += blk_sz
                f.seek(part_offset + written)
            elif ctype == 0xCAC4:  # CRC32, no output
                src.read(data_sz)
            else:
                raise SystemExit(f"{path}: bad sparse chunk type {ctype:#x}")
    if written != total_blks * blk_sz:
        raise SystemExit(f"{path}: sparse expanded {written} B, "
                         f"header says {total_blks * blk_sz} B")
    return written, h.hexdigest()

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

def build_lun(lun, parts, dirs, out_path, userdata_blocks,
              total_blocks_override=None, base_offset=0,
              out_file=None):
    # Whole-disk mode (make-stock-ufs-disk.py): the LUN is a
    # slice of one container file at base_offset with an exact
    # total_blocks_override; GPT/userdata derive from it and
    # overflow is an error, never a silent resize.
    # Resolve partition contents first so failures happen before writing.
    resolved, missing, formatted = [], [], []
    for p in parts:
        if p["name"].startswith(("PGPT", "SGPT")):
            continue
        blocks = p["blocks"]
        if blocks == 0:  # USERDATA/PAD: remainder on device
            blocks = userdata_blocks if p["name"] == "USERDATA" else 0
            if blocks == 0:
                continue
        path, is_lz4 = find_image(p["file"], dirs)
        if path:
            sp = sparse_total_blocks(path, is_lz4)
            if sp is not None:
                # e.g. userdata sparse expands to 16 GiB; the PIT
                # remainder partition must be at least that large.
                blocks = max(blocks, sp)
                size = sp * BLOCK
            else:
                size = os.path.getsize(path)
                if is_lz4:
                    # Decompressed size unknown without reading it;
                    # write_image enforces the partition bound via
                    # the final size check below.
                    size = None
            if size is not None and size > blocks * BLOCK:
                raise SystemExit(
                    f"LUN{lun} {p['name']}: image {path} expands to "
                    f"{size} B, partition is {blocks * BLOCK} B")
        elif p["name"] in FORMAT_EMPTY_EXT4:
            formatted.append(p["name"])
        else:
            missing.append(p["name"])
        resolved.append((p, blocks, path, is_lz4))
    resolved.sort(key=lambda t: t[0]["start"])
    last = max(p["start"] + b for p, b, _, _ in resolved)
    gpt_blocks = GPT_ENTRIES * GPT_ENTRY_SIZE // BLOCK
    total_blocks = last + gpt_blocks + 1  # backup entries + header
    if total_blocks_override is not None:
        if total_blocks_override < total_blocks:
            raise SystemExit(
                f'LUN{lun}: partitions end at block {last}, need '
                f'{total_blocks} blocks with backup GPT, slice is '
                f'{total_blocks_override} blocks')
        total_blocks = total_blocks_override
    first_usable = 2 + gpt_blocks
    last_usable = total_blocks - gpt_blocks - 2

    entries = bytearray(GPT_ENTRIES * GPT_ENTRY_SIZE)
    for i, (p, blocks, _, _) in enumerate(resolved):
        name = p["name"].lower()
        uniq = uuid.uuid5(NS, f"r8q-stock:lun{lun}:{name}")
        struct.pack_into("<16s16sQQQ", entries, i * GPT_ENTRY_SIZE,
                         TYPE_GUIDS.get(name, TYPE_GUID).bytes_le,
                         uniq.bytes_le,
                         p["start"], p["start"] + blocks - 1, 0)
        enc = name.encode("utf-16-le")
        entries[i * GPT_ENTRY_SIZE + 56:i * GPT_ENTRY_SIZE + 56 + len(enc)] = enc
    entries_crc = binascii.crc32(bytes(entries)) & 0xffffffff
    disk_guid = uuid.uuid5(NS, f"r8q-stock:lun{lun}:disk")

    if out_file is None and os.path.exists(out_path):
        raise SystemExit(f"refusing to overwrite {out_path}")
    f = out_file if out_file is not None else open(out_path, "wb")
    try:
        if out_file is None:
            f.truncate(total_blocks * BLOCK)
        # Protective MBR
        mbr = bytearray(BLOCK)
        mbr[446 + 4] = 0xEE
        struct.pack_into("<II", mbr, 446 + 8, 1, min(total_blocks - 1, 0xffffffff))
        mbr[510:512] = b"\x55\xaa"
        f.seek(base_offset); f.write(mbr)
        f.seek(base_offset + BLOCK)
        f.write(gpt_header(1, total_blocks - 1, first_usable, last_usable,
                           disk_guid, 2, entries_crc))
        f.seek(base_offset + 2 * BLOCK); f.write(entries)
        f.seek(base_offset + (total_blocks - 1 - gpt_blocks) * BLOCK)
        f.write(entries)
        f.seek(base_offset + (total_blocks - 1) * BLOCK)
        f.write(gpt_header(total_blocks - 1, 1, first_usable, last_usable,
                           disk_guid, total_blocks - 1 - gpt_blocks,
                           entries_crc))
        for p, blocks, path, is_lz4 in resolved:
            if path:
                size, sha = write_image(f, base_offset + p["start"] * BLOCK,
                                        path, is_lz4)
                if size > blocks * BLOCK:
                    raise SystemExit(
                        f"LUN{lun} {p['name']}: image {path} expanded "
                        f"to {size} B, partition is {blocks * BLOCK} B")
                p["_size"], p["_sha"] = size, sha
            elif p["name"] in FORMAT_EMPTY_EXT4:
                size, sha = format_empty_ext4(
                    f, base_offset + p["start"] * BLOCK, blocks, p["name"])
                p["_size"], p["_sha"] = size, sha
    finally:
        if out_file is None:
            f.close()
    print(f"LUN{lun}: {out_path} {total_blocks * BLOCK} B "
          f"({len(resolved)} partitions, zero-filled: "
          f"{', '.join(missing) if missing else 'none'}; "
          f"formatted-empty ext4: "
          f"{', '.join(formatted) if formatted else 'none'})")
    return [dict(lun=lun, name=p["name"].lower(), start=p["start"],
                 blocks=b, populated=path is not None,
                 formatted_empty=(path is None and
                                  p["name"] in FORMAT_EMPTY_EXT4),
                 sha256=p.get("_sha"), image_size=p.get("_size", 0))
            for p, b, path, _ in resolved]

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
