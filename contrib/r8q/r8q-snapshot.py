#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""
r8q vmstate snapshot runner: skip the stock ABL wall.

The stock chain (PBL stub -> XBL -> TZ/HYP -> ABL/EDK2 ->
LinuxLoader) takes ~900-1400 s wall under -icount before the
vendor kernel runs.  Every kernel-side iteration paying that is
waste; this runner captures a QEMU migration stream (vmstate) at
kernel entry and resumes from it in seconds.

  capture  boot the stock chain, hardware-breakpoint the kernel
           entry PC (0x80008000, verified stage 61),
           stop, and migrate to a gzip file via QMP.
  resume   launch the identical machine with -incoming from the
           snapshot, then sample PC and parse the sec-debug printk
           ring (console=null; the ring at 0x9f000000/0x9f200000
           is the only kernel log surface) until --cap seconds,
           an init marker, or a panic.
  verify   quick round-trip at reset state (-S): migrate out and
           back in, proving no device blocks migration.  Seconds,
           no boot.  Run this after touching device vmstate.
  check    preflight a resume configuration without launching
           the guest or touching any disk: ingredients, snapshot
           gzip/hash, UFS geometry slices, path shapes the
           command line cannot carry, and the quirks spec
           resolved by the actual qemu binary (-S, quit).
           Run before a persistent-disk resume (HOST-BRINGUP
           section 9) so a typo fails here, not at vmstate load
           with the disk already open.

Honest limits, by construction:
  * Custom r8q ack/regfile models carry vmstate since stage 63
    (regs/sparse + SPMI APID map/PMIC/PBS globals: the kernel
    reads the APID map once at probe, spmi-pmic-arb.c, so a
    preset resume is SPMI-broken by construction).  A snapshot
    captured before a vmstate change does not load on the new
    binary; recapture.
  * icount shift: capture 10, resume 4 (the defaults;
    stage 104: slowhost32/shift4 composed boot_completed
    t=187.3 at ~1444 s wall sample, host load ~1).
    Shift=10 resume never flushes sec_log in 1115 s wall
    (stage 64); shift=8 flushes within the first sample.
    Shift=8 capture instead crawls: SBL1 timer delay loops
    take 4x the instructions, PC pinned at 0x1482d1b0 for
    >900 s wall (stage 65, clean tree too -- not a model
    regression).  Guest time races ~28x wall even at
    shift=8, and the TSENS dump floods 98% of the sec_log ring,
    so resume polls every 5 s and accumulates non-noise lines
    to scratch/snap-resume.mean.txt before they are overwritten.
  * UFS vmstate refuses in-flight requests (pre_save), so capture
    only succeeds quiescent -- kernel entry is.
  * LUN drives use snapshot=on overlays: guest writes before
    capture do not survive resume.  The boot chain only reads;
    do not capture after a writing phase (e.g. Odin flash) and
    expect the writes back.
  * The snapshot contains stock firmware/kernel RAM.  It is a
    local ingredient, never committed or distributed.
