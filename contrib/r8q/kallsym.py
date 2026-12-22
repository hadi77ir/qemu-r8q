#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Symbolize stock r8q kernel VAs from boot.img kallsyms.

The stock kernel (4.19.113) carries base-relative kallsyms:
offsets (s32), names (length-prefixed token bytes), markers
(u64 every 256 symbols), token_table, token_index.  No tool
was on hand (kallsyms-finder guessed the base in stage 69),
so this extracts the tables directly.  Layout in the kernel
Image inside boot.img (page 4096, kernel_size from the
Android boot header), verified stage 77:

  offsets     file 0x2180658, 155227 entries, monotonic,
              last 0x4646000 (_end); names follow at
              0x2218200 after relative_base/num_syms padding
  names       0x2218200, 155227 entries
  markers     0x2428a00, u64, first 0
  token_table 0x2429d00, 256 NUL-terminated strings

Names and offsets are misaligned by 42 entries in file
order (42 leading symbols share offset 0 at _head/_text):
name[i] pairs with offsets[i+42].  Verified against the
kernel's own call traces (kernel_init size 0x2c8,
do_one_initcall 0x338, msm_ion_probe 0x728,
ret_from_fork 0x20) and the stage-69 breakpoint VAs
(kernel_init 0xffffff8009cb79b4, free_initmem
0xffffff80080a9294, do_execve 0xffffff80082e776c).

Runtime VA = kallsyms VA + KASLR slide (stage-73 snapshot
slide 0x170000; remeasure after recapture).

Usage:
  kallsym.py [--boot boot.img] [--slide 0x170000] VA...
  kallsym.py --find die do_page_fault panic

The boot image is a local ingredient; never commit it or
output derived symbol dumps beyond addresses in the ledger.
"""

import argparse
import bisect
import os
import struct

BASE = 0xffffff8008080000
NUM = 155227
OFFSETS_OFF = 0x2180658
NAMES_OFF = 0x2218200
TOKEN_TABLE_OFF = 0x2429d00
SHIFT = 42


def load(boot):
    data = open(boot, "rb").read()
    if data[:8] != b"ANDROID!":
        raise SystemExit(f"{boot}: not an Android boot image")
    kernel_size = struct.unpack_from("<I", data, 8)[0]
    page = struct.unpack_from("<I", data, 36)[0]
    k = data[page:page + kernel_size]
    o = TOKEN_TABLE_OFF
    tokens = []
    for _ in range(256):
        e = k.index(b"\x00", o)
        tokens.append(k[o:e].decode())
        o = e + 1
    offs = [struct.unpack_from("<i", k, OFFSETS_OFF + 4 * i)[0]
            for i in range(NUM)]
    o = NAMES_OFF
    syms = []
    for i in range(NUM - SHIFT):
        length = k[o]
        raw = k[o + 1:o + 1 + length]
        o += 1 + length
        syms.append((offs[i + SHIFT],
                     "".join(tokens[b] for b in raw)))
    return syms


def main():
    home = os.path.expanduser("~")
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--boot", default=os.path.join(
        home, "workspace/ingredients/r8q-stock/ap/boot.img"))
    ap.add_argument("--slide", type=lambda x: int(x, 0),
                    default=0,
                    help="KASLR slide added to kallsyms VAs "
                         "to get runtime VAs")
    ap.add_argument("--find", action="store_true",
                    help="arguments are symbol names, print "
                         "kallsyms and runtime VAs")
    ap.add_argument("args", nargs="+")
    args = ap.parse_args()
    syms = load(args.boot)
    offs = [o for o, _ in syms]
    if args.find:
        for name in args.args:
            for off, sym in syms:
                if sym[1:] == name:
                    print(f"{name} kallsyms={BASE + off:#x} "
                          f"runtime={BASE + off + args.slide:#x}")
    else:
        for arg in args.args:
            addr = int(arg, 0)
            off = addr - args.slide - BASE
            i = bisect.bisect_right(offs, off) - 1
            print(f"{addr:#x} {syms[i][1]}+{off - offs[i]:#x}")


if __name__ == "__main__":
    main()
