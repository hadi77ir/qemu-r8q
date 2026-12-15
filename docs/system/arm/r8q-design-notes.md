# qemu-r8q research notes (worker 1/3, 2026-12-15)

Target: Samsung Galaxy S20 FE 5G SM-G781B (`r8q`), Qualcomm SM8250
(kona, Snapdragon 865), Kryo 585 = 4x Cortex-A55 + 3x Cortex-A77 Gold
+ 1x Cortex-A77 Prime, 8 GiB RAM SKU. Goal per Augustus: model the
**whole stock boot chain** — PBL/XBL/ABL(UEFI) loading from stock
partitions, TrustZone/secure world, RPMh/clocks, UFS+GPT,
vbmeta/AVB, boot/dtbo/super — not kernel-direct boot.

Local only. No push. No Samsung/Apple binaries in this repo, ever:
stock images live outside (`~/workspace/ingredients/r8q/`), only
addresses/hashes/notes are recorded here.

## 1. Clone / baseline

- Canonical: https://gitlab.com/qemu-project/qemu.git ;
  cloned from mirror https://github.com/qemu/qemu.git (faster;
  `ls-remote` on gitlab verified identical tip).
- Latest stable branch at clone time: `stable-11.1`
  (11.2 exists only as `-rc` tags). Tip = tag `v11.1.4`,
  commit `d82d183997549b1c62836a19621dad1cb48fbaf5`
  ("Update version for 11.1.4 release", 2026-11-28), `VERSION`=11.1.4.
- Clone: `git clone --depth 1 --branch stable-11.1
  https://github.com/qemu/qemu.git ~/workspace/qemu-r8q` (208 MiB).
- Branch `droidius-r8q`: **not yet created** — see blocker below.
  Next worker: `git switch -c droidius-r8q` as first step.
- This file is untracked on purpose; next worker incorporates it
  (suggested home: `docs/system/arm/r8q.rst` summary + keep this
  as design notes, or commit as-is on the branch).

### Build blocker (2026-12-15, needs Augustus's plain-words OK)

The clone's tool result tripped an execution-risk check; per the
security notice the agent must not run git/configure/build/test
inside the cloned tree until Augustus explicitly says to go ahead.
So: no branch, no configure, no baseline build yet. Everything
below was done by plain file reading, web research, and parsing
the local boot.img in /tmp. Once approved, expected build:

```sh
export PATH=$HOME/workspace/tools/qemu-build-venv/bin:$PATH
mkdir -p ~/workspace/qemu-r8q/build && cd ~/workspace/qemu-r8q/build
../configure --target-list=aarch64-softmmu --disable-docs \
  --disable-gtk --disable-sdl --disable-slirp --disable-werror
ninja -j2 qemu-system-aarch64   # RAM is tight: 7.8 GiB total, ~1.5 GiB free at research time
```

Deps verified present: gcc 13.3.0, python 3.12.3,
glib-2.0 2.80.0, pixman-1 0.42.2, zlib 1.3 (pkg-config).
meson/ninja were missing system-wide; installed into venv
`~/workspace/tools/qemu-build-venv` (meson 1.12.1, ninja 1.13.2)
via `python3 -m venv ... && pip install meson ninja` — no sudo.
libslirp: only runtime `libslirp.so.0` under
`~/workspace/tools/qemu/root/...`, no dev `.pc` → `--disable-slirp`
(or let configure use its slirp subproject; that fetches from the
network, avoid). Existing distro QEMU 8.2.2 wrapper:
`~/workspace/tools/qemu/qemu-system-aarch64` (for reference only).

## 2. CPU topology

From the r8q DTB (see §4): 8 CPUs, `compatible = "qcom,kryo"`,
MPIDR affinity regs `0x0,0x100,...,0x700` (Aff1 = core index,
single cluster in DT terms), `enable-method = "psci"`,
`capacity-dmips-mhz` 0x400 (cpu0-3, A55) / 0x766 (cpu4-7, A77;
prime not distinguished in DT). `/psci { compatible="arm,psci-1.0";
method="smc"; }`. Arch timer 19.2 MHz (upstream sm8250.dtsi
timebase-frequency; downstream DTB chosen bootargs
`rcu_nocbs=0-7`).

