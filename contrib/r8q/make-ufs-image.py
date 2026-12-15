#!/usr/bin/env python3
"""Build a raw GPT disk image for one emulated UFS LUN (r8q / SM8250).

Reads a JSON manifest describing partitions in order and an images
directory holding ``<name>.img`` files, and writes a sparse raw image
with a protective MBR and primary+backup GPT. Intended as the backing
file for a QEMU ``ufs-lu`` device (user LUN); boot LUNs get their own
images built the same way.

Manifest format::

    {
      "logical_block_size": 4096,          // 512 or 4096 (default 4096)
      "alignment_bytes": 1048576,          // partition alignment (default 1 MiB)
      "disk_size_bytes": null,             // null = fit partitions + backup GPT
      "partitions": [
        {"name": "boot", "size_bytes": 67108864},
        {"name": "super", "size_bytes": 10292822016, "image": "super_empty.img"},
        {"name": "xbl", "size_bytes": 8388608, "image": null}
      ]
    }

Per partition: ``image`` defaults to ``<name>.img`` in the images dir;
``"image": null`` means an all-zero placeholder partition. A missing
image file is an error unless ``--allow-missing-images`` is given, in
which case that partition is left zero-filled (with a warning) -- this
is how stock bootchain partitions are stubbed before the BL package
is available. ``size_bytes`` may be null only when the image exists;
the partition then takes the image size rounded up to the alignment.
Optional per-partition fields: ``type_guid``, ``attributes`` (int).

GUIDs are deterministic (UUIDv5 over fixed strings) so identical
inputs produce byte-identical GPTs. The output file must not exist;
the script refuses to overwrite.

No Samsung/Qualcomm/Apple binaries belong in this repo: partition
images live outside it (e.g. ~/workspace/ingredients/) and only the
manifest (names/sizes) is recorded here.
"""

import argparse
import binascii
import json
import os
import struct
import sys
import uuid

# Microsoft basic data partition type; Android GPTs in the wild use a
# mix of this and per-partition unique type GUIDs. ABL/Linux find
# partitions by name, so the type GUID is not load-bearing here, but it
# can be overridden per partition in the manifest.
DEFAULT_TYPE_GUID = "EBD0A0A2-B9E5-4433-87C0-68B6B72699C7"
GUID_NAMESPACE = uuid.UUID("72685f71-0000-4000-8000-000000000001")  # "r8q\0..."
GPT_ENTRIES = 128
GPT_ENTRY_SIZE = 128


def deterministic_guid(kind, name):
    return uuid.uuid5(GUID_NAMESPACE, f"r8q-ufs:{kind}:{name}")


def guid_bytes(g):
    """GPT stores GUIDs with the first three fields little-endian."""
    return g.bytes_le


def align_up(value, alignment):
    return (value + alignment - 1) // alignment * alignment


def load_manifest(path):
    with open(path, "r", encoding="utf-8") as f:
        m = json.load(f)
    if not isinstance(m.get("partitions"), list) or not m["partitions"]:
        raise SystemExit("manifest: 'partitions' must be a non-empty list")
    names = [p.get("name") for p in m["partitions"]]
    if any(not n or len(n) > 36 for n in names):
        raise SystemExit("manifest: partition names must be 1..36 chars")
    if len(set(names)) != len(names):
        raise SystemExit("manifest: duplicate partition names")
    if len(names) > GPT_ENTRIES:
        raise SystemExit(f"manifest: at most {GPT_ENTRIES} partitions")
    return m


def plan_partitions(manifest, images_dir, allow_missing, lbs, alignment):
    """Resolve sizes/images and assign LBAs. Returns (parts, first_usable)."""
    gpt_blocks = (GPT_ENTRIES * GPT_ENTRY_SIZE) // lbs
    first_usable = 2 + gpt_blocks  # protective MBR + header + entries
    # Align the first partition like the rest (1 MiB by default).
    cursor = align_up(first_usable * lbs, alignment) // lbs
    parts = []
    for spec in manifest["partitions"]:
        name = spec["name"]
        image = spec.get("image", f"{name}.img")
        image_path = None
        image_size = 0
        if image is not None:
            image_path = os.path.join(images_dir, image)
            if os.path.exists(image_path):
                image_size = os.path.getsize(image_path)
            elif allow_missing:
                print(f"warning: {name}: image {image_path} missing, "
                      "zero-filled placeholder", file=sys.stderr)
                image_path = None
            else:
                raise SystemExit(
                    f"{name}: image {image_path} not found "
                    "(use --allow-missing-images for placeholders)")
        size = spec.get("size_bytes")
        if size is None:
            if not image_size:
                raise SystemExit(
                    f"{name}: size_bytes is null and no image to size from")
            size = align_up(image_size, alignment)
        if size <= 0 or size % lbs:
            raise SystemExit(
                f"{name}: size_bytes {size} must be a positive multiple "
                f"of the logical block size {lbs}")
        if image_size > size:
            raise SystemExit(
                f"{name}: image is {image_size} bytes, larger than the "
                f"{size}-byte partition")
        blocks = size // lbs
        parts.append({
            "name": name,
            "first_lba": cursor,
            "last_lba": cursor + blocks - 1,
            "size_bytes": size,
            "image_path": image_path,
            "image_size": image_size,
            "type_guid": uuid.UUID(spec.get("type_guid", DEFAULT_TYPE_GUID)),
            "unique_guid": deterministic_guid("partition", name),
            "attributes": int(spec.get("attributes", 0)),
        })
        cursor += blocks
        cursor = align_up(cursor * lbs, alignment) // lbs
    return parts, first_usable, cursor


