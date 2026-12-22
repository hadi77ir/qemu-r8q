#!/usr/bin/env python3
"""Build ONE sparse whole-UFS-disk container for r8q (stage 80).

Augustus 2026-12-22: allocate the whole disk, write stock
images, one UFS disk to the emulator instead of partition
drives -- but capacity configurable (32/64/128/256 GB
nominal profiles, his phone is the 256 GB variant, not the
default), sparse backing so host cost stays near the
populated ~11 GiB plus guest writes.

Layout: a single sparse raw container; each UFS LUN is a
slice (offset/size) inside it, presented to QEMU as a raw
blockdev slice (driver=raw,offset=,size=) over the container
(or over a qcow2 overlay of it in snapshot mode -- see
r8q-snapshot.py --ufs-disk).  Partitions sit at exactly
their PIT LBAs inside each LUN slice; USERDATA fills the
LUN0 remainder; GPT backup sits at the end of each slice;
the UFS geometry descriptor total_raw_device_capacity is
the sum of slice sizes (hw/ufs), i.e. the chosen total.

Geometry evidence / labels:
  * Boot LUN1/LUN2 slice = 1099 blocks, LUN3 slice =
    12491 blocks: PIT partition end (xbl_config end
    1094, tziccc end 12486) + backup GPT tail, exactly
    the current verified LUN image sizes.  PIT SGPT
    starts (1019/14253) are not slice ends (SGPT1 sits
    inside xbl); exact silicon LUN allocation-unit
    rounding is unverified and not claimed.
  * LUN0 = total - LUN1 - LUN2 - LUN3.  PIT SGPT0
    (start 3838971) is NOT a capacity: it sits inside
    the userdata remainder on every real variant and
    Odin rewrites SGPT at the device end; ignored.
  * Nominal profile GB = decimal 10^9 bytes, floored to
    4096-byte blocks.  Real UFS raw capacity of a
    nominal variant is part-specific and NOT claimed
    exact here; --total-blocks/--total-bytes override
    with an exact figure (e.g. from the phone's
    /sys/block/sd*/size) when known.
  * RPMB/well-known LUNs are not slices: the container
    models the four PIT LUNs only, as before.

Validation: stock partitions + backup GPT + userdata
image expanded size (sparse userdata.img = 16 GiB) +
--min-userdata-gib must fit the chosen total, else the
build refuses before writing.  Refuses to overwrite.

Example (default 32 GB class, near current boot set):
  make-stock-ufs-disk.py --pit .../csc/R8Q_EUR_OPEN.pit \
      --images .../bl --images .../ap --images .../cp \
      --images .../csc -o .../ufs-disk-32g
  make-stock-ufs-disk.py ... --capacity-profile 256 \
      -o .../ufs-disk-256g
Outputs <out>/disk.img (sparse) + <out>/geometry.json
(profile, total, LUN slices, userdata, partitions).
No Samsung binaries in repo: container lives outside it.
"""
import argparse
import importlib.util
import json
import os
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
spec = importlib.util.spec_from_file_location(
    "make_stock_luns", os.path.join(HERE, "make-stock-luns.py"))
msl = importlib.util.module_from_spec(spec)
spec.loader.exec_module(msl)
BLOCK = msl.BLOCK

# PIT SGPT ends, see docstring.
BOOT_LUN_BLOCKS = 1099
LUN3_BLOCKS = 12491
GPT_TAIL_BLOCKS = 5  # backup entries (4) + header (1)