QEMU modelling: heterogeneous `-cpu` per-core is possible in TCG
machine code (create cortex-a55 x4 + cortex-a77 x4; A77 exists in
QEMU target/arm). Prime vs Gold differ only in clock/cache size —
model prime as A77, note it. All 8 start powered off except boot
core in real chain (PBL/XBL/ABL run on core 0 only; secondaries
released by kernel via PSCI CPU_ON SMC). Machine must therefore
implement/forward PSCI (see §5), not QEMU's default
all-CPUs-at-reset + `-kernel` spin-table behaviour.

## 3. Memory map (SM8250/kona, r8q DTB-verified)

Primary source: first DTB in LineageOS r8q boot.img dtb section
(kona v2.1, `qcom,msm-id = <0x164 0x20001>`, model
"Qualcomm Technologies, Inc. kona v2.1 SoC"), parsed locally in
/tmp (3 concatenated DTBs: v2.1/v2/v1, 474088/474084/467195 B).
Cross-checked against upstream sm8250.dtsi via web (GIC, GCC).
SPI numbers below are DT `interrupts = <0 N 4>` (GIC_SPI N,
level-high); add 32 for INTID.

| Block | Base | Size | SPI | Notes |
|---|---|---|---|---|
| GCC (global clocks) | 0x00100000 | 0x1f0000 | – | `qcom,gcc-kona`; upstream `qcom,gcc-sm8250` reg `<0x100000 0x1f0000>` |
| QFPROM fuses | 0x00780000 | 0x5000 | – | `qcom,qfprom`; secure-boot fuse state lives here — stub must return sane "unlocked/dev" or stock-authentic values, decision needed |
| IPCC | 0x00408000 | 0x1000 | 0xe5 | inter-processor comm ctrl |
| QUPv3_2 GENI SE | 0x008c0000 | 0x2000 | – | SEs at 0x880000..0x894000 (i2c/spi/uart aliases) |
| QUPv3_0 GENI SE | 0x009c0000 | 0x2000 | – | SEs 0x980000..0x99c000; `serial0` = qup_uart@0x988000 (GENI console, SPI 0x25b), uart@0x998000 = BT on many kona boards |
| QUPv3_1 GENI SE | 0x00ac0000 | 0x2000 | – | SEs 0xa80000..0xa94000; qup_uart@0xa90000 SPI 0x165 |
| LLCC cache ctrl | 0x09200000 | 0x1d0000 (+0x9600000/0x50000) | – | stub |
| SDHCI (microSD) | 0x08804000 | 0x1000 | 0xcc,0xde | `qcom,sdhci-msm-v5`, disabled in base DTB (dtbo enables) |
| KGSL GPU (Adreno 650) | 0x03d00000 | 0x40000 (+GMU etc.) | 0x12c | stub/unimplemented; zap shader auth via TZ |
| GPUCC | 0x03d90000 | 0x9000 | – | |
| GPU SMMU | 0x03da0000 | 0x10000 | 0x2a0,0x2a1 | `qcom,qsmmu-v500` |
| TLMM pinctrl/GPIO | 0x0f000000 | 0x1000000 | 0xd0 | `qcom,kona-pinctrl`; pin regs stride 0x1000/pin — big but sparse stub OK |
| SPMI PMIC arbiter | 0x0c440000 | 0x1100 (+0xc600000/0x2000000 APID/EE windows, 0xe600000/0x100000, 0xe700000/0xa0000) | (via PDC) | PM8150/PM8150B/PM8150L/PMK8002/PM8009 class PMICs (debug node SIDs 0..0xb); PON, regulators, RTC, fuel gauge behind SPMI |
| AOP QMP mailbox | 0x0c300000 | 0x1000 | 0x0 (PPI-ish) | `qcom,qmp-mbox` to Always-On Processor (RPMh/AOP firmware) |
| USB0 DWC3 (ssusb) | 0x0a600000 | 0x100000 (dwc3 core 0xd93c) | 0x85 | `qcom,dwc-usb3-msm`+`snps,dwc3`; boot cmdline `androidboot.usbcontroller=a600000.dwc3`; fastboot/EDL-adjacent, gadget for ABL fastboot |
| USB1 DWC3 | 0x0a800000 | 0x100000 | 0x8a | disabled in base DTB |
| MDSS/SDE display | 0x0ae00000 | 0x84208 | 0x53 | DSI ctrl 0xae94000/0xae96000, PHYs 0xae94400/0xae96400; splash framebuffer at DRAM 0x9c000000 |
| DISPCC | 0x0af00000 | 0x20000 | – | SDE RSC/RPMh also 0xaf20000 |
| CAMCC / VIDEOCC / NPUCC | 0x0ad00000 / 0x0abf0000 / 0x09980000 | 0x10000 ea | – | clock stubs |
| PDC (power domain ctrl) | 0x0b220000 | 0x30000 (+0x17c000f0/0x60) | – | `qcom,kona-pdc`, wakeup interrupt router |
| Apps SMMU | 0x15000000 | 0x100000 | 0x40,0x41 | `qcom,qsmmu-v500` (SMMUv2-ish, context banks); hyp owns it on stock (QHEE), see §5 |
| GICv3 distributor | 0x17a00000 | 0x10000 | PPI 9 (maint) | `arm,gic-v3` |
| GICv3 redistributors | 0x17a60000 | 0x100000 (8 x 0x20000 stride) | – | MBI alias {SET,CLR}SPI at 0x17a10000, SPIs 864-895 (upstream patch, Dec 2026) |
| Watchdog | 0x17c10000 | 0x1000 | 0,1 | `qcom,msm-watchdog` |
| RPMh RSC (apps) | 0x18200000 | 3x0x10000 (0x18200000/0x18210000/0x18220000) | 3,4 | `qcom,rpmh-rsc`; TCS command queues to AOP; clocks/regulators/power domains via RPMh |
| IMEM | 0x146bf000 | 0x1000 | – | `qcom,msm-imem`; boot cookies/reason, download-mode magic — ABL/XBL read/write this |
| PCIe0/1/2 (qcom,pci-msm) | 0x1c00000 / 0x1c08000 / 0x1c10000 | 0x3000 ea (+PHY 0x1c06000/0x1c0e000/0x1c16000) | (multi) | config windows 0x60000000/0x40000000/0x64000000; Wi-Fi/BT (QCA6390 class) + modem MHI on r8q-class boards; stub first |
| UFS host (ufshc) | 0x1d84000 | 0x3000 | 0x109 | `qcom,ufshc`, 2 lanes; **the boot device** |
| UFS PHY | 0x1d87000 | 0xe00 | – | `qcom,ufs-phy-qmp-v4` (upstream) |
| UFS ICE (inline crypto) | 0x1d90000 | 0x8000 | – | `qcom,ice`; FBE keys programmed via TZ/ICE — stub must accept key programming or ABL/kernel FBE path breaks |
| Crypto (qce) | 0x1de0000 | 0x20000 (+0x1dc4000/0x24000) | 0x110 | |
| IPA | 0x1e00000 | – | – | modem data path; stub |
| QSEECom region | 0x82400000 (DRAM) | 0x3a00000 | – | secure-world shared memory window in DT |
| DRAM base | 0x80000000 | 8 GiB SKU (0x200000000) | – | `/memory` reg empty in DTB — filled by ABL at runtime; reserved regions below |