"""

import argparse
import hashlib
import shlex
import collections
import json
import os
import re
import socket
import struct
import subprocess
import threading
import sys
import time

# Candidate entry PCs: boot.img kernel_addr 0x8000 and arm64
# text_offset 0x80000 over DRAM base, plus 2 MiB-aligned variants.
# A single guessed address missed on the first capture run
# (2044 s, no hit, AST_POWERON long past), so capture also samples
# PC and snapshots at the first kernel-VA sample -- early kernel
# init either way, ABL skipped either way.
KERNEL_ENTRY_CANDIDATES = [0x80008000, 0x80080000, 0x80208000,
                           0x80280000]
# Init-boundary hardware breakpoints (stage 69): VAs from
# kallsyms in the stock boot.img kernel (4.19.113, base
# ffffff8008080000 guessed by kallsyms-finder; kernel_init
# cross-checked against stage-56 delay-loop PC range).
# Log ring saturates under TSENS spam (stage 68), so pin
# the boundary by breakpoint + comms, not printk.
INIT_BREAKPOINTS = {
    0xffffff8009cb79b4: "kernel_init",
    0xffffff800aa01404: "kernel_init_freeable",
    0xffffff80080a9294: "free_initmem",
    0xffffff80082e776c: "do_execve",
    0x80040f98: "hyp_deadloop",
}
EXTRA_BREAKPOINTS = {}
LINE = re.compile(
    rb"<\d+>\[\s*(\d+\.\d+)\]\s*\[\d+:\s*([^:\]]+):\s+(\d+)\]\s*(.*)")
NOISE = re.compile(
    r"tsens|ctrl:|cntrl:|ctl:|bus-id|pet_watchdog|"
    r"Start of .*dump|TM dump|thermal_sys|virt zone|"
    r"energy_model", re.I)
MARK = re.compile(
    r"Freeing unused|Run /init|first stage init|Starting init|"
    r"VFS: Mounted|EXT4-fs|f2fs|erofs|dm-|verity|logd|zygote|"
    r"servicemanager|hwservicemanager|vold|adbd|surfaceflinger|"
    r"boot.*completed|late-init|early-init|Kernel panic|"
    r"Internal error|Unable to handle|Causing a watchdog bite|"
    r"ufshcd|PMIC arbiter|pmic_arb|spmi", re.I)


def parse_screendump_at(spec):
    """R8Q_SCREENDUMP_AT: wall seconds (comma list) at which
    resume captures QMP screendump PNGs into scratch, plus a
    final dump at end of run. Empty spec disables."""
    return sorted(float(x) for x in (spec or "").split(",")
                  if x.strip())


def screendump(qmp, scratch, label):
    """Capture console framebuffer evidence. The r8q console
    scans out only the splash FB (0x9c000000); MDSS/SDE is a
    logging stub, so a dump proves splash state, never an
    Android UI surface. Returns path or None on QMP error."""
    path = os.path.join(scratch, f"screendump-{label}.png")
    try:
        r = qmp.cmd("screendump", {"filename": path,
                                   "format": "png"})
        if "error" in r:
            # Container build has no libpng (run285 t30/t90:
            # GenericError). PPM needs no library.
            path = os.path.join(scratch,
                                f"screendump-{label}.ppm")
            r = qmp.cmd("screendump", {"filename": path})
    except Exception as e:
        print(f"screendump {label} failed: {e!r}", flush=True)
        return None
    size = os.path.getsize(path) if os.path.exists(path) else -1
    print(f"screendump {label}: {path} size={size} {r}",
          flush=True)
    return path


class Qmp:
    def __init__(self, path):
        self.sock = socket.socket(socket.AF_UNIX)
        self.sock.connect(path)
        self.f = self.sock.makefile("rw")
        self.f.readline()
        self.cmd("qmp_capabilities")

    def cmd(self, execute, arguments=None):
        obj = {"execute": execute}
        if arguments:
            obj["arguments"] = arguments
        self.f.write(json.dumps(obj) + "\n")
        self.f.flush()
        while True:
            line = self.f.readline()
            if not line:
                raise EOFError("qmp eof")
            d = json.loads(line)
            if "return" in d or "error" in d:
                return d


class Gdb:
    def __init__(self, port):
        self.sock = socket.create_connection(("127.0.0.1", port))
        self.buf = b""

    def recv_pkt(self, timeout=None):
        self.sock.settimeout(timeout)
        while True:
            i = self.buf.find(b"$")
            if i >= 0:
                j = self.buf.find(b"#", i)
                if j >= 0 and len(self.buf) >= j + 3:
                    pkt = self.buf[i + 1:j]
                    self.buf = self.buf[j + 3:]
                    self.sock.sendall(b"+")
                    return pkt.decode(errors="replace")
            d = self.sock.recv(262144)
            if not d:
                raise EOFError("gdb eof")
            self.buf += d

    def send(self, pkt):
        self.sock.sendall(
            f"${pkt}#{sum(pkt.encode()) % 256:02x}".encode())
        return self.recv_pkt()

    def regs(self):
        r = self.send("g")
        return [int.from_bytes(bytes.fromhex(r[n * 16:(n + 1) * 16]),
                               "little") for n in range(33)]

    def cont(self):
        self.sock.sendall(b"$c#63")

    def interrupt(self):
        self.sock.sendall(b"\x03")
        return self.recv_pkt()


def launch(args, tag, extra, paused=True, gdb=True):
    qmp_path = os.path.join(args.scratch, f"{tag}.qmp.sock")
    try:
        os.unlink(qmp_path)
    except FileNotFoundError:
        pass
    panel = ""
    if getattr(args, "panel", None):
        panel += f",panel={args.panel}"
    if getattr(args, "touch", None):
        panel += f",touch={args.touch}"
    if getattr(args, "lcd_id", None):
        panel += f",lcd-id={args.lcd_id}"
    cmd = [args.qemu,
           "-machine",
           "r8q,stock-boot=on,stock-entry=0x1469b000,"
           f"strict-validation={getattr(args, 'strict_validation', 'warn')},"
           f"quirks={getattr(args, 'quirks', 'stock-hyj1')}"
           f"{panel}",
           "-smp", str(getattr(args, "smp", 1)), "-m", "8G",
           ] + (["-accel", args.accel]
                if getattr(args, "accel", None) else []) + \
          ([] if getattr(args, "no_icount", False)
                else ["-icount",
                      f"shift={args.icount_shift},"
                      f"sleep={getattr(args, 'icount_sleep', 'off')}"]) + [
           "-kernel", os.path.join(args.ingredients, "bl/xbl.elf"),
           "-display", "none", "-serial", "none", "-monitor", "none",
           "-qmp", f"unix:{qmp_path},server,nowait",
           ] + ([f"-gdb", f"tcp:127.0.0.1:{args.gdb_port}"]
                if gdb else []) + \
          (["-S"] if paused else []) + \
          shlex.split(os.environ.get("R8Q_QEMU_EXTRA", "")) + extra
    if getattr(args, "ufs_disk", None):
        # Whole-UFS-disk container (stage 80,
        # make-stock-ufs-disk.py): one sparse disk.img,
        # LUNs are raw blockdev slices at geometry.json
        # offsets.  Snapshot mode (default) puts a qcow2
        # qcow2 overlays over each slice in scratch
        # (guest writes discarded, container untouched);
        # persistent mode writes the container itself
        # (Odin/installer work).  Drive ids stay lun0..3.
        # Resume compat: a kernel-entry snapshot captured
        # on the old LUN set resumes on slices (ABL had
        # only read; kernel probes geometry fresh), but
        # recapture on the disk for exactness before
        # trusting capacity-sensitive paths.
        geo = json.load(open(os.path.join(
            args.ufs_disk, "geometry.json")))
        disk = os.path.join(args.ufs_disk, "disk.img")
        # Per-LUN stack, each opening the container
        # separately: slices sharing one parent node
        # conflict on write permission in the block
        # layer.  Snapshot: file(ro) -> raw slice ->
        # qcow2 overlay (scratch, discarded).
        # Persistent: file(rw) -> raw slice.
        for lun in geo["luns"]:
            i = lun["lun"]
            if args.ufs_mode == "snapshot":
                overlay = os.path.join(
                    args.scratch, f"ufs-overlay-lun{i}.qcow2")
                if os.path.exists(overlay):
                    os.unlink(overlay)
                qemu_img = os.path.join(
                    os.path.dirname(args.qemu), "qemu-img")
                subprocess.run(
                    [qemu_img, "create", "-q", "-f", "qcow2",
                     overlay, str(lun["size_bytes"])],
                    check=True)
                cmd += [
                    "-blockdev",
                    f"driver=file,filename={disk},"
                    f"node-name=ufsfile{i},read-only=on",
                    "-blockdev",
                    f"driver=raw,file=ufsfile{i},"
                    f"offset={lun['offset_bytes']},"
                    f"size={lun['size_bytes']},"
                    f"node-name=lun{i}back,read-only=on",
                    "-blockdev",
                    f"driver=file,filename={overlay},"
                    f"node-name=lun{i}ovfile",
                    "-blockdev",
                    f"driver=qcow2,file=lun{i}ovfile,"
                    f"backing=lun{i}back,node-name=lun{i}"]
            else:
                # Each slice opens the container separately
                # (see snapshot mode); without locking=off the
                # second rw open fails the image write lock
                # and cont is refused (stage 85 persistent
                # boot sat at kernel entry).  Slices are
                # disjoint and one guest owns the disk.
                cmd += [
                    "-blockdev",
                    f"driver=file,filename={disk},"
                    f"node-name=ufsfile{i},locking=off",
                    "-blockdev",
                    f"driver=raw,file=ufsfile{i},"
                    f"offset={lun['offset_bytes']},"
                    f"size={lun['size_bytes']},"
                    f"node-name=lun{i}"]
            cmd += ["-device",
                    f"ufs-lu,bus=ufs0,drive=lun{i},lun={i}"]
    else:
        for i in range(4):
            cmd += ["-drive",
                    f"file={args.ingredients}/luns-samsung/lun{i}.img,"
                    f"format=raw,snapshot=on,if=none,id=lun{i}",
                    "-device",
                    f"ufs-lu,bus=ufs0,drive=lun{i},lun={i}"]
    log = open(os.path.join(args.scratch, f"{tag}.qemu.log"), "wb")
    proc = subprocess.Popen(cmd, stdout=log, stderr=log)
    time.sleep(2)
    if proc.poll() is not None:
        raise RuntimeError(f"qemu exited early rc={proc.returncode}, "
                           f"see {tag}.qemu.log")
    return proc, Qmp(qmp_path)


def migrate_out(qmp, path):
    uri = f"exec:gzip -1 > {path}"
    r = qmp.cmd("migrate", {"uri": uri})
    if "error" in r:
        raise RuntimeError(f"migrate refused: {r['error']}")
    while True:
        st = qmp.cmd("query-migrate")["return"]
        if st["status"] == "completed":
            return st
        if st["status"] in ("failed", "cancelled"):
            raise RuntimeError(f"migrate {st['status']}: {st}")
        time.sleep(1)


def _check_path_shape(errors, label, path, space_ok=False):
    # launch() embeds paths unquoted in -machine/-drive/
    # -blockdev values (comma-separated) and in the
    # exec:gzip -dc incoming URI (space-separated); such a
    # path cannot be carried and must fail here, not as a
    # qemu option-parse error after other state is opened.
    if "," in path:
        errors.append(f"{label} path contains ',': {path}")
    if not space_ok and any(c.isspace() for c in path):
        errors.append(f"{label} path contains whitespace: {path}")


def check_resume(args):
    """Validate a resume configuration; return (errors, notes).

    No guest launch, no writes.  The one process run is the
    qemu binary itself at -S to resolve the quirks spec
    against its real table (the resolved set is vmstate-
    pinned, so a spec this binary rejects can never resume).
    """
    errors, notes = [], []

    def need_file(label, path):
        if not os.path.isfile(path):
            errors.append(f"{label} missing: {path}")
            return False
        if os.path.getsize(path) == 0:
            errors.append(f"{label} empty: {path}")
            return False
        return True

    if not (os.path.isfile(args.qemu)
            and os.access(args.qemu, os.X_OK)):
        errors.append(f"qemu not executable: {args.qemu}")
    _check_path_shape(errors, "qemu", args.qemu, space_ok=True)
    _check_path_shape(errors, "ingredients", args.ingredients)
    _check_path_shape(errors, "snapshot", args.snapshot)
    _check_path_shape(errors, "scratch", args.scratch)
    # AF_UNIX sun_path is 108 bytes; launch() appends
    # /snap-resume.qmp.sock under scratch.
    sock = os.path.join(args.scratch, "snap-resume.qmp.sock")
    if len(sock) >= 108:
        errors.append(f"qmp socket path too long ({len(sock)}): "
                      f"{sock}")
    parent = args.scratch
    while parent and not os.path.isdir(parent):
        parent = os.path.dirname(parent)
    if not parent or not os.access(parent, os.W_OK):
        errors.append(f"scratch not creatable/writable: "
                      f"{args.scratch}")

    need_file("xbl.elf",
              os.path.join(args.ingredients, "bl/xbl.elf"))
    if need_file("snapshot", args.snapshot):
        with open(args.snapshot, "rb") as fh:
            if fh.read(2) != b"\x1f\x8b":
                errors.append(f"snapshot not gzip: {args.snapshot}")
        if getattr(args, "snapshot_sha256", None):
            h = hashlib.sha256()
            with open(args.snapshot, "rb") as fh:
                for chunk in iter(lambda: fh.read(1 << 20), b""):
                    h.update(chunk)
            if h.hexdigest() != args.snapshot_sha256.lower():
                errors.append(
                    f"snapshot sha256 {h.hexdigest()} != "
                    f"--snapshot-sha256 {args.snapshot_sha256}")
            else:
                notes.append("snapshot sha256 matches pin")

    if args.ufs_disk:
        _check_path_shape(errors, "ufs-disk", args.ufs_disk)
        geo_errors = len(errors)
        disk = os.path.join(args.ufs_disk, "disk.img")
        geo_path = os.path.join(args.ufs_disk, "geometry.json")
        if need_file("geometry.json", geo_path) \
                and need_file("disk.img", disk):
            try:
                with open(geo_path) as fh:
                    luns = json.load(fh)["luns"]
            except (ValueError, KeyError, TypeError) as e:
                errors.append(f"geometry.json unusable: {e!r}")
                luns = []
            disk_size = os.path.getsize(disk)
            spans = []
            seen = set()
            for lun in luns:
                try:
                    i = int(lun["lun"])
                    off = int(lun["offset_bytes"])
                    size = int(lun["size_bytes"])
                except (KeyError, TypeError, ValueError) as e:
                    errors.append(f"geometry lun entry bad: {e!r}")
                    continue
                if i in seen:
                    errors.append(f"geometry lun {i} duplicated")
                seen.add(i)
                if off < 0 or size <= 0 or off + size > disk_size:
                    errors.append(
                        f"lun{i} slice [{off}, {off + size}) "
                        f"outside disk.img ({disk_size} bytes)")
                spans.append((off, off + size, i))
            spans.sort()
            for (_, end, i), (nxt, _, j) in zip(spans, spans[1:]):
                if nxt < end:
                    errors.append(f"lun{i}/lun{j} slices overlap")
            if luns and len(errors) == geo_errors:
                notes.append(f"ufs geometry: {len(luns)} LUN "
                             f"slices inside disk.img")
        if args.ufs_mode == "snapshot":
            qemu_img = os.path.join(os.path.dirname(args.qemu),
                                    "qemu-img")
            if not (os.path.isfile(qemu_img)
                    and os.access(qemu_img, os.X_OK)):
                errors.append(f"qemu-img not executable: "
                              f"{qemu_img} (snapshot overlays)")
        else:
            notes.append("persistent disk: one writer only; "
                         "keep a pristine copy (HOST-BRINGUP 9)")
    else:
        for i in range(4):
            need_file(f"lun{i}.img", os.path.join(
                args.ingredients, f"luns-samsung/lun{i}.img"))

    if args.smp < 1:
        errors.append(f"--smp {args.smp} < 1")
    if args.cap <= 0 or args.poll < 1 or args.poll >= args.cap:
        errors.append(f"--cap {args.cap}/--poll {args.poll}: "
                      f"need 1 <= poll < cap")
    if args.after_init < 0:
        errors.append(f"--after-init {args.after_init} < 0")
    if args.icount_shift is not None and args.icount_shift < 0:
        errors.append(f"--icount-shift {args.icount_shift} < 0")
    if not 1 <= args.gdb_port <= 65535:
        errors.append(f"--gdb-port {args.gdb_port} out of range")
    if args.accel and "thread=multi" in args.accel \
            and not args.no_icount:
        notes.append("accel thread=multi with icount: measured "
                     "non-lever (stage 86); MTTCG needs "
                     "--no-icount")

    spec = getattr(args, "quirks", "stock-hyj1")
    if not spec or any(c in spec for c in ",;") \
            or any(c.isspace() for c in spec):
        errors.append(f"quirks spec cannot ride -machine: "
                      f"{spec!r} (use preset/+id/-id joined "
                      f"by '/')")
    elif os.path.isfile(args.qemu) \
            and os.access(args.qemu, os.X_OK):
        try:
            r = subprocess.run(
                [args.qemu, "-machine", f"r8q,quirks={spec}",
                 "-display", "none", "-serial", "none",
                 "-monitor", "none", "-S",
                 "-qmp", "stdio"],
                input='{"execute":"qmp_capabilities"}\n'
                      '{"execute":"quit"}\n',
                capture_output=True, text=True, timeout=30)
        except (OSError, subprocess.TimeoutExpired) as e:
            errors.append(f"quirks probe failed to run: {e!r}")
        else:
            m = re.findall(r"spec '[^']*' resolved to \{([^}]*)\}",
                           r.stderr)
            if r.returncode != 0 or not m:
                tail = r.stderr.strip().splitlines()[-1:] or [""]
                errors.append(f"quirks spec {spec!r} rejected "
                              f"by qemu: {tail[0]}")
            else:
                notes.append(f"quirks {spec!r} resolves to "
                             f"{{{m[-1]}}}; must match the "
                             f"snapshot's capture set exactly")
    return errors, notes


def cmd_check(args):
    errors, notes = check_resume(args)
    for n in notes:
        print(f"check: ok: {n}")
    for e in errors:
        print(f"check: ERROR: {e}")
    if errors:
        raise SystemExit(f"check FAIL: {len(errors)} error(s); "
                         f"resume not attempted, nothing touched")
    print("check PASS: resume configuration is launchable; "
          "guest not started, no disk touched")


def cmd_verify(args):
    # Verify writes a reset-state snapshot; never let it
    # clobber an existing capture (stage 63: it did, when
    # only the default name was guarded -- a named capture
    # such as kernel-entry-smp4-slowhost89.vmstate.gz was
    # still exposed).  Existing file outside scratch:
    # redirect; inside scratch it is verify's own output.
    snap_dir = os.path.abspath(os.path.dirname(args.snapshot)
                               or ".")
    if os.path.exists(args.snapshot) and os.path.commonpath(
            [snap_dir, os.path.abspath(args.scratch)]) \
            != os.path.abspath(args.scratch):
        args.snapshot = os.path.join(args.scratch,
                                     "snap-verify.vmstate.gz")
        print(f"verify snapshot redirected to {args.snapshot}")
    proc, qmp = launch(args, "snap-verify-src", [])
    try:
        st = migrate_out(qmp, args.snapshot)
        print(f"migrate-out completed: {st.get('ram', {})}")
    finally:
        qmp.cmd("quit")
        proc.wait(timeout=10)
    print(f"snapshot {args.snapshot} "
          f"{os.path.getsize(args.snapshot)} bytes")
    proc, qmp = launch(args, "snap-verify-dst",
                       ["-incoming", f"exec:gzip -dc {args.snapshot}"],
                       paused=False, gdb=False)
    try:
        for _ in range(60):
            st = qmp.cmd("query-status")["return"]
            if st["status"] != "inmigrate":
                break
            time.sleep(1)
        print(f"resume status: {st}")
        if st["status"] == "inmigrate":
            raise RuntimeError("incoming migration did not finish")
    finally:
        qmp.cmd("quit")
        proc.wait(timeout=10)
    print("verify PASS: no device blocks migration, "
          "round-trip at reset state")


def dump_boot_log(args, tag, qmp):
    """Cap-time ABL/TZ log tail: progress marker for capture
    bisects, where PC samples alone cannot tell slow from
    stuck.  Same regions parse_seclog reads on resume."""
    try:
        qmp.cmd("stop")
        for name, val, size in (("seclog", 0x9F200000, 0x200000),
                                ("secdbg", 0x9F000000, 0x1FF000)):
            path = os.path.join(args.scratch, f"{tag}.{name}.bin")
            qmp.cmd("pmemsave", {"val": val, "size": size,
                                 "filename": path})
            data = open(path, "rb").read()
            strs = re.findall(rb"[ -~]{8,}", data)
            print(f"boot-log {name}: {len(strs)} strings, tail:",
                  flush=True)
            for s in strs[-40:]:
                print("  " + s.decode(errors="replace")[:160],
                      flush=True)
    except Exception as e:
        print(f"boot-log dump failed: {e}", flush=True)


def dump_dtbo_strings(args, qmp):
    """ABL seclog/secdbg strings naming dtbo/overlay/FDT at
    kernel entry: settles dtbo-apply without adb.  Guest is
    stopped; same regions dump_boot_log reads."""
    try:
        for name, val, size in (("seclog", 0x9F200000, 0x200000),
                                ("secdbg", 0x9F000000, 0x1FF000)):
            path = os.path.join(args.scratch,
                                f"snap-capture.{name}.bin")
            qmp.cmd("pmemsave", {"val": val, "size": size,
                                 "filename": path})
            data = open(path, "rb").read()
            hits = [x.decode(errors="replace")[:200]
                    for x in re.findall(rb"[ -~]{8,}", data)
                    if re.search(rb"dtbo|overlay|fdt|device.?tree",
                                 x, re.I)]
            print(f"dtbo-strings {name}: {len(hits)} hits",
                  flush=True)
            for h in hits:
                print("  " + h, flush=True)
    except Exception as e:
        print(f"dtbo-strings dump failed: {e}", flush=True)


def cmd_capture(args):
    t0 = time.time()
    proc, qmp = launch(args, "snap-capture", [])
    gdb = Gdb(args.gdb_port)
    try:
        print(gdb.send("qSupported:multiprocess+"), flush=True)
        # Hardware breakpoints: survive ABL loading the kernel
        # over the entry address, unlike software breakpoints.
        for addr in KERNEL_ENTRY_CANDIDATES:
            r = gdb.send(f"Z1,{addr:x},4")
            print(f"hw breakpoint at {addr:#x}: {r}", flush=True)
        regs = None
        while True:
            if time.time() - t0 > args.cap:
                dump_boot_log(args, "snap-capture", qmp)
                raise RuntimeError("capture cap reached before "
                                   "kernel entry")
            gdb.cont()
            try:
                stop = gdb.recv_pkt(timeout=30)
                regs = gdb.regs()
                print(f"[{time.time()-t0:.0f}s] stop {stop} "
                      f"pc={regs[32]:#x} x0={regs[0]:#x}",
                      flush=True)
                break
            except (TimeoutError, socket.timeout):
                pass
            gdb.interrupt()
            regs = gdb.regs()
            print(f"[{time.time()-t0:.0f}s] sample "
                  f"pc={regs[32]:#x}", flush=True)
            if regs[32] >> 32 == 0xFFFFFF80:
                print("kernel VA reached; snapshotting early "
                      "kernel init", flush=True)
                break
        print("stop:", qmp.cmd("stop"), flush=True)
        dump_dtbo_strings(args, qmp)
        st = migrate_out(qmp, args.snapshot)
        print(f"migrate completed ram={st.get('ram', {})}",
              flush=True)
    finally:
        try:
            qmp.cmd("quit")
        except Exception:
            pass
        try:
            proc.wait(timeout=10)
        except subprocess.TimeoutExpired:
            proc.kill()
            proc.wait(timeout=10)
    print(f"snapshot {args.snapshot} "
          f"{os.path.getsize(args.snapshot)} bytes "
          f"captured in {time.time()-t0:.0f}s wall")


def parse_seclog(args, tag, qmp, seen, comms):
    seclog = os.path.join(args.scratch, f"{tag}.seclog.bin")
    secdbg = os.path.join(args.scratch, f"{tag}.secdbg.bin")
    qmp.cmd("pmemsave", {"val": 0x9F200000, "size": 0x200000,
                         "filename": seclog})
    qmp.cmd("pmemsave", {"val": 0x9F000000, "size": 0x1FF000,
                         "filename": secdbg})
    data = open(seclog, "rb").read() + open(secdbg, "rb").read()
    lines = []
    for m in LINE.finditer(data):
        comm = m.group(2).decode(errors="replace").strip()
        if len(comm) > 24:
            continue
        lines.append((float(m.group(1)), comm, int(m.group(3)),
                      m.group(4).decode(errors="replace").strip()))
    new = []
    for x in sorted(lines):
        comms[(x[1], x[2])] += 1
        key = (round(x[0], 3), x[1], x[2], x[3][:160])
        if key not in seen:
            seen.add(key)
            new.append(x)
    return lines, new


# Stage 73 stale-snapshot compat: the kernel-entry snapshot was
# captured before per-instance SMMU IDR1 (stage 72), so HYP in
# guest RAM recorded the HLOS CB aperture at
# base+(2<<0)<<12 (apps 0x15002000, GPU 0x03da2000) while the
# kernel now reads NUMPAGENDXB 6/2 and writes CBs at
# 0x15080000/0x03da4000 -- stage-2 fault into HYP deadloop.
# Cold recapture is blocked on SBL1 crawl (stage 72), so resume
# may patch the aperture descriptors HYP left in its own RAM:
# entries {ipa, pa, 6, 0xf, size} in the HYP carveout.  This
# rewrites guest RAM, not guest code, and only the two aperture
# bases; it is a labelled snapshot-compat shim, never a cold
# boot path.  Recapture retires it.
STALE_APERTURES = {0x15002000: (0x15080000, 96),
                   0x03da2000: (0x03da4000, 8)}


def patch_stale_smmu_aperture(args, qmp, gdb):
    fn = os.path.join(args.scratch, "hyp-carveout.bin")
    qmp.cmd("pmemsave", {"val": 0x80000000, "size": 0x1000000,
                         "filename": fn})
    data = open(fn, "rb").read()
    os.unlink(fn)
    patched = 0
    for off in range(0, len(data) - 40, 8):
        ipa, pa, a, b, size = struct.unpack_from("<QQQQQ", data, off)
        if ipa in STALE_APERTURES and pa == ipa and a == 6 \
                and b == 0xf and 0 < size <= 0x100000:
            new, numcb = STALE_APERTURES[ipa]
            addr = 0x80000000 + off
            # Base and size: kernel allocates up to numcb CBs
            # at the new base; the stale entry trapped only
            # the first two pages at the old base.
            payload = struct.pack(
                "<QQQQQ", new, new, a, b, numcb << 12).hex()
            r = gdb.send(f"M{addr:x},28:{payload}")
            back = gdb.send(f"m{addr:x},28")
            if r != "OK" or back != payload:
                raise RuntimeError(
                    f"aperture patch at {addr:#x}: {r} {back}")
            print(f"patched stale SMMU aperture descriptor "
                  f"at {addr:#x}: {ipa:#x} -> {new:#x} "
                  f"size={size:#x} -> {numcb << 12:#x}",
                  flush=True)
            patched += 1
    # The HYP stage-2 table in guest RAM maps the whole SMMU
    # window with S2AP=none (trap-and-emulate); CB pages at
    # the new base must be reachable.  Locate the table by
    # its leaf for the new CB base (attrs 0x403, upper bits
    # 0x6000..) and set S2AP=RW (bits 7:6) on the CB range.
    # Scan is bounded to where ABL/HYP tables live.
    for new, numcb in STALE_APERTURES.values():
        want = 0x0060000000000000 | new | 0x403
        found = None
        for base in range(0x90000000, 0xB0000000, 0x1000000):
            qmp.cmd("pmemsave", {"val": base, "size": 0x1000000,
                                 "filename": fn})
            data = open(fn, "rb").read()
            for off in range(0, len(data) - 8, 8):
                if struct.unpack_from("<Q", data, off)[0] == want:
                    found = base + off
                    break
            if found is not None:
                break
        if found is None:
            raise RuntimeError(
                f"stage-2 leaf for CB base {new:#x} not found")
        for i in range(numcb):
            pte = 0x0060000000000000 | (new + i * 0x1000) | 0x4C3
            payload = struct.pack("<Q", pte).hex()
            addr = found + i * 8
            r = gdb.send(f"M{addr:x},8:{payload}")
            if r != "OK" or gdb.send(f"m{addr:x},8") != payload:
                raise RuntimeError(f"S2 PTE patch {addr:#x}: {r}")
        print(f"patched stage-2 CB range at table {found:#x}: "
              f"{numcb} pages S2AP=RW from {new:#x}", flush=True)
    if not patched:
        raise RuntimeError("no stale SMMU aperture descriptor "
                           "found; snapshot may already be fresh")
    return patched


def cmd_resume(args):
    t0 = time.time()
    proc, qmp = launch(args, "snap-resume",
                       ["-incoming", f"exec:gzip -dc {args.snapshot}"],
                       paused=False, gdb=not args.no_breakpoints)
    # Wait for the incoming load before touching gdb: continuing
    # the vCPU while migration is still loading boots the reset
    # state concurrently with the restore (observed: SBL1 log in
    # the resume run, then OOM).
    for _ in range(300):
        st = qmp.cmd("query-status")["return"]
        if st["status"] != "inmigrate":
            break
        time.sleep(1)
    if st["status"] == "inmigrate":
        # verify already refused this; resume fell through
        # and cont-ed a half-loaded guest.
        raise RuntimeError("incoming migration did not finish "
                           "in 300 s; not continuing")
    print(f"incoming load done, status={st}", flush=True)
    gdb = None
    bp_hits = {}
    if not args.no_breakpoints or args.patch_stale_smmu_aperture:
        gdb = Gdb(args.gdb_port)
        print(gdb.send("qSupported:multiprocess+"), flush=True)
        if not args.no_breakpoints:
            # Stock kernel KASLR: runtime VA = kallsyms VA +
            # slide (stage 75: slide 0x170000 for the current
            # snapshot, measured from set_dload_mode caller
            # addresses in sec_log vs kallsyms call sites;
            # unslid BPs never hit except a coincidental
            # do_execve-address hit).  Slide is per-capture;
            # pass R8Q_KASLR_SLIDE for the snapshot in use.
            slide = int(os.environ.get("R8Q_KASLR_SLIDE", "0"), 0)
            if slide:
                INIT_BREAKPOINTS.update({
                    addr + slide: name
                    for addr, name in list(
                        INIT_BREAKPOINTS.items())
                    if addr > 0xffffff8000000000})
                for addr in [a for a in INIT_BREAKPOINTS
                             if a > 0xffffff8000000000
                             and a - slide in INIT_BREAKPOINTS]:
                    del INIT_BREAKPOINTS[addr - slide]
            for addr, name in INIT_BREAKPOINTS.items():
                r = gdb.send(f"Z1,{addr:x},4")
                print(f"hw breakpoint {name} at {addr:#x}: {r}",
                      flush=True)
            # R8Q_EXTRA_BPS=name:hexaddr,name:hexaddr -- extra
            # hw breakpoints kept armed across hits (stage 75:
            # do_one_initcall pins the current initcall fn in
            # x0; rtnl_lock/unlock pin the holder by LR).
            # Addresses from stock kallsyms, never guessed.
            for spec in os.environ.get(
                    "R8Q_EXTRA_BPS", "").split(","):
                if not spec:
                    continue
                name, addr = spec.rsplit(":", 1)
                addr = int(addr, 16)
                EXTRA_BREAKPOINTS[addr] = name
                kind = os.environ.get("R8Q_BP_KIND", "1")
                r = gdb.send(f"Z{kind},{addr:x},4")
                print(f"hw breakpoint {name} at {addr:#x}: {r}",
                      flush=True)
        if args.patch_stale_smmu_aperture:
            patch_stale_smmu_aperture(args, qmp, gdb)
    if st["status"] in ("debug", "paused", "prelaunch"):
        # Snapshot was captured at a gdb breakpoint (debug) or
        # paused; start the guest from the restored state.
        # QMP cont, not gdb cont: vm_start activates the
        # snapshot=on LUN drives; gdb cont alone leaves them
        # BDRV_O_INACTIVE and first guest write asserts
        # (stage 69 first attempt).  Breakpoints still stop
        # the guest via the gdb stub.
        print("cont:", qmp.cmd("cont"), flush=True)
        if gdb is not None:
            # QMP cont activates drives; gdb stub still
            # owns run state and will not send stop packets
            # for breakpoints hit under QMP cont alone
            # (guest sat at do_execve BP, watcher silent).
            # Stop, then gdb cont to hand run state to stub.
            qmp.cmd("stop")
            gdb.cont()
    seen, comms = set(), collections.Counter()
    if gdb is not None:
        # Breakpoint watcher thread: a hit during the main
        # loop's QMP pmemsave would deadlock (guest stopped,
        # QMP reply pending, nobody to cont).  Own QMP
        # connection for cont.
        def watch():
            # R8Q_STACK_AT=sec,sec: interrupt the guest at
            # those wall times and dump regs + stack qwords
            # (stage 75: pin what the bonding/initcall task
            # is doing mid-stall; symbolize offline with
            # kallsyms + KASLR slide).
            stack_at = sorted(
                float(x) for x in os.environ.get(
                    "R8Q_STACK_AT", "").split(",") if x)
            while True:
                try:
                    pkt = gdb.recv_pkt(timeout=2)
                except (TimeoutError, socket.timeout):
                    if stack_at and \
                            time.time() - t0 >= stack_at[0]:
                        stack_at.pop(0)
                        try:
                            gdb.interrupt()
                            regs = gdb.regs()
                            sp = regs[31]
                            mem = gdb.send(f"m{sp:x},400")
                            words = []
                            raw = bytes.fromhex(mem)
                            for off in range(0, len(raw) - 7, 8):
                                w = struct.unpack_from(
                                    "<Q", raw, off)[0]
                                if w >> 40 == 0xffffff:
                                    words.append(f"{w:#x}")
                            print(f"[{time.time()-t0:.0f}s] "
                                  f"STACK pc={regs[32]:#x} "
                                  f"lr={regs[30]:#x} "
                                  f"sp={sp:#x} x0={regs[0]:#x} "
                                  f"x1={regs[1]:#x}\n"
                                  f"    stack: "
                                  + " ".join(words), flush=True)
                        except Exception as e:
                            print(f"stack capture failed: {e!r}",
                                  flush=True)
                        gdb.cont()
                    continue
                except Exception as e:
                    print(f'watcher died: {e!r}', flush=True)
                    return
                try:
                    print("watcher stop:", pkt, flush=True)
                    regs = gdb.regs()
                except Exception as e:
                    print(f'watcher died: {e!r}', flush=True)
                    return
                pc = regs[32]
                name = INIT_BREAKPOINTS.get(
                    pc, EXTRA_BREAKPOINTS.get(pc, "?"))
                bp_hits[name] = bp_hits.get(name, 0) + 1
                print(f"[{time.time()-t0:.0f}s] BREAKPOINT "
                      f"{name} pc={pc:#x} x0={regs[0]:#x} "
                      f"x1={regs[1]:#x} x2={regs[2]:#x} "
                      f"x3={regs[3]:#x} lr={regs[30]:#x} "
                      f"sp={regs[31]:#x} hits={bp_hits}",
                      flush=True)
                # Stack qwords that look like kernel text:
                # symbolize offline (contrib/r8q/kallsym.py,
                # runtime VA minus KASLR slide).  Stage 77:
                # die/do_page_fault stack pinned the t=4098
                # stall; regs alone did not.
                try:
                    mem = gdb.send(f"m{regs[31]:x},400")
                    raw = bytes.fromhex(mem)
                    words = []
                    for off in range(0, len(raw) - 7, 8):
                        w = struct.unpack_from(
                            "<Q", raw, off)[0]
                        if w >> 40 == 0xffffff:
                            words.append(f"{w:#x}")
                    print("    bp-stack: " + " ".join(words),
                          flush=True)
                except Exception as e:
                    print(f"bp stack dump failed: {e!r}",
                          flush=True)
                # R8Q_BP_DUMP_ARG=name: dump 16 B at x2 and
                # at the previous hit's x2 (stage 141: read
                # WAIT_FOR_REQ result at the next esoc ioctl,
                # same task, stack slot still live).
                if name == os.environ.get("R8Q_BP_DUMP_ARG"):
                    for label, ptr in (
                            ("arg", regs[2]),
                            ("prev-arg",
                             getattr(watch, "prev_arg", 0))):
                        if ptr:
                            try:
                                print(f"    bp-{label} @{ptr:#x}: "
                                      + gdb.send(
                                          f"m{ptr:x},10"),
                                      flush=True)
                            except Exception as e:
                                print(f"bp {label} dump failed:"
                                      f" {e!r}", flush=True)
                    watch.prev_arg = regs[2]
                # R8Q_BP_DUMP_REGS=name: dump 64 B at x0/x1
                # and the C string at each first qword (stage
                # 142: subsys_desc name is first field, pin
                # sysmon source/dest at sysmon_send_event).
                if name == os.environ.get("R8Q_BP_DUMP_REGS"):
                    for label, ptr in (("x0", regs[0]),
                                       ("x1", regs[1])):
                        try:
                            raw = bytes.fromhex(
                                gdb.send(f"m{ptr:x},40"))
                            print(f"    bp-{label} @{ptr:#x}: "
                                  + raw.hex(), flush=True)
                            q0 = struct.unpack_from(
                                "<Q", raw)[0]
                            s = bytes.fromhex(
                                gdb.send(f"m{q0:x},20"))
                            print(f"    bp-{label}-str: "
                                  + repr(s.split(
                                      b"\0")[0]),
                                  flush=True)
                        except Exception as e:
                            print(f"bp {label} dump failed:"
                                  f" {e!r}", flush=True)
                if name == "hyp_deadloop":
                    print("hyp regs " + " ".join(
                        f"x{i}={regs[i]:#x}" for i in range(31)) +
                        f" sp={regs[31]:#x}", flush=True)
                if pc in INIT_BREAKPOINTS:
                    gdb.send(f"z1,{pc:x},4")
                elif pc in EXTRA_BREAKPOINTS:
                    # Hw BP re-hits on cont without step-over
                    # (stage 75: do_one_initcall hit 1410x at
                    # same PC/x0).  Remove, single-step,
                    # re-add, then cont.
                    kind = os.environ.get("R8Q_BP_KIND", "1")
                    gdb.send(f"z{kind},{pc:x},4")
                    gdb.send("s")
                    gdb.send(f"Z{kind},{pc:x},4")
                gdb.cont()
        threading.Thread(target=watch, daemon=True).start()
    reason = "cap"
    mean_path = os.path.join(args.scratch, "snap-resume.mean.txt")
    mean = open(mean_path, "w")
    try:
        init_wall = None
        boot_wall = None
        poll = 0
        dump_at = parse_screendump_at(
            os.environ.get("R8Q_SCREENDUMP_AT"))
        while time.time() - t0 < args.cap:
            time.sleep(args.poll)
            poll += 1
            while dump_at and time.time() - t0 >= dump_at[0]:
                screendump(qmp, args.scratch,
                           f"t{int(dump_at.pop(0))}")
            if os.environ.get("R8Q_INFO_REGS_AT") and \
                    poll == int(os.environ["R8Q_INFO_REGS_AT"]):
                print("info registers:", qmp.cmd(
                    "human-monitor-command",
                    {"command-line": os.environ.get("R8Q_HMP", "info registers")}), flush=True)
            if os.environ.get("R8Q_LOG_INT_AT") and \
                    poll == int(os.environ["R8Q_LOG_INT_AT"]):
                print("log int:", qmp.cmd(
                    "human-monitor-command",
                    {"command-line": "log int"}), flush=True)
            lines, new = parse_seclog(args, "snap-resume",
                                      qmp, seen, comms)
            for x in new:
                if not NOISE.search(x[3]):
                    mean.write(f"t={x[0]:.3f} [{x[1]}:{x[2]}] "
                               f"{x[3]}\n")
                if MARK.search(x[3]) or x[1] == "init":
                    print(f"    t={x[0]:.1f} [{x[1]}:{x[2]}] "
                          f"{x[3][:200]}", flush=True)
            mean.flush()
            # Stage 85: a long resume aimed at boot
            # completion should not burn the rest of its
            # cap once init reports the property set.
            if any(re.search(r"sys\.boot_completed.*\b1\b|"
                             r"boot_completed=1", x[3])
                   for x in new):
                if boot_wall is None:
                    boot_wall = time.time() - t0
                    print(f"[{boot_wall:.0f}s] BOOT_COMPLETED "
                          f"past-boot={args.past_boot}s", flush=True)
                if args.past_boot <= 0:
                    reason = "boot-completed"
                    break
            if boot_wall is not None and \
                    time.time() - t0 - boot_wall >= args.past_boot:
                reason = "boot-completed"
                break
            for x in new:
                if x[1].startswith(("zygote", "surfaceflinger")):
                    print(f"[{time.time()-t0:.0f}s] "
                          f"ZYGOTE/SF comm {x[1]}:{x[2]} "
                          f"t={x[0]:.1f} {x[3][:160]}",
                          flush=True)
                    break
            if poll % 6:
                # PC sampling stops the guest; do it every
                # ~30 s, log polling stays at --poll cadence.
                hits = [x for x in new
                        if re.search(r"Freeing unused|Run /init|"
                                     r"first stage init", x[3])
                        or (x[1] == "init" and x[2] == 1)]
                if hits and init_wall is None:
                    init_wall = time.time() - t0
                    print(f"[{init_wall:.0f}s] INIT BOUNDARY "
                          f"{hits[0]}", flush=True)
                if any("Kernel panic" in x[3] for x in new):
                    reason = "kernel-panic"
                    break
                if init_wall is not None and not args.past_boot and \
                        time.time() - t0 - init_wall >= \
                        args.after_init:
                    reason = "init-observed"
                    break
                continue
            # No QMP stop/cont around the sample: with the
            # gdb watcher also cont-ing on the T02 stop
            # packet, the race left the guest stopped for a
            # whole sample interval (stage 74: identical
            # max_ts/log_lines at consecutive samples, and
            # --no-breakpoints ran ~35% faster in guest
            # time).  info registers on the running vCPU
            # is approximate, which the PC sample already
            # was (PC/LR pairs are not always consistent).
            # --stop-samples: QMP stop syncs CPU state before
            # reading it.  info registers on the running vCPU
            # returns a stale PC (stage 75: identical
            # ipa_save_registers+0x93c in 120/170 samples with
            # inconsistent LRs -- aliasing, not a hot loop).
            # With the guest stopped, also dump stack qwords
            # that look like kernel text return addresses so
            # the blocked initcall / lock holder can be
            # symbolized offline against stock kallsyms.
            # Use with --no-breakpoints: the gdb watcher
            # cont-ing on stop packets would race this.
            if args.stop_samples:
                qmp.cmd("stop")
            regs = qmp.cmd("human-monitor-command",
                           {"command-line":
                            "info registers"})["return"]
            m = re.search(r"PC=([0-9a-f]+)", regs)
            lr = re.search(r"X30=([0-9a-f]+)", regs)
            sp = re.search(r"SP=([0-9a-f]+)", regs)
            max_ts = max((x[0] for x in lines), default=0)
            print(f"[{time.time()-t0:.0f}s] sample "
                  f"pc={m.group(1) if m else '?'} "
                  f"lr={lr.group(1) if lr else '?'} "
                  f"sp={sp.group(1) if sp else '?'} "
                  f"log_lines={len(lines)} max_ts={max_ts:.1f}",
                  flush=True)
            if args.stop_samples and sp:
                dump = qmp.cmd(
                    "human-monitor-command",
                    {"command-line":
                     f"x /96gx 0x{sp.group(1)}"})["return"]
                addrs = [a for a in re.findall(
                    r"0x([0-9a-f]{16})", dump)
                    if a.startswith("ffffff8008")
                    or a.startswith("ffffff8009")
                    or a.startswith("ffffff800a")]
                print("    stack-text: " +
                      " ".join(addrs), flush=True)
                qmp.cmd("cont")
            if any("Kernel panic" in x[3] for x in lines):
                reason = "kernel-panic"
                break
            hits = [x for x in lines
                    if re.search(r"Freeing unused|Run /init|"
                                 r"first stage init", x[3])
                    or (x[1] == "init" and x[2] == 1)]
            if hits and init_wall is None:
                init_wall = time.time() - t0
                print(f"[{init_wall:.0f}s] INIT BOUNDARY {hits[0]}",
                      flush=True)
            if init_wall is not None and not args.past_boot and \
                    time.time() - t0 - init_wall >= args.after_init:
                reason = "init-observed"
                break
        print(f"end reason={reason} wall={time.time()-t0:.0f}s "
              f"bp_hits={bp_hits} comms={sorted(comms)}",
              flush=True)
        if os.environ.get("R8Q_SCREENDUMP_AT"):
            screendump(qmp, args.scratch, "final")
            # Raw splash FB (1080x2400x4 at 0x9c000000) for
            # pixel statistics; local evidence, not committed.
            fb = os.path.join(args.scratch, "splash-fb.raw")
            try:
                qmp.cmd("pmemsave", {"val": 0x9c000000,
                                     "size": 1080 * 2400 * 4,
                                     "filename": fb})
                print(f"splash-fb: {fb} "
                      f"size={os.path.getsize(fb)}", flush=True)
            except Exception as e:
                print(f"splash-fb dump failed: {e!r}",
                      flush=True)
        if os.environ.get("R8Q_RAM_STRINGS"):
            # Logcat/tombstone surface: sec_log carries only
            # printk, so native-crash reasons (composer/SF)
            # live in logd buffers / tombstone pages in RAM.
            # Dump DRAM in chunks via our own QMP (sole
            # client; a second QMP connection queues behind
            # the runner) and keep printable strings matching
            # crash/display markers, deduped, to scratch.
            # RAM contents are a local ingredient: the output
            # stays in scratch, never committed.
            qmp.cmd("stop")
            # 16 MiB chunks + capped string length: a
            # 256 MiB chunk beside the 8 GiB guest OOM-
            # killed the runner at cap (stage 79).
            pat = re.compile(
                rb"[\x20-\x7e]{12,512}")
            mark = re.compile(
                rb"Fatal signal|Abort message|tombstone|"
                rb"surfaceflinger|hwcomposer|composer|"
                rb"gralloc|EGL|drm|display|system_server|"
                rb"boot_completed|BootAnimation|"
                rb"ActivityManager", re.I)
            hits = []
            seen_s = set()
            chunk = os.path.join(args.scratch, "ram-chunk.bin")
            for base in range(0x80000000, 0x280000000,
                              0x1000000):
                qmp.cmd("pmemsave",
                        {"val": base, "size": 0x1000000,
                         "filename": chunk})
                with open(chunk, "rb") as fh:
                    data = fh.read()
                for m in pat.finditer(data):
                    s = m.group(0).strip()
                    if mark.search(s) and s not in seen_s:
                        seen_s.add(s)
                        hits.append(s.decode(errors="replace"))
            os.unlink(chunk)
            out = os.path.join(args.scratch, "ram-strings.txt")
            with open(out, "w") as fh:
                fh.write("\n".join(hits) + "\n")
            print(f"ram-strings: {len(hits)} hits -> {out}",
                  flush=True)
    finally:
        try:
            qmp.cmd("quit")
        except Exception:
            pass
        try:
            proc.wait(timeout=10)
        except subprocess.TimeoutExpired:
            proc.kill()
            proc.wait(timeout=10)


def main():
    home = os.path.expanduser("~")
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("mode", choices=["capture", "resume",
                                     "verify", "check"])
    ap.add_argument("--qemu", default=os.path.join(
        home, "workspace/qemu-r8q/build/qemu-system-aarch64"))
    ap.add_argument("--ingredients", default=os.path.join(
        home, "workspace/ingredients/r8q-stock"))
    ap.add_argument("--scratch", default=os.path.join(
        home, "workspace/qemu-r8q/contrib/r8q/scratch"))
    ap.add_argument("--snapshot", default=os.path.join(
        home, "workspace/ingredients/r8q-stock/"
              "kernel-entry.vmstate.gz"))
    ap.add_argument("--gdb-port", type=int, default=14721)
    ap.add_argument("--cap", type=int, default=7000,
                    help="wall cap seconds (capture needs ~1500)")
    ap.add_argument("--icount-shift", type=int, default=None,
                    help="default: capture 10, resume/verify 4 "
                         "(stage 77)")
    ap.add_argument("--poll", type=int, default=5,
                    help="resume sec_log poll seconds")
    ap.add_argument("--no-icount", action="store_true",
                    help="resume without icount (host-time clock)")
    ap.add_argument("--smp", type=int, default=1,
                    help="vCPU count (snapshot captured smp=1; "
                         "resume with more is a compat probe)")
    ap.add_argument("--icount-sleep", choices=["on", "off"],
                    default="off",
                    help="icount sleep= (stage 70 variant probe)")
    ap.add_argument("--no-breakpoints", action="store_true",
                    help="resume without init-boundary hw "
                         "breakpoints (stage 69)")
    ap.add_argument("--patch-stale-smmu-aperture",
                    action="store_true",
                    help="resume: rewrite pre-stage-72 HYP CB "
                         "aperture descriptors in guest RAM "
                         "(stale-snapshot compat, stage 73)")
    ap.add_argument("--past-boot", type=int, default=0,
                    help="resume: wall seconds to keep observing "
                         "after sys.boot_completed=1 (hw exercise)")
    ap.add_argument("--after-init", type=int, default=300,
                    help="resume: seconds to observe after init")
    ap.add_argument("--ufs-disk", default=None,
                    help="whole-UFS-disk dir (disk.img + "
                         "geometry.json, make-stock-ufs-disk.py); "
                         "default: legacy luns-samsung drives")
    ap.add_argument("--ufs-mode", choices=["snapshot", "persistent"],
                    default="snapshot",
                    help="whole-disk writes: qcow2 overlay "
                         "discarded (default) or container itself")
    ap.add_argument("--accel", default=None,
                    help="accel spec, e.g. tcg,thread=multi,"
                         "tb-size=1024 (MTTCG needs --no-icount)")
    ap.add_argument("--strict-validation",
                    choices=["off", "warn", "assert"],
                    default="warn",
                    help="machine strict-validation mode; off "
                         "is a throughput probe, not a proof")
    ap.add_argument("--quirks", default="stock-hyj1",
                    help="quirks preset/spec passed to machine")
    ap.add_argument("--panel", default=None,
                    help="machine panel= model, e.g. "
                         "ams646yd01 (TOUCH-SURFACE.md matrix); "
                         "capture and resume must match")
    ap.add_argument("--touch", default=None,
                    help="machine touch= controller, e.g. "
                         "stm-fts5cu56a; capture/resume match")
    ap.add_argument("--lcd-id", default=None,
                    help="machine lcd-id= revision, e.g. "
                         "0x805081; capture/resume match")
    ap.add_argument("--snapshot-sha256", default=None,
                    help="check: expected snapshot sha256 pin")
    ap.add_argument("--stop-samples", action="store_true",
                    help="resume: QMP-stop at each PC sample and "
                         "dump kernel-text stack qwords "
                         "(use with --no-breakpoints)")
    args = ap.parse_args()
    if args.icount_shift is None:
        # Stage 75: resume shift 6, not 8 (guest time
        # ~30x wall starved initcalls).  Stage 77:
        # shift 4, not 6.  Shift 6 still races guest
        # time ~10x wall in userspace; boot died in
        # do_page_fault -> die -> udelay waiting a
        # watchdog bite at guest t~4098.  Shift 4 is
        # ~3.5x wall: init at guest t=85, post-fs-data
        # reached, no die/panic to guest t=997.
        # Capture stays shift 10.
        args.icount_shift = 10 if args.mode == "capture" else 4
    if args.mode != "check":
        os.makedirs(args.scratch, exist_ok=True)
    {"capture": cmd_capture, "resume": cmd_resume,
     "verify": cmd_verify, "check": cmd_check}[args.mode](args)


if __name__ == "__main__":
    main()
