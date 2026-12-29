# Mainline direct-boot dev proof

First mainline-kernel boot in `-machine r8q`, no stock firmware:
kernel Image + dev DTB + busybox initramfs, entry at NS EL1,
PSCI SMC secondaries, PL011 dev console.

## Proven (2026-12-29, local build, quirks=none, -m 2G -smp 8)

Cached Ubuntu 6.8.0-31-generic arm64 Image (decompressed from
the local `.deb` cache; no download) + `sm8250-r8q-dev.dts`
compiled with container `dtc` + busybox-static initramfs
(`init` in this directory), 13 s wall, exit 0:

```
Machine model: Samsung Galaxy S20 FE 5G (r8q) QEMU dev
psci: PSCIv1.1 detected in firmware.
GICv3: 960 SPIs implemented
arch_timer: cp15 timer(s) running at 19.20MHz (virt).
smp: Brought up 1 node, 8 CPUs
Run /init as init process
R8Q-MAINLINE-DEV: online=0-7 nproc=8
reboot: Power down
```

## What this is not

Not >= 6.18, not the upstream r8q DTS, not hardware console.
The dev DT describes only modelled blocks (CPUs, GICv3, timer,
QEMU-only PL011 at 0x0b108000/SPI 0x308, GENI UART SE at
0x988000/SPI 603 with fixed-clock dev stand-ins for GCC).
GCC/GDSC, RPMh, TLMM, SPMI and DWC3 nodes are absent on
purpose: their drivers must not probe stubs yet.

## GENI UART (stage 212, 2026-12-29)

`sm8250-geni-uart` models the console SE (TX/RX FIFO,
M/S sequencer commands, watermark/last/stale IRQs, second
`-serial` chardev), qtest `/r8q/geni-uart`. The `geni`
runner variant asks for `earlycon=qcom_geni,mmio,0x988000
console=ttyMSM0` with PL011 fallback. On the cached Ubuntu
6.8.0-31 kernel the GENI log stays empty and PL011 carries
the boot (rc 0): that kernel has no GENI serial driver at
all (no `qcom,geni-debug-uart`/`qcom_geni` strings in the
Image, no `qcom_geni_serial` module in the modules .deb;
its `ttyMSM` is the legacy UARTDM driver). Console proof
over GENI therefore waits on a kernel built with
`CONFIG_SERIAL_QCOM_GENI` (and earlycon), not on the model.

## Exact stop / next

No >= 6.18 kernel source or binary and no upstream
`sm8250-samsung-r8q.dtb` in local or container caches
(checked 2026-12-29); obtaining them is a large download
plus a kernel build, gated on bandwidth. GENI UART model
landed stage 212; next stops in probe order are a kernel
with the GENI driver, then GCC clock/GDSC and RPMh votes
(stubs), then UFS root. Add DT nodes and models block by
block; keep the dev DT booting as the regression floor.

## Run

```sh
dtc -I dts -O dtb -o sm8250-r8q-dev.dtb sm8250-r8q-dev.dts
# initrd: cpio.gz with bin/busybox (static arm64) + init
./run-mainline-dev.sh qemu-system-aarch64 Image \
    sm8250-r8q-dev.dtb initrd.cpio.gz boot.log
# GENI console variant (GENI log in boot.log.geni):
./run-mainline-dev.sh qemu-system-aarch64 Image \
    sm8250-r8q-dev.dtb initrd.cpio.gz boot.log geni
```