Reserved DRAM (from DTB, all no-map unless noted) — the machine's
memory map and any stub firmware must respect these; ABL rewrites
parts of this before kernel handoff:

- `hyp_region@0x80000000` 0x600000 (EL2 hypervisor, at DRAM base!)
- `xbl_aop_region@0x80603000` 0x25d000
- cmd-db `0x80860000` 0x20000 (RPMh command DB, `qcom,cmd-db`)
- XBL/UEFI log `0x80880000` 0x14000
- SMEM `0x80900000` 0x200000 (shared memory w/ modem/AOP/etc.)
- removed `0x80b00000` 0x6300000 (TZ + secure carveouts live here)
- PIL regions: slpi 0x89200000/0x1500000, adsp 0x8a700000/0x2c00000,
  spss 0x8d300000/0x100000, npu 0x8d400000/0x500000,
  video 0x8d900000/0x500000, cvp 0x8de00000/0x500000,
  cdsp 0x8e300000/0x1a00000, camera 0x8fd00000/0x500000,
  wlan 0x90200000/0x100000, ipa 0x90300000.., gpu 0x9031a000/0x2000,
  cdsp secure heap 0x90400000/0x600000
- cont-splash framebuffer `0x9c000000` 0x2300000 (ABL splash → kernel)

boot.img facts (LineageOS, docs/18 in droidius repo): header v2,
page 4096, kernel 55,769,112 B at kernel_addr 0x8000 (relative),
ramdisk 1,728,009 B, dtb section 1,415,367 B (3 DTBs above),
dtb_addr 0x1f00000 (relative), cmdline includes `console=null`,
`androidboot.hardware=qcom`. Kernel 4.19, no virtio/PL011/8250,
GENI console not enabled — hence whole-chain modelling: the
console ABL/kernel would use is GENI UART @0x988000 (serial0) or
USB gadget; machine should wire GENI UART stub to chardev early,
it is the only sane debug channel for XBL/ABL.

