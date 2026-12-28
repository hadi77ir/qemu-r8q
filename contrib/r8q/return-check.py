#!/usr/bin/env python3
"""Container-return checks for r8q: enumeration verdict, OEM diff.

Stdlib only, offline.  Evidence only: a step is "seen" only when a
log line or the usb-peer JSON proves it; absence is "not_seen",
never proof it did not happen outside the supplied logs.

  return-check.py enum run238-usb.log [run238.log ...]
  return-check.py oem-diff S0=dir S1=dir [S2=dir ...] [--json]

enum exit: 0 enumeration complete, 2 incomplete/stalled.
oem-diff exit: 0 controls unchanged, 3 a control changed (invalid
diff: the snapshot pair cannot attribute state to the OEM step).
Each OEM snapshot is a directory of partition image files named
<partition>[.img|.bin] (searched recursively, shortest path wins).
"""
import argparse
import hashlib
import json
import os
import re
import sys

STEPS = ["boot_completed", "pullup", "device_descriptor",
         "set_address", "config_descriptor", "strings",
         "set_config"]

# Marker patterns per step, from usb-peer.py output and the
# driver/guest log shapes recorded in BOOTCHAIN-STATUS.md.
MARKERS = {
    "boot_completed": r"sys\.boot_completed=1|BOOT_COMPLETED|"
                      r"boot_completed (?:reached|t=|wall)",
    "pullup": r"dwc3_gadget_pullup is_on=1|pullup (?:BP|wall|is_on=1)|"
              r"run_stop is_on=1",
    "device_descriptor": r"device descriptor fetched|"
                         r"CONTROL_DATA TRB size0x12|\"device_desc\"",
    "set_address": r"SET_ADDRESS|setup out req=5\b",
    "config_descriptor": r"config descriptor|\"config_desc\"|"
                         r"\"config_value\"",
    "strings": r"\"(?:manufacturer|product|serial)\": \"",
    "set_config": r"SET_CONFIG|setup out req=9\b",
}
ERROR_RE = re.compile(
    r"(timed out waiting for SETUP phase|no pullup \(truthful absent\)|"
    r"short device descriptor \w*|no adb interface in config|"
    r"(?:setup|data|status) (?:in|out) req=\d+ status=\w+|"
    r"adb shell timeout|bridge closed|sysmon[^\n]*panic|"
    r"notif_timeout_handler|configfs[^\n]*-19)", re.I)


def _usb_peer_json(text):
    """Last JSON object carrying vid+interfaces (usb-peer output)."""
    found = None
    dec = json.JSONDecoder()
    for m in re.finditer(r"\{", text):
        try:
            obj, _ = dec.raw_decode(text[m.start():])
        except ValueError:
            continue
        if isinstance(obj, dict) and "vid" in obj and \
                "interfaces" in obj:
            found = obj
    return found


