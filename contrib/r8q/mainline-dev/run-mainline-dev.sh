#!/bin/sh
# Direct mainline boot proof in -machine r8q (dev DT).
# Usage: run-mainline-dev.sh QEMU IMAGE DTB INITRD [LOG] [geni]
# Default console is the PL011 (first -serial).  With "geni"
# the GENI UART (second -serial, LOG.geni) is the earlycon/
# ttyMSM0 console and PL011 stays as fallback console.
# IMAGE: arm64 Image (decompressed). INITRD: cpio[.gz] with
# busybox + init from this directory. No stock firmware, no UFS.
set -eu
qemu=$1; image=$2; dtb=$3; initrd=$4; log=${5:-/dev/stdout}
if [ "${6:-}" = geni ]; then
	exec timeout 180 "$qemu" \
		-machine r8q,quirks=none \
		-m 2G -smp 8 \
		-kernel "$image" -dtb "$dtb" -initrd "$initrd" \
		-append "earlycon=qcom_geni,mmio,0x988000 console=ttyMSM0 console=ttyAMA0 rdinit=/init loglevel=7" \
		-serial "file:$log" -serial "file:$log.geni" \
		-display none -monitor none
fi
exec timeout 180 "$qemu" \
	-machine r8q,quirks=none \
	-m 2G -smp 8 \
	-kernel "$image" -dtb "$dtb" -initrd "$initrd" \
	-append "earlycon=pl011,mmio32,0x0b108000 console=ttyAMA0 rdinit=/init loglevel=7" \
	-serial "file:$log" -display none -monitor none