## 4. Boot chain (the correction: model all of it)

Stock chain on SM8250 (Qualcomm docs + Linaro U-Boot writeup):

1. **PBL** — immutable BootROM in SoC (EL3, secure, core 0 only,
   SRAM/TCM, MMU/caches minimal). Reads QFPROM fuses (secure-boot
   enable, OEM root key hash, anti-rollback), identifies boot
   device (UFS), loads+authenticates XBL from the `xbl` partition
   (GPT on UFS LUN; boot LUNs / `xbl_a`/`xbl_b` style on A/B
   devices — r8q is non-A/B per LineageOS docs, verify against
   stock PIT/GPT when stock firmware arrives). Failure → EDL
   (9008) download mode over USB.
2. **XBL** (eXtensible BootLoader, `xbl` + `xbl_config` partitions;
   XBL SEC + XBL Loader + XBL Core components). Starts in EL3
   secure. Brings up clocks (GCC/RPMh), PMIC via SPMI, DDR training
   (CDT in xbl_config), buses, UFS. Loads+authenticates and starts:
   AOP/RPM firmware (`aop`, `aop_config` — runs on the Always-On
   Processor, owns RPMh arbitration), TrustZone/QSEE (`tz` —
   EL3 secure monitor + Secure EL1 TEE), hypervisor (`hyp` —
   QHEE/Gunyah-class, Non-secure EL2), devcfg, qupfw, uefisecapp,
   keymaster, etc. Then hands to XBL Core = EDK2 UEFI firmware
   (`abl` partition contains the UEFI image + `LinuxLoader.efi`
   ABL app; on some layouts separate `uefi`/`imagefv` partitions —
   generic Qualcomm bootchain partition list: xbl, xbl_config,
   abl, aop, aop_config, tz, hyp, devcfg, qupfw, uefisecapp,
   shrm, cpucp, keymaster, featenabler, imagefv).
3. **TZ/QSEE** stays resident: EL3 monitor handles SMC (SCM calls:
   PAS peripheral auth, QSEECom, crypto/PRNG, fuse reads, PSCI),
   Secure EL1 TEE runs trusted apps (keymaster/gatekeeper backing,
   Widevine, Samsung Knox/TEE pieces on stock).
4. **Hyp (QHEE)** stays resident at NS EL2: owns stage-2/IOMMU
   policy for remoteprocs, traps some SMCs (PAS auth_and_reset is
   trapped by hyp then forwarded to TZ), VM isolation. Linux runs
   at NS EL1 under it; KVM unavailable unless hyp replaced.