def check_enum(texts):
    """texts: {source_name: log_text} -> verdict dict."""
    joined = "\n".join(texts.values())
    info = _usb_peer_json(joined)
    # Error lines name the failed request; they must not count
    # as that step succeeding (run237 SET_ADDRESS stall).
    clean = "\n".join(line for line in joined.splitlines()
                      if not ERROR_RE.search(line)
                      and "IOError" not in line)
    seen = {}
    evidence = {}
    for step in STEPS:
        m = re.search(MARKERS[step], clean)
        seen[step] = bool(m)
        if m:
            line = clean[max(0, clean.rfind("\n", 0, m.start()) + 1):
                         clean.find("\n", m.start())]
            evidence[step] = line.strip()[:160]
    if info is not None:
        # usb-peer prints JSON only after SET_CONFIG succeeds;
        # strings were attempted, values may legitimately be null.
        for step in STEPS[1:]:
            if step != "strings":
                seen[step] = True
        seen["strings"] = any(info.get(k) for k in
                              ("manufacturer", "product", "serial")) or \
            any(i.get("string") for i in info["interfaces"])
    # A later proven step proves the earlier EP0 steps ran.
    order = STEPS[1:]
    for i, step in enumerate(order):
        if seen[step] and step != "strings":
            for earlier in order[:i]:
                if earlier != "strings":
                    seen[earlier] = True
    ifaces = info["interfaces"] if info else []
    def has_iface(pred):
        if not info:
            return None  # unknown without a parsed config
        return any(pred(i) for i in ifaces)
    adb = has_iface(lambda i: i.get("class") == 0xff and
                    i.get("subclass") == 0x42 and
                    i.get("protocol") == 1)
    mtp = has_iface(lambda i: (i.get("class") == 0x06 and
                               i.get("subclass") == 0x01) or
                    "mtp" in (i.get("string") or "").lower())
    if re.search(r"no adb interface in config", joined):
        adb = False
    cfg = re.search(r"sys\.usb\.config=([\w,]+)", joined)
    errors = [m.group(0)[:160] for m in ERROR_RE.finditer(joined)]
    complete = bool(info) and seen["set_config"]
    stall = None
    if not complete:
        stall = next((s for s in STEPS if not seen[s]), "unknown")
    return {
        "complete": complete,
        "steps": {s: ("seen" if seen[s] else "not_seen")
                  for s in STEPS},
        "stall_point": stall,
        "vid_pid": (f"{info['vid']}:{info['pid']}" if info else None),
        "manufacturer": info.get("manufacturer") if info else None,
        "product": info.get("product") if info else None,
        "serial": info.get("serial") if info else None,
        "interfaces": ifaces,
        "mtp_iface": mtp,
        "adb_iface": adb,
        "adb_shell_ran": "--- adb shell ---" in joined,
        "guest_usb_config": cfg.group(1) if cfg else None,
        "errors": errors,
        "evidence": evidence,
        "sources": sorted(texts),
    }


WATCH = ["frp", "persistent", "param", "steady", "sec_efs", "misc",
         "metadata", "persist", "vbmeta", "vbmeta_samsung", "rpmb",
         "efuse", "tz_store", "devinfo", "efs", "keystore",
         "uefivarstore", "secdata"]
CONTROLS = ["abl", "xbl", "tz", "hyp", "boot", "dtbo"]


def _hash_file(path):
    h = hashlib.sha256()
    size = 0
    with open(path, "rb") as fh:
        while True:
            chunk = fh.read(1 << 20)
            if not chunk:
                break
            h.update(chunk)
            size += len(chunk)
    return {"sha256": h.hexdigest(), "size": size, "path": path}


def snapshot_hashes(root):
    """{partition: {sha256,size,path}} for known names under root."""
    wanted = set(WATCH + CONTROLS)
    best = {}
    for dirpath, _dirs, files in os.walk(root):
        for name in files:
            stem = re.sub(r"\.(img|bin)$", "", name)
            if stem in wanted:
                path = os.path.join(dirpath, name)
                if stem not in best or len(path) < len(best[stem]):
                    best[stem] = path
    return {p: _hash_file(best[p]) for p in sorted(best)}


def byte_ranges(path_a, path_b, cap=64):
    """Coalesced [start,end) ranges that differ; None if sizes differ."""
    if os.path.getsize(path_a) != os.path.getsize(path_b):
        return None
    ranges = []
    start = None
    pos = 0
    with open(path_a, "rb") as fa, open(path_b, "rb") as fb:
        while True:
            ca, cb = fa.read(1 << 20), fb.read(1 << 20)
            if not ca:
                break
            for i, (x, y) in enumerate(zip(ca, cb)):
                if x != y and start is None:
                    start = pos + i
                elif x == y and start is not None:
                    ranges.append([start, pos + i])
                    start = None
                    if len(ranges) >= cap:
                        return ranges
            pos += len(ca)
    if start is not None:
        ranges.append([start, pos])
    return ranges


