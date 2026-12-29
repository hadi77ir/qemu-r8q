#!/bin/sh
# Direct mainline boot proof in -machine r8q (dev DT, PL011 console).
# Usage: run-mainline-dev.sh QEMU IMAGE DTB INITRD [LOG]
# IMAGE: arm64 Image (decompressed). INITRD: cpio[.gz] with
# busybox + init from this directory. No stock firmware, no UFS.
set -eu
qemu=$1; image=$2; dtb=$3; initrd=$4; log=${5:-/dev/stdout}
exec timeout 180 "$qemu" \
	-machine r8q,quirks=none \
	-m 2G -smp 8 \
	-kernel "$image" -dtb "$dtb" -initrd "$initrd" \
	-append "earlycon=pl011,mmio32,0x0b108000 console=ttyAMA0 rdinit=/init loglevel=7" \
	-serial "file:$log" -display none -monitor none