def gpt_entries_blob(parts):
    blob = bytearray(GPT_ENTRIES * GPT_ENTRY_SIZE)
    for i, p in enumerate(parts):
        off = i * GPT_ENTRY_SIZE
        blob[off:off + 16] = guid_bytes(p["type_guid"])
        blob[off + 16:off + 32] = guid_bytes(p["unique_guid"])
        struct.pack_into("<QQQ", blob, off + 32,
                         p["first_lba"], p["last_lba"], p["attributes"])
        name_utf16 = p["name"].encode("utf-16-le")
        blob[off + 56:off + 56 + len(name_utf16)] = name_utf16
    return bytes(blob)


def gpt_header(lbs, my_lba, alt_lba, first_usable, last_usable,
               disk_guid, entries_lba, entries_blob):
    header = bytearray(lbs)
    struct.pack_into("<8sIIII", header, 0, b"EFI PART", 0x00010000, 92, 0, 0)
    struct.pack_into("<QQQQ", header, 24, my_lba, alt_lba,
                     first_usable, last_usable)
    header[56:72] = guid_bytes(disk_guid)
    struct.pack_into("<QIII", header, 72, entries_lba,
                     GPT_ENTRIES, GPT_ENTRY_SIZE,
                     binascii.crc32(entries_blob) & 0xFFFFFFFF)
    crc = binascii.crc32(bytes(header[:92])) & 0xFFFFFFFF
    struct.pack_into("<I", header, 16, crc)
    return bytes(header)


def protective_mbr(lbs, total_blocks):
    mbr = bytearray(lbs)
    # One 0xEE partition covering the disk (clamped to 32 bits).
    size = min(total_blocks - 1, 0xFFFFFFFF)
    struct.pack_into("<B3sB3sII", mbr, 446, 0, b"\x00\x02\x00", 0xEE,
                     b"\xff\xff\xff", 1, size)
    mbr[510:512] = b"\x55\xaa"
    return bytes(mbr)


def build(args):
    manifest = load_manifest(args.manifest)
    lbs = args.logical_block_size or manifest.get("logical_block_size", 4096)
    if lbs not in (512, 4096):
        raise SystemExit("logical block size must be 512 or 4096")
    alignment = manifest.get("alignment_bytes", 1048576)
    if alignment % lbs:
        raise SystemExit("alignment_bytes must be a multiple of block size")
    if os.path.exists(args.output):
        raise SystemExit(f"refusing to overwrite {args.output}")

    parts, first_usable, cursor = plan_partitions(
        manifest, args.images, args.allow_missing_images, lbs, alignment)
    gpt_blocks = (GPT_ENTRIES * GPT_ENTRY_SIZE) // lbs
    # Backup GPT: entries + header at the end of the disk.
    min_blocks = cursor + gpt_blocks + 1
    disk_size = manifest.get("disk_size_bytes")
    if disk_size is None:
        total_blocks = min_blocks
    else:
        if disk_size % lbs:
            raise SystemExit("disk_size_bytes must be a multiple of block size")
        total_blocks = disk_size // lbs
        if total_blocks < min_blocks:
            raise SystemExit(
                f"disk_size_bytes {disk_size} too small: partitions + "
                f"backup GPT need {min_blocks * lbs} bytes")
    last_usable = total_blocks - gpt_blocks - 2
    disk_guid = (uuid.UUID(args.disk_guid) if args.disk_guid
                 else deterministic_guid("disk", "user-lun"))
    entries = gpt_entries_blob(parts)

    with open(args.output, "xb") as f:
        f.truncate(total_blocks * lbs)  # sparse
        f.seek(0)
        f.write(protective_mbr(lbs, total_blocks))
        f.seek(lbs)
        f.write(gpt_header(lbs, 1, total_blocks - 1, first_usable,
                           last_usable, disk_guid, 2, entries))
        f.seek(2 * lbs)
        f.write(entries)
        for p in parts:
            if p["image_path"]:
                f.seek(p["first_lba"] * lbs)
                with open(p["image_path"], "rb") as img:
                    while True:
                        chunk = img.read(1 << 20)
                        if not chunk:
                            break
                        f.write(chunk)
        backup_entries_lba = total_blocks - 1 - gpt_blocks
        f.seek(backup_entries_lba * lbs)
        f.write(entries)
        f.seek((total_blocks - 1) * lbs)
        f.write(gpt_header(lbs, total_blocks - 1, 1, first_usable,
                           last_usable, disk_guid, backup_entries_lba,
                           entries))

    print(f"{args.output}: {total_blocks * lbs} bytes, "
          f"{total_blocks} x {lbs}-byte blocks, disk GUID {disk_guid}")
    for p in parts:
        src = p["image_path"] or "(zero placeholder)"
        print(f"  {p['name']:<16} LBA {p['first_lba']:>10}..{p['last_lba']:<10} "
              f"{p['size_bytes']:>12} B  {src}")