def diff_snapshots(snaps):
    """snaps: [(label, hashes), ...] -> verdict dict."""
    transitions = []
    invalid = []
    for (la, a), (lb, b) in zip(snaps, snaps[1:]):
        rows = {}
        for part in WATCH + CONTROLS:
            ha, hb = a.get(part), b.get(part)
            if ha is None and hb is None:
                state = "missing_both"
            elif ha is None:
                state = "appeared"
            elif hb is None:
                state = "disappeared"
            elif ha["sha256"] == hb["sha256"]:
                state = "same"
            else:
                state = "changed"
            rows[part] = {
                "class": "control" if part in CONTROLS else "watch",
                "state": state,
                "size_a": ha["size"] if ha else None,
                "size_b": hb["size"] if hb else None,
                "sha256_a": ha["sha256"][:16] if ha else None,
                "sha256_b": hb["sha256"][:16] if hb else None,
            }
            if state == "changed":
                rows[part]["byte_ranges"] = byte_ranges(
                    a[part]["path"], b[part]["path"])
            if part in CONTROLS and state in (
                    "changed", "appeared", "disappeared"):
                invalid.append(f"{la}->{lb}: control {part} {state}")
        transitions.append({
            "from": la, "to": lb, "rows": rows,
            "watch_changed": [p for p in WATCH
                              if rows[p]["state"] in
                              ("changed", "appeared", "disappeared")],
            "watch_missing": [p for p in WATCH
                              if rows[p]["state"] == "missing_both"],
        })
    return {"valid": not invalid, "invalid_reasons": invalid,
            "labels": [label for label, _ in snaps],
            "transitions": transitions}


def _print_oem(verdict):
    for tr in verdict["transitions"]:
        print(f"{tr['from']} -> {tr['to']}: "
              f"watch changed: {', '.join(tr['watch_changed']) or '-'}"
              f"; watch missing: "
              f"{', '.join(tr['watch_missing']) or '-'}")
        for part, row in tr["rows"].items():
            if row["state"] not in ("same", "missing_both"):
                print(f"  {row['class']:7} {part:12} "
                      f"{row['state']:13} "
                      f"{row['sha256_a']} -> {row['sha256_b']} "
                      f"({row['size_a']} -> {row['size_b']} B)")
    print("VALID" if verdict["valid"] else
          "INVALID: " + "; ".join(verdict["invalid_reasons"]))


def load_geometry(disk):
    """geometry.json beside disk.img, or disk is the json/img path."""
    if os.path.isdir(disk):
        img = os.path.join(disk, "disk.img")
        geo = os.path.join(disk, "geometry.json")
    elif disk.endswith(".json"):
        geo, img = disk, os.path.join(os.path.dirname(disk), "disk.img")
    else:
        img = disk
        geo = os.path.join(os.path.dirname(disk), "geometry.json")
    with open(geo) as fh:
        return img, json.load(fh)


def partition_extent(geo, name):
    """(byte_offset, byte_size) of partition in whole-UFS disk."""
    luns = {l["lun"]: l["offset_bytes"] for l in geo["luns"]}
    hits = [p for p in geo["partitions"] if p["name"] == name]
    if not hits:
        raise KeyError(f"partition {name!r} not in geometry")
    p = hits[0]
    return luns[p["lun"]] + p["start"] * 4096, p["blocks"] * 4096


def oem_extract(disk, outdir, names=None):
    """Extract watch+control partitions from whole-UFS disk copy."""
    img, geo = load_geometry(disk)
    os.makedirs(outdir, exist_ok=True)
    done = {}
    with open(img, "rb") as fh:
        for name in names or (WATCH + CONTROLS):
            try:
                off, size = partition_extent(geo, name)
            except KeyError:
                continue
            fh.seek(off)
            data = fh.read(size)
            path = os.path.join(outdir, name + ".img")
            with open(path, "wb") as out:
                out.write(data)
            done[name] = {"size": len(data),
                          "sha256": hashlib.sha256(data).hexdigest()}
    with open(os.path.join(outdir, "snapshot.json"), "w") as fh:
        json.dump({"source": img, "partitions": done}, fh, indent=1)
    return done