5. **ABL** = EDK2 UEFI (NS EL1 — Qualcomm docs: "XBL may switch
   to the UEFI nonsecure EL1 state"; hyp at EL2 above it) running
   LinuxLoader.efi: display splash (cont-splash FB), fastboot over
   USB DWC3 gadget, boot-mode selection (keys via TLMM/PMIC PON,
   IMEM cookies, misc partition BCB), AVB 2.0 verification of
   vbmeta → boot/dtbo/vendor_boot/super(+logical partitions),
   rollback index checks (stored via TZ/RPMB), DTB selection by
   msm-id/board-id + dtbo overlay application, kernel+ramdisk+DTB
   load, cmdline assembly (androidboot.* incl. verifiedbootstate,
   vbmeta digest, serialno), ExitBootServices → kernel at NS EL1,
   core 0 only, DTB pointer in x0.
6. **Kernel** (4.19 vendor): PSCI SMC to bring up cpu1-7, RPMh
   TCS for clocks/regulators, SCM/QSEECom, PIL remoteproc loading
   (modem/adsp/cdsp/slpi via PAS SMC), UFS+ICE for userdata FBE,
   super logical partitions via dm.

Samsung specifics to verify from stock package (not yet fetched,
docs/18): PIT partition table (87 entries reported on SM-G7810),
Odin download mode in ABL, Knox warranty bit (QFPROM), `sec`
partition?, vbmeta flags, `super` 10,292,822,016 B, boot 64 MiB,
dtbo 10 MiB (stock) / 8 MiB (LineageOS), vendor_boot exists in
stock but not LineageOS. Do not invent Samsung partition names
beyond these until the stock AP tar is inventoried.

### What QEMU aarch64 TCG can / cannot do

Can (architecturally modelled in TCG target/arm):
- EL3 + Secure state, EL2, NS EL1/EL0, SMC/HVC trapping to the
  right EL, secure vs non-secure physical address spaces
  (memory regions with secure attribute), GICv3 with Group0/Group1
  secure interrupts, PSCI implemented by *guest* EL3 firmware
  (SMC from kernel lands in guest TZ, exactly like hardware).
- Precedent: `virt,secure=on` + TF-A BL1 as `-bios` BootROM at
  secure flash 0x0, BL31 EL3 runtime, OP-TEE Secure EL1, EDK2
  NS EL1. So running real XBL/TZ/hyp/ABL binaries is
  architecturally plausible **iff** the SoC devices they touch
  behave. That device surface is the whole project.
- Reset vector: machine sets initial PC/EL/security state per CPU
  (boot core EL3 secure at PBL entry, others powered off via
  PSCI emulation state). PBL itself is mask ROM — we cannot ship
  Qualcomm's; options: (a) tiny open PBL stub we write (EL3,
  SRAM at a chosen secure address, reads GPT from UFS model,
  loads/authenticates-or-skips xbl, jumps), (b) skip PBL and load
  XBL directly at its expected entry with PBL-established state
  faked (clocks on, UFS up, fuse values). (a) is the honest
  whole-chain model and also gives EDL-mode behaviour a home;
  (b) is the pragmatic bring-up shortcut. Record as decision.
- HVC: kernel→hyp and ABL→hyp paths; TCG traps HVC to EL2 guest
  code when EL2 enabled. If hyp stubbed out (no EL2), HVC from
  EL1 undefs — stock kernel under no-hyp needs care (it probes).
- SMC: with guest TZ present, QEMU just executes it. Without
  (stub strategy), machine can intercept SMC via a tiny EL3 stub
  firmware we ship (PSCI + SCM dispatch table returning
  success/not-supported per service) — far easier than modelling
  TZ in C inside QEMU, and keeps the door open to real tz later.

Cannot / hard limits:
- No QFPROM root-of-trust: fuse values are whatever our stub
  returns; real XBL authentication of tz/hyp/abl will fail unless
  images are test-signed/unlocked or auth is patched/stubbed.
  Unlocked bootloader state must be modelled consistently
  (fuses + IMEM + vbmeta flags + ABL verifiedbootstate=orange).
- AOP/RPMh processor, modem, ADSP/CDSP/SLPI, SPSS: separate CPUs
  with own firmware; model as stub devices answering RPMh TCS /
  QMP mailbox / SMEM / GLINK, not as executed firmware (phase 1).
  RPMh stub must complete TCS writes with ACK interrupts or
  XBL/ABL/kernel hang waiting on clock/regulator votes.
- DDR training, PMIC sequencing, clock PLL lock: stub registers
  must read back "locked/enabled" immediately; any poll-loop in
  XBL on GCC/SPMI/PMIC status is a hang until modelled.
- ICE/FBE, keymaster TA, RPMB: UFS RPMB well-known LU in QEMU's
  UFS model answers only basic SCSI (no RPMB data access);
  AVB rollback + keymaster will need stubs at SMC/ABL level.
- Performance: TCG full-chain boot of vendor kernel + Android is
  slow; design for early-console + fastboot + kernel-to-init
  milestones, not full Android UX. MTTCG with 8 vCPUs helps once
  SMP is up; EL3/EL2 guest code serialises some paths.

### UFS host model needs