def verify(args):
    """Parse and CRC-check the GPT of an existing image."""
    lbs = args.logical_block_size or 4096
    with open(args.output, "rb") as f:
        size = os.fstat(f.fileno()).st_size
        f.seek(lbs)
        header = f.read(lbs)
        if header[:8] != b"EFI PART":
            # Maybe the other block size.
            other = 512 if lbs == 4096 else 4096
            f.seek(other)
            header = f.read(other)
            if header[:8] != b"EFI PART":
                raise SystemExit("no GPT header at LBA1 (512 or 4096)")
            lbs = other
        header_size, header_crc = struct.unpack_from("<II", header, 12)[0], \
            struct.unpack_from("<I", header, 16)[0]
        check = bytearray(header[:header_size])
        struct.pack_into("<I", check, 16, 0)
        if binascii.crc32(bytes(check)) & 0xFFFFFFFF != header_crc:
            raise SystemExit("primary GPT header CRC mismatch")
        my_lba, alt_lba, first_usable, last_usable = \
            struct.unpack_from("<QQQQ", header, 24)
        entries_lba, n_entries, entry_size, entries_crc = \
            struct.unpack_from("<QIII", header, 72)
        f.seek(entries_lba * lbs)
        entries = f.read(n_entries * entry_size)
        if binascii.crc32(entries) & 0xFFFFFFFF != entries_crc:
            raise SystemExit("primary GPT entries CRC mismatch")
        print(f"{args.output}: {size} bytes, lbs={lbs}, "
              f"disk GUID {uuid.UUID(bytes_le=header[56:72])}, "
              f"usable LBA {first_usable}..{last_usable}, alt header LBA {alt_lba}")
        for i in range(n_entries):
            e = entries[i * entry_size:(i + 1) * entry_size]
            if e[:16] == b"\x00" * 16:
                continue
            first, last, attrs = struct.unpack_from("<QQQ", e, 32)
            name = e[56:128].decode("utf-16-le").rstrip("\x00")
            print(f"  {name:<16} LBA {first:>10}..{last:<10} "
                  f"{(last - first + 1) * lbs:>12} B  "
                  f"type {uuid.UUID(bytes_le=e[:16])} "
                  f"unique {uuid.UUID(bytes_le=e[16:32])} attrs {attrs:#x}")
        # Backup header + entries.
        f.seek(alt_lba * lbs)
        backup = f.read(lbs)
        if backup[:8] != b"EFI PART":
            raise SystemExit("no backup GPT header")
        b_entries_lba, _, _, b_entries_crc = \
            struct.unpack_from("<QIII", backup, 72)
        f.seek(b_entries_lba * lbs)
        b_entries = f.read(n_entries * entry_size)
        if b_entries != entries or \
                binascii.crc32(b_entries) & 0xFFFFFFFF != b_entries_crc:
            raise SystemExit("backup GPT entries mismatch")
        print("GPT primary+backup CRCs OK")


def main():
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--manifest", help="JSON partition manifest")
    ap.add_argument("--images", default=".",
                    help="directory holding <name>.img files")
    ap.add_argument("-o", "--output", required=True, help="output image path")
    ap.add_argument("--logical-block-size", type=int, choices=(512, 4096),
                    help="override manifest logical block size")
    ap.add_argument("--disk-guid", help="override deterministic disk GUID")
    ap.add_argument("--allow-missing-images", action="store_true",
                    help="zero-fill partitions whose image file is absent")
    ap.add_argument("--verify", action="store_true",
                    help="verify an existing image's GPT instead of building")
    args = ap.parse_args()
    if args.verify:
        verify(args)
    else:
        if not args.manifest:
            ap.error("--manifest is required unless --verify")
        build(args)


if __name__ == "__main__":
    main()