def oem_transplant(snapshot, disk, partition, byte_range=None):
    """Write one snapshot partition (or range) into a disk COPY.

    Refuses pristine-named targets. Returns before/after sha256 of
    the written extent; caller boots the copy to test acceptance.
    """
    if "pristine" in os.path.basename(os.path.normpath(disk)):
        raise ValueError("refusing to transplant into pristine disk")
    img, geo = load_geometry(disk)
    off, size = partition_extent(geo, partition)
    src = None
    for cand in (partition + ".img", partition + ".bin", partition):
        path = os.path.join(snapshot, cand)
        if os.path.isfile(path):
            src = path
            break
    if src is None:
        raise FileNotFoundError(f"{partition} not in {snapshot}")
    with open(src, "rb") as fh:
        data = fh.read()
    start, length = 0, size
    if byte_range:
        start, length = byte_range
        data = data[start:start + length]
    if len(data) != length:
        raise ValueError(f"{src}: {len(data)} bytes, want {length}")
    with open(img, "r+b") as fh:
        fh.seek(off + start)
        before = hashlib.sha256(fh.read(length)).hexdigest()
        fh.seek(off + start)
        fh.write(data)
        fh.flush()
        os.fsync(fh.fileno())
        fh.seek(off + start)
        after = hashlib.sha256(fh.read(length)).hexdigest()
    return {"partition": partition, "offset": off + start,
            "length": length, "before": before, "after": after,
            "src_sha256": hashlib.sha256(data).hexdigest()}


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__)
    sub = ap.add_subparsers(dest="cmd", required=True)
    pe = sub.add_parser("enum", help="enumeration verdict from logs")
    pe.add_argument("logs", nargs="+")
    po = sub.add_parser("oem-diff", help="OEM S0-S5 snapshot diff")
    po.add_argument("snapshots", nargs="+", metavar="LABEL=DIR")
    po.add_argument("--json", action="store_true")
    px = sub.add_parser("oem-extract",
                        help="extract OEM snapshot from UFS disk")
    px.add_argument("disk")
    px.add_argument("outdir")
    pt = sub.add_parser("oem-transplant",
                        help="transplant one partition into disk copy")
    pt.add_argument("snapshot")
    pt.add_argument("disk")
    pt.add_argument("partition")
    pt.add_argument("--range", dest="byte_range", metavar="OFF:LEN")
    args = ap.parse_args(argv)
    if args.cmd == "enum":
        texts = {}
        for path in args.logs:
            with open(path, errors="replace") as fh:
                texts[path] = fh.read()
        verdict = check_enum(texts)
        print(json.dumps(verdict, indent=1))
        return 0 if verdict["complete"] else 2
    if args.cmd == "oem-extract":
        print(json.dumps(oem_extract(args.disk, args.outdir),
                         indent=1))
        return 0
    if args.cmd == "oem-transplant":
        rng = None
        if args.byte_range:
            a, _, b = args.byte_range.partition(":")
            rng = (int(a, 0), int(b, 0))
        print(json.dumps(oem_transplant(args.snapshot, args.disk,
                                        args.partition, rng),
                         indent=1))
        return 0
    snaps = []
    for spec in args.snapshots:
        label, sep, root = spec.partition("=")
        if not sep or not os.path.isdir(root):
            ap.error(f"snapshot must be LABEL=DIR, got {spec!r}")
        snaps.append((label, snapshot_hashes(root)))
    if len(snaps) < 2:
        ap.error("oem-diff needs at least two snapshots")
    verdict = diff_snapshots(snaps)
    if args.json:
        print(json.dumps(verdict, indent=1))
    else:
        _print_oem(verdict)
    return 0 if verdict["valid"] else 3


if __name__ == "__main__":
    sys.exit(main())