QEMU 11.1.4 tree: `hw/ufs/{ufs.c,lu.c}`, Kconfig `UFS_PCI` only
(PCI function, `ufs` + `ufs-lu` devices, UFSHCI 4.1, MCQ optional;
UniPro/M-PHY not modelled, UIC link-startup/DME/hibernate stubbed;
Boot/RPMB well-known LUs answer INQUIRY only). **No sysbus variant
in 11.1.4** — `sysbus-ufs` exists only on master (AST2700 work,
2026). Options: backport sysbus-ufs wrapper (small: MMIO region +
IRQ + DMA AS around existing core) — preferred; or write
`hw/ufs/qcom-ufshc.c` subclass adding kona specifics: reg window
0x1d84000/0x3000, SPI 0x109, vendor registers (HCI vendor
capability, UFS PHY reset/GCC clock gating expectations, ICE
window 0x1d90000 as separate stub), UFSHCI version report matching
kona (2.1/3.0-era; check what XBL/ABL driver probes — version
mismatch changes probe paths, cf. AST2700 note), 4 KiB logical
block size, multiple LUNs (boot LUN A/B + user LUN with GPT +
RPMB), discard/write-cache semantics ABL fastboot expects.
GPT: user LUN image built by Droidius builder from stock
partition set (xbl, xbl_config, abl, tz, hyp, aop, devcfg, …,
vbmeta, boot, dtbo, vendor_boot, super, userdata, misc, persist,
modem, dsp, bluetooth, …) — partition list/sizes from stock PIT,
not invented. PBL stub + XBL read xbl/tz/hyp/abl from this GPT;
ABL reads vbmeta/boot/dtbo/super from it. One raw image file per
LUN as `ufs-lu` backing.

## 5. Existing QEMU machines to model after

- `hw/arm/virt.c` — secure=on, EL3 firmware loading (`-bios`
  secure flash), GICv3 creation, PSCI conduit handling, DTB
  generation. Steal patterns, not the memory map.
- `hw/arm/sbsa-ref.c` — firmware-first (UEFI) machine, flash layout.
- `hw/arm/imx8mp-evk.c` + `fsl-imx8mp.c` — SoC/board split
  (SoC device + board), clock/reset stubs, DWC3 USB, SDHCI.
  Closest structural template for `sm8250.c` + `r8q.c`.
- `hw/arm/raspi4b.c` + `bcm2838*.c` — consumer SoC, heterogeneous
  peripherals, firmware stub (`-bios`/kernel loading hacks),
  unimplemented-device stubs.
- `hw/arm/xlnx-zcu102.c` + `xlnx-zynqmp.c` — EL3/EL2 firmware
  (PMU/ATF) expectations, secure boot state, many stub blocks.
- `hw/arm/exynos4210.c`/`exynos4_boards.c` — Samsung SoC precedent
  (old, 32-bit) for naming/layout only.
- UnimplementedDevice (`hw/core/unimplemented.c`) for the long
  tail: create for every DTB block not yet modelled so accesses
  log (`-d unimp`) instead of aborting — essential for XBL bring-up.

## 6. Files to touch (next workers)

New:
- `hw/arm/sm8250.c` — SoC: CPUs, GICv3, memory map, stub blocks
- `hw/arm/r8q.c` — board/machine `r8q`: RAM size, UFS LUN wiring,
  PBL stub loading, boot-mode properties
- `include/hw/arm/sm8250.h`
- `hw/ufs/ufs-sysbus.c` (backport-style wrapper) or
  `hw/ufs/qcom-ufshc.c`; `hw/ufs/Kconfig` add `UFS_SYSBUS`
- GENI UART: `hw/char/qcom-geni-uart.c` (or reuse serial core)
- RPMh/AOP stub: `hw/misc/qcom-rpmh.c` (TCS + cmd-db + QMP mbox)
- SPMI arbiter + PMIC stub: `hw/misc/qcom-spmi.c` (PON/regulator
  register file that reads back sane values)
- TLMM/GPIO stub: `hw/gpio/qcom-tlmm.c` (sparse reg file + IRQ)
- GCC/clock stub: `hw/misc/qcom-gcc.c` (PLL lock/status readback)
- PBL/EL3 stub firmware source (separate dir, e.g.
  `pc-bios/r8q/` or Droidius repo; built with aarch64 gcc, not
  shipped binaries from Samsung/Qualcomm)
- `docs/system/arm/r8q.rst`, `tests/qtest/r8q-test.c` (later)

Touch:
- `hw/arm/Kconfig`: `config SM8250` + `config R8Q` (select
  ARM_GICV3, UFS_SYSBUS, DWC3, SDHCI, GENI UART, …)