def plan(total_blocks, parts, min_userdata_blocks):
    """Return (slices, userdata_blocks); slices = [(lun, off, blocks)]."""
    fixed = 2 * BOOT_LUN_BLOCKS + LUN3_BLOCKS
    lun0_blocks = total_blocks - fixed
    userdata = [p for p in parts if p["name"] == "USERDATA"]
    if len(userdata) != 1:
        raise SystemExit("PIT: expected exactly one USERDATA")
    ud_start = userdata[0]["start"]
    userdata_blocks = lun0_blocks - ud_start - GPT_TAIL_BLOCKS
    if userdata_blocks < min_userdata_blocks:
        raise SystemExit(
            f"total {total_blocks} blocks too small: userdata "
            f"remainder {userdata_blocks} blocks "
            f"({userdata_blocks * BLOCK / 2**30:.2f} GiB) < minimum "
            f"{min_userdata_blocks} blocks "
            f"({min_userdata_blocks * BLOCK / 2**30:.2f} GiB); "
            f"stock partitions end at LUN0 block {ud_start}")
    slices = []
    offset = 0
    for lun, blocks in ((0, lun0_blocks), (1, BOOT_LUN_BLOCKS),
                        (2, BOOT_LUN_BLOCKS), (3, LUN3_BLOCKS)):
        slices.append((lun, offset, blocks))
        offset += blocks
    assert offset == total_blocks
    return slices, userdata_blocks


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--pit", required=True)
    ap.add_argument("--images", action="append", default=[])
    ap.add_argument("-o", "--out-dir", required=True)
    ap.add_argument("--capacity-profile", type=int, default=32,
                    choices=(32, 64, 128, 256),
                    help="nominal GB (decimal), default 32")
    ap.add_argument("--total-blocks", type=int, default=None,
                    help="exact total 4096-byte blocks, overrides profile")
    ap.add_argument("--total-bytes", type=int, default=None,
                    help="exact total bytes, overrides profile")
    ap.add_argument("--min-userdata-gib", type=float, default=16,
                    help="minimum userdata remainder (default 16, "
                         "the stock userdata sparse expanded size)")
    args = ap.parse_args()

    if args.total_blocks is not None:
        total_blocks = args.total_blocks
        profile = None
    elif args.total_bytes is not None:
        if args.total_bytes % BLOCK:
            raise SystemExit("--total-bytes must be a multiple of 4096")
        total_blocks = args.total_bytes // BLOCK
        profile = None
    else:
        total_blocks = args.capacity_profile * 10**9 // BLOCK
        profile = args.capacity_profile

    parts = msl.parse_pit(args.pit)
    slices, userdata_blocks = plan(
        total_blocks, parts,
        int(args.min_userdata_gib * 2**30) // BLOCK)

    os.makedirs(args.out_dir, exist_ok=True)
    disk_path = os.path.join(args.out_dir, "disk.img")
    if os.path.exists(disk_path):
        raise SystemExit(f"refusing to overwrite {disk_path}")

    manifest = []
    with open(disk_path, "wb") as f:
        f.truncate(total_blocks * BLOCK)  # sparse
        for lun, off_blocks, blocks in slices:
            manifest += msl.build_lun(
                lun, [p for p in parts if p["lun"] == lun],
                args.images, f"{disk_path}#lun{lun}",
                userdata_blocks,
                total_blocks_override=blocks,
                base_offset=off_blocks * BLOCK,
                out_file=f)

    geometry = {
        "format": "r8q-whole-ufs-disk/1",
        "capacity_profile_gb_nominal_decimal": profile,
        "total_blocks_4096": total_blocks,
        "total_bytes": total_blocks * BLOCK,
        "geometry_total_raw_device_capacity_512": total_blocks * 8,
        "userdata_blocks_4096": userdata_blocks,
        "userdata_bytes": userdata_blocks * BLOCK,
        "luns": [dict(lun=lun, offset_bytes=off * BLOCK,
                      size_bytes=blocks * BLOCK, blocks_4096=blocks)
                 for lun, off, blocks in slices],
        "evidence": {
            "boot_lun_blocks": "PIT xbl_config end 1094 + GPT tail",
            "lun3_blocks": "PIT tziccc end 12486 + GPT tail",
            "lun0": "total minus fixed LUNs; PIT SGPT0 ignored "
                    "(inside userdata remainder, not capacity)",
            "nominal_profile": "decimal GB floored to 4096; real "
                               "UFS raw capacity part-specific, "
                               "use --total-blocks for exact",
        },
        "partitions": manifest,
    }
    geo_path = os.path.join(args.out_dir, "geometry.json")
    with open(geo_path, "w") as f:
        json.dump(geometry, f, indent=1)
    alloc = os.stat(disk_path).st_blocks * 512
    print(f"whole UFS disk: {disk_path} apparent "
          f"{total_blocks * BLOCK} B ({total_blocks} blocks), "
          f"allocated {alloc} B, userdata "
          f"{userdata_blocks * BLOCK / 2**30:.2f} GiB")
    print(f"geometry: {geo_path}")


if __name__ == "__main__":
    main()
