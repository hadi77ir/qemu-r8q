#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""
r8q vmstate snapshot runner: skip the stock ABL wall.

The stock chain (PBL stub -> XBL -> TZ/HYP -> ABL/EDK2 ->
LinuxLoader) takes ~1400 s wall under -icount shift=10 before the
vendor kernel runs.  Every kernel-side iteration paying that is
waste; this runner captures a QEMU migration stream (vmstate) at
kernel entry and resumes from it in seconds.

  capture  boot the stock chain, hardware-breakpoint the kernel
           entry PC (0x80080000: DRAM 0x80000000 + arm64
           text_offset 0x80000 from the stock boot.img header),
           stop, and migrate to a gzip file via QMP.
  resume   launch the identical machine with -incoming from the
           snapshot, then sample PC and parse the sec-debug printk
           ring (console=null; the ring at 0x9f000000/0x9f200000
           is the only kernel log surface) until --cap seconds,
           an init marker, or a panic.
  verify   quick round-trip at reset state (-S): migrate out and
           back in, proving no device blocks migration.  Seconds,
           no boot.  Run this after touching device vmstate.

Honest limits, by construction:
  * Custom r8q ack/regfile models carry no vmstate yet: on resume
    they hold their realize-time presets, not ABL-programmed
    values.  The kernel reprobes/reprograms its drivers after
    entry, which is why kernel entry is the capture point; TZ/HYP
    state proper lives in RAM and is saved.  If a resume diverges
    from a cold boot, that divergence is the next vmstate to add,
    named by the first differing log line.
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
import collections
import json
import os
import re
import socket
import subprocess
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
LINE = re.compile(
    rb"<\d>\[\s*(\d+\.\d+)\]\s*\[\d+:\s*(.+):\s+(\d+)\]\s*(.*)")
MARK = re.compile(
    r"Freeing unused|Run /init|first stage init|Starting init|"
    r"VFS: Mounted|EXT4-fs|f2fs|erofs|dm-|verity|logd|zygote|"
    r"servicemanager|hwservicemanager|vold|adbd|surfaceflinger|"
    r"boot.*completed|late-init|early-init|Kernel panic|"
    r"Internal error|Unable to handle|Causing a watchdog bite|"
    r"ufshcd|PMIC arbiter|pmic_arb|spmi", re.I)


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
    cmd = [args.qemu,
           "-machine",
           "r8q,stock-boot=on,stock-entry=0x1469b000,"
           "strict-validation=warn",
           "-smp", "1", "-m", "8G",
           ] + ([] if getattr(args, "no_icount", False)
                else ["-icount", f"shift={args.icount_shift},sleep=off"]) + [
           "-kernel", os.path.join(args.ingredients, "bl/xbl.elf"),
           "-display", "none", "-serial", "none", "-monitor", "none",
           "-qmp", f"unix:{qmp_path},server,nowait",
           ] + ([f"-gdb", f"tcp:127.0.0.1:{args.gdb_port}"]
                if gdb else []) + \
          (["-S"] if paused else []) + extra
    for i in range(4):
        cmd += ["-drive",
                f"file={args.ingredients}/luns-samsung/lun{i}.img,"
                f"format=raw,snapshot=on,if=none,id=lun{i}",
                "-device", f"ufs-lu,bus=ufs0,drive=lun{i},lun={i}"]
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


def cmd_verify(args):
    # Verify writes a reset-state snapshot; never let it
    # clobber the kernel-entry capture (stage 63: it did).
    if os.path.basename(args.snapshot) == "kernel-entry.vmstate.gz":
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
        st = migrate_out(qmp, args.snapshot)
        print(f"migrate completed ram={st.get('ram', {})}",
              flush=True)
    finally:
        try:
            qmp.cmd("quit")
        except Exception:
            pass
        if proc.poll() is None:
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


def cmd_resume(args):
    t0 = time.time()
    proc, qmp = launch(args, "snap-resume",
                       ["-incoming", f"exec:gzip -dc {args.snapshot}"],
                       paused=False, gdb=False)
    # Wait for the incoming load before touching gdb: continuing
    # the vCPU while migration is still loading boots the reset
    # state concurrently with the restore (observed: SBL1 log in
    # the resume run, then OOM).
    for _ in range(300):
        st = qmp.cmd("query-status")["return"]
        if st["status"] != "inmigrate":
            break
        time.sleep(1)
    print(f"incoming load done, status={st}", flush=True)
    if st["status"] in ("debug", "paused", "prelaunch"):
        # Snapshot was captured at a gdb breakpoint (debug) or
        # paused; start the guest from the restored state.
        print("cont:", qmp.cmd("cont"), flush=True)
    seen, comms = set(), collections.Counter()
    reason = "cap"
    try:
        init_wall = None
        while time.time() - t0 < args.cap:
            time.sleep(30)
            lines, new = parse_seclog(args, "snap-resume",
                                      qmp, seen, comms)
            for x in new:
                if MARK.search(x[3]) or x[1] == "init":
                    print(f"    t={x[0]:.1f} [{x[1]}:{x[2]}] "
                          f"{x[3][:200]}", flush=True)
            qmp.cmd("stop")
            regs = qmp.cmd("human-monitor-command",
                           {"command-line": "info registers"})["return"]
            qmp.cmd("cont")
            m = re.search(r"PC=([0-9a-f]+)", regs)
            max_ts = max((x[0] for x in lines), default=0)
            print(f"[{time.time()-t0:.0f}s] sample "
                  f"pc={m.group(1) if m else '?'} "
                  f"log_lines={len(lines)} max_ts={max_ts:.1f}",
                  flush=True)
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
            if init_wall is not None and \
                    time.time() - t0 - init_wall >= args.after_init:
                reason = "init-observed"
                break
        print(f"end reason={reason} wall={time.time()-t0:.0f}s "
              f"comms={sorted(comms)}", flush=True)
    finally:
        try:
            qmp.cmd("quit")
        except Exception:
            pass
        if proc.poll() is None:
            proc.kill()
        proc.wait(timeout=10)


def main():
    home = os.path.expanduser("~")
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("mode", choices=["capture", "resume", "verify"])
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
    ap.add_argument("--icount-shift", type=int, default=10)
    ap.add_argument("--no-icount", action="store_true",
                    help="resume without icount (host-time clock)")
    ap.add_argument("--after-init", type=int, default=300,
                    help="resume: seconds to observe after init")
    args = ap.parse_args()
    os.makedirs(args.scratch, exist_ok=True)
    {"capture": cmd_capture, "resume": cmd_resume,
     "verify": cmd_verify}[args.mode](args)


if __name__ == "__main__":
    main()