- `hw/arm/meson.build`: add sm8250.c/r8q.c under CONFIG_R8Q
  (pattern: `arm_common_ss.add(when: 'CONFIG_FSL_IMX8MP', ...)`)
- `configs/devices/aarch64-softmmu/default.mak`: nothing needed
  if Kconfig defaults on (check SBSA_REF-style opt-outs)
- `hw/usb/hcd-dwc3.c`: sysbus DWC3 exists; kona wrapper needs
  qcom glue regs (0xa600000 window) — check gadget mode support:
  ABL fastboot is gadget; QEMU DWC3 gadget support is limited,
  likely stub + host-mode first, fastboot-over-TCP later.
- `target/arm/` only if CPU model gaps (A77 feature bits:
  PAuth/LSE — r8q kernel has LSE atomics enabled; verify QEMU
  cortex-a77 ID regs vs Kryo 585, override via cpu properties).

Stub strategy, in boot-chain order (each stage's poll-loops first):
PBL stub → UFS+GPT → XBL device surface (GCC, SPMI/PMIC, TLMM,
RPMh/AOP, IMEM, QFPROM, watchdog, GENI UART) → TZ/hyp SMC/HVC
stub firmware (PSCI+SCM) → ABL surface (display FB, USB gadget,
AVB/RPMB stubs, keys) → kernel surface (SMMU bypass, PCIe stub,
SMEM/GLINK/IPCC stubs, PIL SMC success). Log every unimplemented
access; promote stubs to models only when a stage blocks on them.

## 7. Sources

- Local: `~/workspace/droidius/docs/18-r8q-real-images.md`,
  `~/workspace/droidius/targets/qemu/r8q-real-image.md`,
  boot.img DTB parse in /tmp (addresses above; binaries not copied).
- Qualcomm boot architecture / cold boot flow:
  https://docs.qualcomm.com/bundle/publicresource/topics/80-70017-4/architecture.html
  https://dragonwingdocs.qualcomm.com/System/Boot/apss-cold-boot-flow
  (PBL→XBL EL3 secure→TEE/hyp/UEFI; UEFI NS EL1; kernel NS EL1)
- Qualcomm security architecture (EL map: hyp NS EL2, TEE S-EL1,
  monitor S-EL3): https://docs.qualcomm.com/doc/80-70029-11/topic/architecture.html
- Linaro U-Boot on Qualcomm (EDK2 + LinuxLoader.efi ABL, hyp
  partition, xbl patching): https://www.linaro.org/blog/initial-u-boot-release-for-qualcomm-platforms
- TF-A on QEMU virt (secure=on, -bios BL1 BootROM, PSCI):
  https://tf-a.docs.trustedfirmware.org/en/lts-v2.8.36/plat/qemu.html
- QEMU UFS emulation (sysbus variant on master, limits):
  https://qemu.readthedocs.io/en/master/system/devices/ufs.html
  https://docs.kernel.org/_sources/scsi/ufs.rst.txt
- SM8250 GIC/MBI upstream patch:
  https://lists.openwall.net/netdev/2026/12/11/63
- SM8250 GCC binding (reg 0x100000/0x1f0000):
  https://lore.kernel.org/linux-clk/20230516105241.30091-1-krzysztof.kozlowski@linaro.org/T/
- r8q PIT/dynamic partitions:
  https://sam-burns.com/posts/linux-desktop-env-on-samsung-s20-smartphone/
  https://TWRP.me/samsung/samsunggalaxys20fe.html
- Generic Qualcomm bootchain partition list (verify vs stock):
  https://www.armgit.com/armgit/hakios-xnu-kernel/blob/main/tools/backup-partitions.py

## 8. Open questions for Augustus / next worker

1. Approve running git/build inside the cloned tree (blocker §1)?
2. PBL: open stub firmware (honest chain, EDL home) vs load XBL
   directly with faked PBL state for first bring-up?
3. Real tz/hyp binaries vs stub EL3/EL2 firmware first? (Real ones
   need auth/unlocked modelling + full SMC surface; stubs unblock
   ABL/kernel sooner.)
4. Stock firmware fetch (CSC/IMEI prefix, bandwidth) — partition
   list, PIT, xbl/abl/tz/hyp images all depend on it.
5. RAM: model full 8 GiB (host has 7.8 GiB total — needs
   overcommit/balloon or 6 GiB config for local runs)?
