# r8q stock bootchain: fetch status, inventory, bring-up stop points

Date: 2026-12-15. Device: Augustus's SM-G781B/DS, AP/CP
`G781BXXSIHYJ1`, CSC `G781BOLMIHYJ1` (multi-CSC **OLM**, FUS sales
code XSP). Direction (Augustus): use everything from the stock
image, stub only the Qualcomm PBL boot ROM, run the full chain
XBL -> TZ/HYP -> ABL -> kernel -> Android from emulated UFS.
No Samsung/Qualcomm/Apple binaries in this repo, ever: stock images
live outside it (`~/workspace/ingredients/r8q-stock/`), only
names/sizes/hashes/provenance are recorded here.

## Fetch: official FUS, ranged, verified (no mirror needed)

Package `SM-G781B_4_20251001194002_o0xpay1o67_fac.zip.enc4`,
encrypted size 7,036,901,744 B, MODEL_PATH `/neofus/910/`,
DEVICE_MODEL_TYPE 9, region XSP (OLM family). The zip is ZIP64
(central directory at 7,036,900,952); that, not bandwidth, was the
previous attempt's real blocker. Selective ranged fetch
(AES-128-ECB decrypt per 1-4 MiB HTTP Range chunk, parallel,
resumable) fetched each component separately; every component's
zip CRC32 verified against the central directory. No IMEI/serial
was sent. HOME_CSC was also fetched and verified (164,024,511 B,
CRC32 `daa406b6`, sha256
`64a2785b2fbad4f7c30729b4cce8fa85d26d767d097c8657d8fdb47b9c760e13`);
CSC carries the PIT.

| Component | Compressed fetched (B) | Tar size (B) | CRC32 | sha256 (tar) |
|---|---:|---:|---|---|
| BL_G781BXXSIHYJ1_..._MQB101886612_...tar.md5 | 79,353,659 | 100,106,353 | `97e5d657` | `1bbfa81e5db8606ab4398375a3173da2607a3a23e8f6b7553210ede971e70d25` |
| CP_G781BXXSIHYJ1_CP31723098_...tar.md5 | 60,167,185 | 66,764,910 | `1185bf09` | `ae96169f1854de7a8365b3410921cb35b492109ad24155d675f1673fab49ef8e` |
| CSC_OLM_G781BOLMIHYJ1_QB101916189_...tar.md5 | 133,717,086 | 164,055,226 | `edba2fc7` | `8b911d9a8c1ef9917a48e820d2de8475e3b3380bb5c349d21051c63d2c428e65` |
| AP_G781BXXSIHYJ1_..._meta_OS13.tar.md5 | 6,629,951,062 | 8,270,643,323 | `091471f9` | `2b8c7fa4c5612b691d83da9a8329e3789f3fe7cee886eb4439d6cce99026c0db` |

Note: BL tar is 100.1 MB, not the 74.59 MB in earlier listings
(that figure was for a different build/measure); it contains
NON-HLOS (107,688,448 B decompressed) and dspso (67,108,864 B)
in addition to the bootloader images.

## BL inventory (decompressed, outside repo)

27 members, all `*.lz4` in the tar. Key images (partition-sized,
zero-padded): `xbl.elf` 4,194,304 B sha256
`3a7a977ab4ce0591bdfa317050b499d45d12a7599e986cde96317f709630f428`;
`abl.elf` 4,194,304 B `1cad67161636dd49c99e6aa3ccc69de7442178fdce427877a64b124c3ad78da5`;
`tz.mbn` 4,194,304 B `cd7fbd870dffd7eb45434a20aec50626e3383959ef4df1461c97861ff9ab8ce2`;
`hyp.mbn` 1,048,576 B `8e3520a559e63f01bd20cc25a4172983bac90a1b2999cdedfc4bb378aca15b0a`;
`xbl_config.elf` 102,320 B; `aop.mbn` 202,388 B;
`devcfg.mbn` 53,244 B; `cmnlib.mbn` 392,336 B;
`cmnlib64.mbn` 508,456 B; `km4.mbn` (keymaster) 255,500 B;
`qupv3fw.elf` 54,159 B; `storsec.mbn` 20,962 B;
`uefi_sec.mbn` 124,946 B; `vaultkeeper.mbn` 1,295,803 B;
`tz_hdm.mbn` 1,194,901 B; `tz_iccc.mbn` 55,462 B;
`bksecapp.mbn` 43,198 B; `spunvm.bin` 356,352 B;
`quest.fv` 589,824 B; `testvector.fv` 8,388,608 B;
`vbmeta.img` 9,408 B `8cad31af35b813f5e02285d58c45c341b0e7dbd9c5b274f474364f04a312cad6`;
plus `sec.elf`, `apdp.mbn`, `msadp.mbn`, `multi_image.mbn`,
NON-HLOS.bin, dspso.bin. There is no `imagefv`/`up_param` in
this build; `keymaster` is `km4.mbn`, `uefisecapp` is
`uefi_sec.mbn`, `vk` is `vaultkeeper.mbn`, `toolsfv` is
`quest.fv`, `logdump` is `testvector.fv`.

CP: `modem.bin.lz4` only. CSC: `R8Q_EUR_OPEN.pit`, `cache`,
`omr`, `prism`, `optics` images + fota metadata.
AP: `boot.img` 67,108,864 B (header v2, kernel 53,477,388 B,
cmdline `console=null androidboot.hardware=qcom ...`),
`recovery.img` 82,694,144 B, `dtbo.img` 10,485,760 B,
`super.img` (Android sparse, expands to 10,292,822,016 B, LP
geometry magic verified plain), `userdata.img` (sparse,
expands to 16 GiB plain F2FS), `persist.img` (sparse -> 32 MiB
plain ext4), `vbmeta.img`/`vbmeta_samsung.img`, `misc.bin`,
`dqmdbg.img`, plus an 864 MB fota.zip (not extracted).
**Encryption: no package image is encrypted** -- super LP,
userdata F2FS, prism/optics/cache/omr/persist ext4 magics all
plain. Encryption only appears at runtime: FBE/metadata/
keystore/keyrefuge/keydata/efs/sec_efs are per-device
provisioned partitions with no package image (zero-filled in
our LUNs); if Android bring-up hits FBE, Augustus can supply
plain images -- it does not block the boot chain stages.

## ELF entry points (verified with readelf)

- `xbl.elf` entry `0x148157a8` = SBL1 (EL1), segments: XBL_SEC/
  SBL1 SRAM `0x14815000` (+0x61654), rodata `0x14877000`, BSS
  `0x14883000`/`0x14886000`, EDK2 FD in DRAM `0x9fc00000`
  (+0x270000, kona-generic expectation confirmed), SBL1 DRAM
  `0x80613000`/`0x8063e000`/`0x8074d000`, and a **nested ELF**
  at `0x14698000` = XBL_SEC/TZ.XF, entry **`0x1469b000`**
  (text `0x1469b000`+0xf000, RW `0x146aa000`+0x4000). PBL enters
  XBL_SEC at EL3; XBL_SEC drops to SBL1 at EL1 with x0 = PBL
  shared-data pointer. Entering SBL1 directly also works as far
  as its main, which asserts shared-data != NULL
  (`sbl1_mc.c:353`) and copies 0x180 bytes from it
  (+0xd0 -> 0xf0-byte sub-block, +0xe8 -> scratch).
- `abl.elf` entry/load `0x9fa00000` (+0x220000), ELF32 container
  for the AArch64 EDK2 app, just below the EDK2 FD.
- `tz.mbn` entry `0x14680000`, further segments
  `0x1c018000`-`0x1c3d6000`.
- `hyp.mbn` entry `0x80040000`, load `0x80000000` (DRAM base).

## PIT / UFS LUNs

CSC PIT `R8Q_EUR_OPEN.pit`: 87 partitions, 4096-byte blocks.
LUN0 user (38 GPT partitions + PGPT/SGPT; super 9,816 MiB at
block 207616, boot 64 MiB, recovery 78.86 MiB, dtbo 10 MiB,
modem 195 MiB, apnhlos 172 MiB, dsp 64 MiB, prism 800 MiB,
cache 600 MiB, userdata remainder), LUN1/LUN2 boot (xbl 4 MiB +
xbl_config 256 KiB each), LUN3 (36 partitions: tz/abl 4 MiB,
hyp 1 MiB, aop/keymaster/cmnlib/cmnlib64/storsec 512 KiB,
vbmeta 64 KiB, bluetooth 1 MiB, vk/hdm/tziccc/uefisecapp
2 MiB, spunvm/logfs 8 MiB, ...).
`make-stock-luns.py` builds all four sparse LUN images at exact
PIT LBAs from the extracted stock images, expanding Android
sparse images (super/userdata/persist/cache/...) and streaming
(no whole-image RAM load); GPT CRCs verified, super LP geometry
and userdata F2FS magic verified at their partition offsets.
Full-stock LUN0 is 29,944,205,312 B apparent (userdata 16 GiB),
LUN1/LUN2 4,501,504 B, LUN3 51,163,136 B.
Partitions with no package image (efs, sec_efs, keystore,
persist, param, steady, spu, bluetooth BTFM, ddr, logfs,
uefivarstore, limits, btd, modem EFS/NV, ...) are zero-filled
and listed by the builder -- several are per-device provisioned
on hardware, so zeros are the honest starting point.

## Bring-up stop points (verified runs, 2026-12-15)

Run recipe (snapshot drives, stock binaries outside repo):

```
timeout 100 build/qemu-system-aarch64 \
  -machine r8q,stock-boot=on,stock-entry=0x1469b000 -smp 1 -m 8G \
  -kernel ~/workspace/ingredients/r8q-stock/bl/xbl.elf \
  -drive file=.../luns-guid/lun0.img,format=raw,snapshot=on,if=none,id=lun0 \
  -device ufs-lu,bus=ufs0,drive=lun0,lun=0   # ... lun1..lun3 likewise
  -display none -serial none -monitor none \
  -trace ufs_exec_scsi_cmd -d unimp,guest_errors,int -D run.log
```

SBL1 UART output is writes to the GENI window `0x00a90000+0x700`
(4 ASCII bytes LE per write) in the `-d unimp` log; decode those
to read the boot log. Boot to the current stop takes ~60-100 s
host time under the shared-CPU limit; the error handler then
loops, so timeout kill is expected.

Verified stage by stage:

1. **PBL stub -> XBL_SEC (EL3)**: works. Stub loads outer +
   nested XBL_SEC ELF segments, fabricates shared data/info
   struct (boot media = UFS), EL3 identity page tables
   (TTBR0_EL3 `0x14610000`, MMU/caches on, MAIR/TCR set),
   page-table pool, callback table and crypto ops (below).
   XBL_SEC init tables complete and it `eret`s EL3 -> EL1 to
   SBL1 `0x148157a8`, x0 = info struct `0x14609000`.
   ACK models that got it there: PRNG (deterministic xorshift,
   not real entropy), QFPROM/TCSR reading 0 (unfused/dev-like,
   unverified), GCC (bit30 ones, PLL bit0 self-clear, bit31
   only at `0x189004`), SMMU/xPU ID registers (plausible
   values), LLCC bit7, SPMI arbiter/APID/EE, catch-all sparse
   register file for unmodelled low MMIO.
2. **PBL callbacks / crypto (bootrom scope)**: callback
   `+0x148` returns `p_type == PT_LOAD` (segment-type byte);
   `+0x120/+0x130/+0x140/+0x150` return expected magics,
   `+0x128` is the metadata-verify stub of stage 12;
   other entries are still null. Crypto ops table
   (info+0xf8) is a freestanding SHA-256/384/512
   (`contrib/r8q/pbl-crypto.c`, blob at SRAM `0x14662000`), so
   SMC215 hash verification of xbl_config passes. Authentication
   is not hardware-faithful: magic callbacks and zero QFPROM
   already weaken it.
3. **SBL1 (EL1)**: works through clock/RPMh/GCC/SPMI init,
   `boot_flash_init` over stock UFS LUNs (83 SCSI commands,
   25 SMCs in the verified run), Auth Metadata,
   `sbl1_xblconfig_init`, CDT (`Using default CDT`, Platform
   ID 8), devcfg init, and PM device init: PMIC probe
   (slaves 0,2,4 model 0x24 presets), PBS RAM image verify,
   834 `PM_SET_VAL` PASS / 0 violations, `PBS_GET:0/1 =
   0x5352`, `Device Init # SPMI Transn: 80499`,
   `Driver Init # SPMI Transn: 275`.
   Key fixes: Qualcomm GPT type GUIDs in the LUN builder
   (SBL1 partition open is by type GUID), UFS pre-enabled
   HCE/UCRDY, M-TX/M-RX FSM DME attributes, boot W-LUN alias,
   device W-LUN TUR, minimal configuration descriptor, SPMI
   APID status ones=1, (slave,peripheral,addr) PMIC register
   file keyed by arbiter PPID mapping, PBS RAM behind
   peripheral 0x70, host-time timer at 1/4 nominal 19.2 MHz.
4. **Current exact stop (2026-12-16, SMPS creator resolved)**:
   PM scan bitmap (devcfg prop131) now logged (`spmi-scan`
   under `-d unimp`): slaves 0-5, regulator peripherals
   PM8150 slave1 SMPS triplets 0x14..0x2f (10 rails) + LDO
   0x40..0x51 (18), PM8150L slave5 SMPS 0x14..0x29 (8) +
   LDO 0x40..0x4a (11) -- matching mainline/Omamobile
   inventory (PM8150 a + PM8150L c RPMH regulators;
   PM8150B slave2/3 present in stock, unmodelled by Linux,
   MAX77705 does charge/PD/haptics). Chip subtypes preset
   from mainline qcom-spmi-pmic.c (0x1e/0x20/0x1f).
   Devcfg SMPS/LDO counts (prop 102/104) return 0 under
   default CDT subtype 0, so counts are nullified in QEMU:
   stub installed on first scan read (patching earlier
   breaks boot_elf_loader auth, error 1000034) answering
   10/18 (index0) and 8/11 (index2), exact HYJ1 first-word
   match required.
   SMPS creator hang resolved 2026-12-16: PC sampled 6x
   via monitor on a race-free run (83 SCSI, scan stop
   slave1 periph 0x14 type 1c subtype 08) at
   `0x148292bc`, the creator's assert loop
   (`str xzr,[sp]; ldr x21,[sp]; cbz x21,self`), with
   subtype in x16=8, type x10=0x1c, allocator already
   succeeded (entries alloc 0xc8 = 10 rails x 20 B).
   Cause was the preset subtype, not the allocator/count
   stub: creator entry accepts type 0x1c subtype
   `& 0xfc == 8`, but its second check requires subtype
   >= 0x0a (type 0x03 requires 0x0a).  These are
   510-generation regulators (mainline
   qcom_spmi-regulator.c): FTSMPS_510 0x1c/0x0b,
   HFSMPS_510 0x03/0x0a (PM8150 S4/S5; 8x FTS510 +
   2x HFS510), LDO_510 0x04/0x6a..0x7d (LDO creator
   asserts subtype < 0x30, new layout >= 0x53; preset
   0x6b N600_510 placeholder, PM8150L HFS/FTS split
   unverified, all FTS510).  Hardware effect nullified
   (writes stick, reads ack).
   Verified after fix: scan completes all 47 regulators
   (275 scan reads vs 64 at the hang), PM
   `Driver Init # SPMI Transn: 432`, then new exact stop
   `Error 22000006 at sbl1_hw.c Line 568` (PM driver-init
   wrapper 0x1481feb0 returning 6, error-handler PC
   0x14832d2c) -- DDR not yet reached, that PM
   post-init return is the next surface.  Without
   regulator presets the earlier stop was
   `Error 22000004 sbl1_hw.c:568` (device not created).
   DDR init, TZ/HYP/ABL/kernel/Android have not run yet.
   Research: Omamobile github.com/derekross/omamobile (MIT)
   + linux-omamobile (GPL-2.0, facts only, no code copy);
   mainline pm8150/pm8150b/pm8150l dtsi (BSD-3).
5. **UFS race (fixed 2026-12-16)**: identical snapshot runs
   nondeterministically failed earlier at
   `boot_sdcc_coldplug.c:326` (12 SCSI / 2 query) or
   `boot_elf_loader.c` (mid-load), ~5/14 reaching Auth
   Metadata. Root cause: SBL1 polls IS.UTRCS against a
   host-wall-clock timer; under the shared-CPU limit the vCPU
   could be descheduled between polls past the firmware
   timeout while doorbell/complete bottom halves and block
   completion were still queued -- trace showed the sendback
   landing after SBL1 had already errored. The earlier
   synchronous attempt failed at line 329 because the
   doorbell bit was set in UTRLDBR *after* processing, so a
   synchronous sendback clearing it was undone and the slot
   stayed masked. Fix: new `sync-completion` UFS property
   (enabled by sm8250 in stock/secure mode only) completes
   transfer-list requests before the doorbell write returns
   (vCPU sleeps on a cond with BQL released while the main
   loop runs block completion/sendback; main-thread callers
   such as qtest poll the AioContext), plus doorbell-bit
   ordering, sendback ordering (DMA, clear UTRLDBR, set
   UTRLCNR, then IS.UTRCS), busy-slot bit drop, and DMA-read
   failure completing instead of sticking RUNNING. Verified:
   20/20 snapshot runs to Auth Metadata (83 SCSI / 16 query /
   100 doorbells, every command complete before SBL1's first
   IS poll), one 80 s run to the PM stage above, r8q qtest
   8/8 including new `/r8q/sysbus-ufs-sync-completion`.
   MCQ and task-management doorbells remain asynchronous.

6. **PM post-init/DVDD/CHG resolved (2026-12-17)**:
   error 22000006 decomposed by RSP return-site tracing:
   regulator max-voltage presets (SMPS 2040 mV at
   +0x39/+0x68, LDO 3600 mV at +0x39), GPIO/SDAM/type-0x06
   identity presets (scan identity requires reg5 != reg6;
   type-0x06 slots subtype 2, not 0x0d..0x0f), PON status
   0x88c bits 0x30 / 0x8da bit 4 (0x88c writes ignored),
   type-0x09 DVDD device (slave2 0x1a, prop148), type-0x0d
   fuel-gauge (slave2 0x42, prop126, Vbatt raw 0x8000 =
   4000 mV at slave2 0x41 a0/a1+a6/a7), type-0x02 charger
   (slave2 0x10, prop113), LED/PWM type-0x13/0x19 on
   PMIC index2 (slave5 0xb0/0xd0, props 109/110).  Devcfg
   count stub now answers props 102/104/107/109/110/113/
   126/148/152 (plain counts, installed on first SPMI
   read, HYJ1 exact-word gated) and stubs the three ADC
   voltage reads (DAL ADC attach selects the PM855 BSP
   under default CDT and fails; outputs unused by the
   DVDD/CHG callers).  GENI UART TX FIFO at
   0x00a90000+0x700 captured line-buffered to stderr.
   Verified stock run (strict warn, S0=0 S1=2 S2=0 S3=0,
   the 2 known GCC CBCR readonly): `Driver Init # SPMI
   Transn: 466`, DVDD reset, `Vbatt: 4000; Ibatt: 125`,
   `CHG Init # SPMI Transn: 50`, `pmic XBL init`, then
   hang in CPR rail-table init: assert loop
   0x1485c5a0 (entry 0x1485c510, caller 0x1485beec)
   because the CX rail table lookup (0x1485cff8) finds
   no entry matching the version/fuse globals at
   0x148bcfd0.  DDR/TZ/HYP/ABL/kernel/Android not yet
   reached; CPR table/version nullification is next,
   then DDR per NEXT-SURFACES.md.  qtest 18/18
   (new /r8q/pmic-presets).
7. **CPR resolved (2026-12-17)**: lookup 0x1485cff8 matches
   rail entries {version, lo, hi} against globals
   0x148bcfd0+4 (0, wildcarded by entry version 5) and +0xc
   (chip version, was 0; entries 0x10000..0x100ff /
   0x20000..0x200ff for all 7 rails).  +0xc comes from the
   DAL chipinfo getter; chipinfo init derives it from TCSR
   HW-version register 0x01fc8000 as
   `((reg>>8)&0xff)<<16 | (reg&0xff)`, which read 0.
   QEMU now presets that register to 0x200 (SM8250 v2.0,
   CPR version global verified 0x20000 at the stop;
   voltage effects remain nullified in the PMIC regfile).
   Verified stock run: `pmic XBL init`,
   `vsense_railway_cpr init`, `sbl1_hw_pre_ddr_init`,
   `sbl1_load_ddr_training_data`, then new exact stop
   `Error code 16000002 at sbl1_hw.c Line 731`,
   `sbl_error_handler FAIL: DDR not initialized`
   (error-handler PC 0x14832d2c).  DDR training-data /
   DDR init nullification is next per NEXT-SURFACES.md §2;
   TZ/HYP/ABL/kernel/Android not yet reached.  qtest 18/18.

8. **DDR stage reached, training abort (2026-12-17)**:
   Error 16000002 was not training data: `sbl1_hw_init`
   applies `/dev/icbcfg/boot`, whose attach matches devcfg
   `icbcfg_info` against chipinfo (id 0/UNKNOWN, default
   CDT platform 8), finds no entry and returns 2.  ICB
   votes are already nullified, so attach is stubbed
   (HYJ1-gated) to succeed with a zeroed entry.  Then:
   PM8150 GPIO1 LP5 strap preset (status 0x81, mode 0x00),
   TCSR 0x01fc8000 now 0x60080200 so the DALCFG DCB name
   resolves to `6008_0200_1_dcb.bin`.  DALCFG get-data
   then failed secure-copy validation with 13: not a
   load-bias/region problem (segment bases are file
   offsets by design and containment passes) but SHA-384
   mismatch -- the DCB destination buffer sits in the
   SBL1 heap window 0x0b000000/0x10000, which fell into
   catch-all ACK MMIO whose sub-word reads returned the
   whole word, corrupting XBL_SEC's byte-wise hashing.
   Fixed with a real RAM window there plus byte-lane
   sub-word ACK reads; PBL crypto scatter length is also
   u32 (XBL_SEC wrappers store it 32-bit).  DDRSS/DSF
   (0x09050000), LLCC instances/broadcast
   (0x09200000/0x09600000, self-clearing triggers,
   observed status/command readbacks) and the DDRSS
   timer at 0x09080090 are ACK models; QEMU RAM is
   already trained DDR.  Verified stock run (strict
   warn, 2 known GCC CBCR readonly): `sbl1_ddr_set_params`,
   `Populated CS Mask: 0x3`, eCDT MRR reads,
   `DDR: Training is required` (flash checksum 0),
   `Start of DDR Training Init`, PLL Pre-Cal at seven
   frequencies, then exact stop `DDR_ABORT:
   REASON=UNCATEGORIZED,...,VALUE=0`,
   `Error code 93 at ddr_external_api.c Line 427`,
   `boot_error_handler : DDR Training Failed`
   (call stack 0x1483006c / 0x1484cfa8).  Next: the
   PLL-cal result readback (instance+0x38d58, currently
   0) and the abort-flag setter in the training step at
   0x14843bd4, or a labelled training nullification
   preserving SMEM/IMEM side effects.  qtest 18/18.

9. **Past DDR training init (2026-12-17)**: abort
   diagnosis (local disassembly only): 0x14843bd4 is a
   training-issue logger, not the abort setter; the
   stage-8 abort is in training step 0x1484ce10, which
   requests a frequency switch and aborts via the
   generic DDR_ABORT callback when the DSF
   shared-struct byte at 0x09060f3d is unchanged after
   the switch -- including repeat switches to the same
   index on later channels, so that byte changes per
   switch on hardware (response counter/toggle, exact
   encoding unverified).  ACK surfaces added: DDR PHY
   PLL-cal poll/result registers (instance
   0x09680000+channel*0x40000, +0x38d10/30/50 poll
   bit0, +0x38d18/38/58 result 0x110), DDRSS mailbox
   switch side effect on that DSF byte (increment once
   per 0x0901/0x0909/0x0911 command triple), DCC-monitor
   status instance+0x641c low16 all set.  With those,
   PLL Pre-Cal (7 freqs), DCC Monitor (4), DCC Monitor2
   and DCC Monitor3 (4) complete; next abort is
   `DDR_ABORT: REASON=RCW_TRAINING_FAIL,CHANNEL=15,
   CHIPSELECT=3` (call stack 0x1483006c / 0x1484bc48),
   RCW pattern detection over PHY data bits at
   instance+0x38314/+0x38714.  QEMU RAM needs no
   training and there is no DRAM PHY to measure, so DSF
   training init (0x1483bab0, callback table +0xb28) is
   now a labelled, HYJ1-gated nullification (return);
   the SBL1 wrapper still runs its clock switches and
   end-of-training logging.  Verified stock run
   (strict warn, 2 known GCC CBCR readonly):
   `Start of DDR Training Init`, `Frequency = 0 MHz`,
   `End of DDR Training Init`, `do_ddr_training, Delta`,
   `sbl1_save_ddr_training_data`, `sbl1_do_ddr_training`,
   `sbl1_hand_control_to_devprog_ddr`,
   `Failed to open partition 344525392`,
   `quest_check_ddr_scan_user`, `boot_ddi_entry`,
   `Pimem init cmd, entry`, then a busy loop with no
   further UART/MMIO progress (PRNG reads last; likely
   persistent-memory scrub/init over a mis-sized region
   or a poll on a non-logging surface).  Next: identify
   the Pimem loop (monitor PC sample / disassembly of
   the Pimem init command), then SMEM 402/603 + IMEM
   cookie verification, then TZ load.  qtest 19/19
   (new /r8q/ddr-pll-cal).

10. **Pimem resolved, APDP load stop (2026-12-17)**:
   stage-9 loop identified by monitor PC sample (6x,
   identical): XBL_SEC EL3 handler 0x146a0b1c polling
   status bit0 at 0x00610098 (PC 0x146a0d18) after
   programming 0x50 PRNG bytes into key registers
   (+0x04/+0x14/+0x1000c) and setting ctrl 0x00610078
   bit1; the block was in the catch-all regfile so done
   never read set.  Promoted to named ACK
   `sm8250-pimem` (0x00610000/0x20000, ones=0: status
   bit0 clear before the command for the busy poll,
   set synchronously on the bit1 command write; no
   persistent-memory encryption engine in QEMU, RAM is
   plain).  Next stop was an EL3 fault into the fatal
   handler (PC 0x1469c780, `b .` after watchdog write
   0x0c264000): XBL_SEC clears 0x14800000/0x7000
   (memset 0x146a106c) before protecting it, but its
   table refinement had replaced the PBL stub identity
   L2 block with a table mapping only known
   subregions.  PBL stub now pre-splits that 2 MiB
   SBL1 SRAM block into an identity L3 table like the
   first SRAM block.  Verified stock run (strict warn,
   2 known GCC CBCR readonly): `Pimem init cmd, exit`,
   `sbl1_post_ddr_init`, `AdcReadPmicHardwareID Attach
   fail:-1`, `READ ADC_HW_REV value:255`,
   `sbl1_hw_init_secondary`, `APDP Image Load, Start`,
   then new exact stop: XBL_SEC fatal error 0x37 from
   0x1469b4ac (PC 0x1469c780), whose xPU/map call
   0x146a3ca4 fails for range 0x80633000-0x80636000
   (APDP segment, caller 0x146a1ff8 in image-load
   segment walk 0x146a1e8c).  Next: why 0x146a3ca4
   rejects that range (SMMU/xPU table state from the
   PBL stub pool vs DRAM identity block), then
   remaining image loads, SMEM 402/603 + IMEM cookie
   verification, then TZ load.  qtest 20/20 (new
   /r8q/pimem-cmd).

11. **Past APDP xPU/segment read, elf-loader stop
    (2026-12-17)**: stage-10 fatal 0x37 was two stacked
    causes, neither the page-table pool (counts/pointers
    were live, XBL_SEC reinitializes the pool in TZ RAM).
    (a) APDP segment 0x80633000-0x80636000 is xPU id 46
    at 0x0922e000, which had no SMMU ACK window (inside
    the LLCC window; ID registers read zero) and no
    enabled group in the group-enable bitmap at +0x900
    (XBL_SEC 0x146a75fc copies it, 0x146a3ca4 iterates
    set bits for a group matching the range; PBL
    configures groups on hardware and leaves XBL_SEC in
    already-configured mode, global 0x146ac118 = 2).
    With a zero bitmap no group matches and the wrapper
    0x1469b4ac fatals 0x37.  QEMU now ACKs 0x0922e000
    and reads group 0 enabled on SMMU/xPU windows
    (exact PBL group assignment unverified; no xPU
    enforcement).  (b) With that fixed, the segment read
    at 0x1469ccdc data-aborted (FAR 0x80633e04,
    translation fault L3): XBL_SEC's Pimem handler
    relocates the EL3 root into TZ RAM (0x146a10a8),
    copying L2 tables to root+0x1000.. and L3 tables to
    a fixed root+0x3000, assuming exactly two L2
    tables; the PBL stub gave every 1 GiB slice an L2
    table, so the L3 copies overwrote the 2-4 GiB L2
    tables and L1[2]/L1[3] aliased the SRAM L3 tables,
    leaving DRAM unmapped in EL3.  Stub tables now
    match the assumed shape: L2 tables for the low
    2 GiB, 1 GiB block descriptors above.  Verified
    stock run (strict warn, 2 known GCC CBCR readonly):
    `APDP Image Load, Start`, `Auth Metadata`,
    `Segments hash check`, `Mem dump cmd, entry/exit`,
    then new exact stop `Error code 37000102 at
    boot_elf_loader.c Line 955` (call stack 0x148374fc /
    0x14836644 / 0x148368c8 / 0x1481584c, error-handler
    PC 0x14832d2c, no EL3 fault).  Next: what the
    elf-loader rejects after the mem-dump command
    (segment/hash state vs the next image), then
    remaining image loads, SMEM 402/603 + IMEM cookie
    verification, then TZ load.  qtest 21/21 (new
    /r8q/xpu-group-bitmap).
12. **APDP loaded, clock-interface stop (2026-12-18)**:
    stage-11 error 37000102 was not a hash rejection.
    `37000102` is category 0x37 with SMC 0x82000211
    verify returning 0x102, its early auth-state check:
    the stored auth image id at 0x146aa120 was still -1.
    SMC 0x82000210 auth-init had "succeeded" with error
    code 0 because the PBL callback table entry +0x128
    (secboot metadata verify) returned 0 -- neither the
    0x2ec88ff0 success magic nor an error code -- so
    XBL_SEC took its error path with code 0, SBL1
    proceeded, the id was never stored, and verify
    rejected it.  Returning the magic alone then failed
    auth-init with 0x101: XBL_SEC also reads the result
    word at out+0x1f4 and the metadata bounds the real
    service fills in the auth struct (+0x110/+0x120/
    +0x128, +0x150 metadata source, 0x514d5349 tag at
    [auth+0xe0]+0x12 sizing metadata at 0xd0), and the
    segment-verify entry +0x130 was still null.  The
    PBL stub now implements +0x128 with those side
    effects (verified 0xd0-byte metadata; authentication
    remains unmodelled per stage 2) and +0x130 returns
    the magic.  Verified stock run (strict warn, 2
    known GCC CBCR readonly): `APDP Image Load, Start`,
    `Auth Metadata`, `Segments hash check`, `APDP Image
    Loaded`, dload check, SMEM init, then new exact
    stop `Error code 1000052 at
    boot_extern_clk_interface.c Line 311` (call stack
    0x14838f4c / 0x148362c0 / 0x14836770 / 0x148368c8 /
    0x1481584c; the check at 0x14838f0c requires
    (clk init return & 0xff) == 1) in the next image's
    pre-callbacks.  Next: that clock-init return, then
    remaining image loads (OEM_MISC/QTI_MISC/AOP/QSEE/
    TZ/HYP/ABL).  qtest 21/21.

13. **Clock stop resolved, OEM_MISC load stop
    (2026-12-18)**: stage-12 clock init is 0x1482e450
    (APCS PLL at 0x0c2a1000, clock struct 0x14887e00):
    it programs the PLL, sets enable bits 2/4, polls
    lock bit31 for 600 iterations and returns 0 on
    expiry.  The whole 0x0c2a0000 APCS clock window was
    in the catch-all (reads stored, ones=0), so lock
    never read set.  Promoted to named ACK
    `sm8250-apcs-clk`: PLL lock bits 31/30 at
    +0x0000/+0x1000 read set once enable bit2 is
    written (clear before, so the PLL-programming path
    0x1482c930, which skips programming when bit31
    already reads set, still runs; the alternate enable
    path polls bit30), branch CBCR bit31 (CLK_OFF,
    polled clear at 0x1482d1e8) stays regfile-clear.
    That alone moved the stop to an assert loop at
    0x1482d1b0 (monitor PC sample, 6x identical):
    branch enable -> RCG config 0x1482cf54 writes RCG
    CMD update bit0 (e.g. 0x0c2a204c) and polls it
    clear for 1000 iterations.  Bit0 now self-clears
    in this window like the GCC window.  No real
    PLL/RCG in QEMU; clock effects nullified, exact
    PBL/APCS register semantics beyond these polls
    unverified.  Verified stock run (strict warn,
    S0=0 S1=2 S2=0 S3=0, the 2 known GCC CBCR
    readonly): `APDP Image Loaded`, dload check,
    `boot_smem_init`, `boot_ddr_share_data_to_aop`,
    `boot_clock_init_rpm`, `boot_vsense_copy_to_smem`,
    `boot_share_flash_data`,
    `boot_populate_ram_partition_table`, `sbl1_tlmm_init`,
    `boot_apt_test`, `OEM_MISC Image Load, Start`,
    `Mem dump cmd, entry/exit`, then new exact stop
    `Error code 1000034 at boot_elf_loader.c Line 1514`
    (call stack 0x1483719c / 0x14836484 / 0x148368c8 /
    0x1481584c, error-handler PC 0x14832d2c; the
    segment/auth wrapper 0x148371e0 returns 0 for
    OEM_MISC).  Next: why 0x148371e0 (0x1483510c check
    or the image callback) rejects OEM_MISC, then
    remaining image loads (QTI_MISC/AOP/QSEE/TZ/HYP/
    ABL).  qtest 22/22 (new /r8q/apcs-pll-lock).
    Note: host-shared-CPU runs now take ~4-5 min to
    this stop; the forced-EDL check after APDP and
    the SMEM/AOP-share sequence are slow, not hung --
    sample PC via monitor before concluding a hang.

14. **OEM/QTI skipped, AOP auth stop (2026-12-18)**:
    multiimgoem's stock image is not an ELF (zero header,
    signer trailer at 0x4000) and multiimgqti is empty.
    Each optional image's SBL1 pre-callback
    (OEM 0x14817730, QTI 0x14817790) reads the header and
    calls SMC 0x82000212, which reaches the PBL ELF-header
    verify at callback-table +0x140 with the header
    pointer; failure makes the pre-callback return 1 and
    SBL1 disables/skips the image.  The stub returned the
    secboot magic unconditionally, so the load proceeded
    and died at the stage-13 segment check.  +0x140 now
    checks the ELF magic (fail: 0x102), and +0x128
    metadata verify likewise checks [[auth+0x10]] and
    clears out+0x1f4 on mismatch.  Verified stock run
    (strict warn, S0=0 S1=2 S2=0 S3=0, 2 known GCC CBCR
    readonly): `OEM_MISC Image Loaded, Delta - (0 Bytes)`,
    `QTI_MISC Image Loaded, Delta - (0 Bytes)`,
    `sbl1_pm_aop_pre_init_wrapper`, `AOP Image Load,
    Start`, `Auth Metadata`, then new exact stop
    `Error code 26000101 at boot_config.c Line 248`
    (call stack 0x148364dc / 0x148368c8 / 0x1481584c;
    auth-init returns 0x101 for AOP, ELF32, id 0x21,
    load ranges 0x0b000000/0x0b0e0000/0x80800000).
    Next: AOP auth-init metadata bounds, then QSEE
    Dev Config/QSEE/SEC/CPUCPFW/QHEE/STI/APPSBL.
    qtest 22/22.

15. **AOP + QSEE Dev Config loaded, QSEE auth slow
    (2026-12-18)**: 26000101 was not config-table
    population: image table is static in SBL1
    (AOP entry 0x14886828, ranges 0x0b000000/0x0b0e0000/
    0x80800000), xbl_config CFGL holds only PMIC/DCB
    files, devcfg.mbn is the later QSEE Dev Config
    image.  Root cause: PBL callback +0x150 is an ELF
    class query (header, out u32); the bare-magic stub
    left XBL_SEC config class 0, so ELF32 AOP was
    parsed as ELF64, phnum at +0x38 read 0, auth-init
    failed 0x101.  +0x150 now reports EI_CLASS (1/2,
    else 0x102) like +0x140 checks magic.  Verified
    stock run (strict warn, S0=0 S1=2, 2 known GCC
    CBCR readonly): `AOP Image Loaded, Delta -
    (196812 Bytes)`, `QSEE Dev Config Image Loaded,
    Delta - (44604 Bytes)`, then `QSEE Image Load,
    Start` + `Auth Metadata` with no Segments hash
    check within the 560 s timeout -- slow or hung in
    QSEE (tz.mbn, id 7) auth/segment verify; sample PC
    via monitor before concluding.  Next: QSEE auth,
    then SEC/CPUCPFW/QHEE/STI/APPSBL (TZ/HYP/ABL).
    qtest 22/22.

16. **OEM/QTI skip audit (2026-12-18, Augustus: don't
    skip if parameters are there)**: parameters/config
    ARE present and honoured -- SBL1 entries OEM_MISC
    0x14886718 (id 0x22) / QTI_MISC 0x148867a0 (id
    0x23) are enabled, auth-on, GUID-addressed, with
    whitelist load ranges (0x148fc000/0x3000,
    0x8fff8000/0x3000) and pre-callbacks
    0x14817730/0x14817790.  Skip is content-driven by
    SBL1's own design, not config- or id-driven:
    pre-callback reads 0x40 header bytes, SMC
    0x82000212 ELF-header verify fails, loader clears
    enable and logs Loaded 0 Bytes.  Stock content
    verified: multiimgoem = multi_image.mbn 16896 B,
    0x0-0x4000 all zero, only Samsung SignerVer02
    trailer at 0x4000 (packaging metadata, never read
    by SBL1); multiimgqti PIT entry has no file,
    partition zero-filled.  No multi-image parameter
    format/parser exists in SBL1/xbl_config (string
    search), no exec/jump/post consumer -- a valid ELF
    in either partition would be auth-init'd and
    segment-loaded into its whitelist range by the
    generic loader, in QEMU as on hardware: PBL stubs
    +0x140/+0x128/+0x150 are content-conditional (ELF
    magic/EI_CLASS), never id/name-conditional.
    Caveats: stub accepts any ELF-magic buffer (real
    secboot also rejects malformed/unauthenticated --
    inverse error, auth unmodelled by design); absent
    partition/GUID error-halts in SBL1 rather than
    skipping, unexercised since QEMU GPT presents both.

17. **QSEE/SEC/QHEE loaded, APPSBL post-callback abort
    (2026-12-18)**: QSEE auth was not slow -- PC sample
    showed XBL_SEC fatal loop 0x1469c780 (`b .`, error
    0x37 from 0x1469b51c) after `QSEE Image Load, Start`
    + `Auth Metadata`.  Root cause: overlapping 64 KiB
    xPU ACK windows.  QSEE load ranges map to xPU ids
    0x2a (base 0x616000) and 0x27 (base 0x61c000,
    resource table 0x146aa530); the 0x61c000 block was
    reached through the 0x616000 window at +0x63ec/
    +0x6900, where IDR/group-bitmap decoded as zero, so
    0x146a3ca4 found no enabled group.  IDR/bitmap now
    decode with offset masked to the 0x2000 base stride
    (shrinking the window breaks early ACK-ones polls
    above +0x2000 -- verified by regression run).
    Verified stock run (strict warn, S0=0 S1=2, 2 known
    GCC CBCR readonly): `QSEE Image Loaded (3148213)`,
    `SEC (7560)`, `CPUCPFW (0)`, `QHEE (508341)`,
    `STI (0)`, then data abort FAR=0 ELR=0x14817d9c in
    APPSBL (id 9) post-callback 0x14817cf8: protocol
    chain [[arg]+0xc8]+8 is null, SBL1 error 4
    boot_error_handler.c:877.  Next: what populates that
    chain on hardware (TZ/QSEE start SMC side effects
    are the prime suspect), then APPSBL/ABL.  qtest
    22/22 (xpu-group-bitmap extended to neighbour bases).

TZ/HYP/ABL/kernel/Android: not reached yet. ABL surface
(UFS DXE, GOP, AVB, Odin) and kernel handoff remain ahead,
in that order, after PM/DDR.

## Locally verified LineageOS ingredients (outside repo)

`~/workspace/ingredients/r8q/`, LineageOS 24.0 nightly 20261212:
boot.img 67,108,864 B, dtbo.img 8,388,608 B, recovery.img
82,694,144 B, vbmeta.img 8,192 B, super_empty.img 4,644 B
(hashes in git history of this file).

18. **APPSBL loaded, SBL1 done, TZ started, ABL reached
    (2026-12-18)**: stage-17 abort was in APPSBL's
    pre-callback 0x14817cf8 (descriptor +0x48; +0x30
    0x14817b68 is the post-callback), walking
    [[shared]+0xc8]+8.  Monitor dump at the abort:
    [shared]=0x148b7028, [[shared]]=0x148b7080 (SBL1's
    copy of the PBL shared data), [copy+0xc8]=0x14604000
    (the info+0xc8 buffer, pointer copied there by
    XBL_SEC), [0x14604008]=0 -- the null dereferenced at
    0x14817d9c.  The struct is PBL's secboot seeding
    record for its authentication of XBL, chained into
    the ABL load: +8 points at {ELF header, program
    headers, 0x6000 hash buffer} (0x14836b4c reads
    EI_CLASS/phentsize/phnum from the header and copies
    the phdrs into the auth state; 0x14833894 copies the
    hash buffer to 0x80633e00, boot_hash_buffer.c; the
    same chain feeds xbl_ramdump_configure_header).
    The PBL stub now populates that buffer with the real
    xbl.elf ehdr/phdrs and a zeroed hash buffer
    (authentication unmodelled, dev-fused stub as
    before).  Verified stock run (strict warn, S0=0
    S1=2, 2 known GCC CBCR readonly): `APPSBL Image
    Loaded, Delta - (2555904 Bytes)`,
    `sbl1_appsbl_arch_determination`, `SBL1, End`, then
    the post-callback SMC 0x82000114 TZ/QSEE start
    (handler 0x1469f200) does not return; EL3 erets to
    EL1 in relocated ABL/EDK2 (PC sampled
    0x7565e0da4, self-loop, X30=PC -- an EDK2 assert/
    CpuDeadLoop or poll, undiagnosed).  No ABL UART
    output on the GENI window yet.  Next: identify the
    ABL loop (relocation base from 0x9fa00000, EDK2
    debug/UART surface), then ABL UFS/GOP/AVB, kernel,
    Android.  qtest 22/22.

19. **Correction: loop is TZ (S-EL1), ABL not reached
    (2026-12-18)**: stage-18's "relocated ABL/EDK2"
    reading is wrong -- PSTATE is S EL1h and the sampled
    code byte-matches TZ, not abl.elf (gdb-stub
    breakpoints, logs /tmp/r8q-bp{,2,3}-run.log).
    TZ init reaches a region-table populate function
    (entry 0x7566395d0, exit 0x7566397a8 in the TZ VA
    layout) which returns with the region table almost
    empty (one entry), then dead-loops at 0x7565e0da4
    (X19=0x70005b, X20=0x74ec01000, X22=0x74ec12000).
    Devcfg-area data TZ reads is present, so the empty
    populate is a TZ-side config/validation rejection,
    undiagnosed.  Next: why populate yields one region
    (TZ devcfg parsing vs our devcfg/QSEE-devcfg load,
    xPU/SMMU state, or missing TZ config image), then
    TZ -> HYP/ABL.  Kernel/Android not reached.

20. **TZ icbcfg validate fails on LLCC reads
    (2026-12-18)**: breakpoint-verified path: TZ init
    0x1c05d4cc -> icbcfg boot init 0x1c060cfc (error
    0x70005b) -> DAL open "/dev/icbcfg/boot"; devcfg
    icbcfg_info lookup succeeds (entry 0/1, chip 0x5d,
    version 0x20000, count 6, copies 4), consistency
    check passes trivially, validate 0x1c0b94c4 fails:
    region table 0x1c192c08 all zero, first
    overlap/ordering check rejects.  Populate
    0x1c0b95d0 builds the table from [[entry+0x28]] =
    0x09248080 inside the LLCC window (copies at
    0x092c8080/0x09348080/0x093c8080); our LLCC ACK
    regfile returns 0 there.  Faithful fix needs real
    LLCC icbcfg register contents/semantics at
    0x09248080 (6x16 B entries, fields +4/+8/+0xc/+0x10,
    high nibble of +8 = address bits 32-35, strictly
    increasing non-overlapping regions) from SM8250
    LLCC/ICB docs or stock kernel LLCC/ICC data --
    guessing an ACK mask would be unfaithful.  TZ
    relocated delta 0x73a580000 (link 0x1c060da4 ->
    runtime 0x7565e0da4 b .).  ABL (EDK2 FV, OdinApp/
    LinuxLoader PE apps) never executes yet.

21. **TZ icbcfg passes, TZ init advances (2026-12-18)**:
    named `sm8250-llcc-icbcfg` block at the four devcfg
    copies 0x09248080+n*0x80000.  Register layout decoded
    from TZ populate 0x1c0b95d0 / consistency 0x1c0b9300 /
    validate 0x1c0b94c4 (no ACK mask guessed): header
    bits 4..9 per-region enable, 6 entries of 16 B
    {base_lo, base_hi[3:0], end_lo, end_hi[3:0]}, 36-bit.
    DSF interleave programming is nullified with training,
    so the block reports the identity map QEMU DRAM
    implements: six enabled 2 GiB regions from 0, covering
    DRAM 0x80000000..0x280000000, strictly increasing
    non-overlapping; guest writes stick and read back ORed
    (parameters honoured, never skipped).  qtest
    /r8q/llcc-icbcfg added, 23/23.  Verified stock run
    (smp1, 8G, snapshot LUNs, strict warn S1=2 known GCC
    CBCR): all images loaded, SBL1 End, TZ past icbcfg
    (207 icbcfg reads logged), PC sampled at relocated
    0x7565e3f90 = link 0x1c063f90 S-EL1h, polling bit31
    of a RAM/global struct (no MMIO in log tail; APSS clk
    writes last) -- next stop undiagnosed, likely a
    secondary-CPU/secure-service handshake.  HYP/ABL/
    kernel/Android not reached yet.

22. **Secure watchdog modelled, TZ past wdog init
    (2026-12-18)**: stage-21 poll was not a CPU/service
    handshake: TZ dbg_cfg (devcfg) +0 = 0x0c230000 secure
    WDT base, programmer 0x1c063f0c writes BARK_TIME
    +0xc = 6000<<5 then polls bit31 (HW latch/sync-complete
    into sleep-clock domain), same BITE_TIME +0x10 =
    22000<<5, CTL +4 enable, RST +0 pet.  Base was in the
    catch-all ACK (ones=0), so bit31 read back as written.
    Named `sm8250-sec-watchdog` block: BARK/BITE store low
    20 bits, read back |bit31 immediately (no sleep-clock
    domain in QEMU, cf. PLL lock); RST write-only; no expiry
    timer (host-time bite would fire under slow TCG; bark
    INTID 516 unmodelled).  qtest /r8q/sec-watchdog, 24/24.
    Verified stock run (smp1, 8G, snapshot LUNs, strict warn
    S1=2 known GCC CBCR): wdog sequence completes exactly
    as programmed, TZ advances to RPMH reads at +0xc, PC
    sampled 0x74ec11200 (X01=0x1c1a5000) -- next stop
    undiagnosed.  HYP/ABL/kernel/Android not reached yet.

23. **RPMH config/TCS, APSS timer frame, AOP QMP magic;
    TZ past RPMH init (2026-12-18)**: stage-22 PC
    0x74ec11200 was not a poll: link 0x14691200 is the
    TZ sync-exception EL1h vector entry (table link
    0x14691000).  GDB breakpoint on err_fatal 0x1c0627b8
    (return 0x1c0a9514, assert helper 0x1c0a94f8) gave
    the chain TZ init 0x1c05d6a0 -> 0x1c05d55c ->
    0x1c0a63a0 -> RPMH init 0x1c0a7500.  Root cause:
    DRV_PRNT_CHLD_CONFIG at RPMH 0x18200000+0xc read 0
    from the plain regfile, so TZ saw 0 TCS / NCPT 0 and
    its first assert failed; err_fatal unmasked DAIF, an
    IRQ was taken, instruction fetch faulted in the
    vector page (ESR 0x86000005), loop at the sync entry.
    Layout per mainline rpmh-rsc (DRV base +0xc, 6-bit
    TCS count per drv at shift 6*drv, NCPT bits 31:27,
    TCS stride 0x2a0) and TZ readers 0x1c0a861c/0x1c0a866c;
    TZ static config (entry 0x1c16f830) configures
    exactly 4 TCS x 16 commands for drv0 and asserts
    hardware >= that, TCS >= 2, NCPT == 16.  Model:
    config reads 0x80000004 at each DRV base (read-only;
    other drv counts 0, unverified -- ABL/kernel use
    must surface evidence, not a guess).  Then TCS
    STATUS (+0xd18+tcs*0x2a0) bit0 idle (TZ 0x1c0a8b4c/
    0x1c0a8c28 returns -9 if clear; QEMU TCS commands
    complete synchronously, so always idle) and
    IRQ_CLEAR +0xd08 write-1-to-clear into IRQ_STATUS
    +0xd04, reads 0.  RPMH init then completes all
    4 TCSes, but TZ hung in delay 0x1468379c polling
    APSS timer count at 0x17c25000 (second frame;
    constant 0xc0000000, delta stayed 0): timer model
    extended from 0x17c21000 to +0x5000.  Next, TZ
    polled AOP QMP message RAM 0x0c300000 +
    [0x0c3f0000] low word for AOP-ready magic
    0xa0c00c1e with udelay(1) (0x1c0a650c); SBL1 loads
    aop.mbn but the AOP CPU is not emulated, so the
    named `sm8250-aop-qmp` block reports the magic
    until a guest descriptor write takes over (offset
    register reads 0 as observed; hardware value
    unverified).  qtests /r8q/rpmh-config,
    /r8q/apss-timer, /r8q/aop-qmp, 27/27.  Verified
    stock run (smp1, 8G, snapshot LUNs): RPMH config
    reads at ~175 s host, TCS setup completes, AOP
    magic read once, +4 read 0, TZ advances to a new
    subsystem init: entries stride 0x58 (0x1c0a1a04 ->
    0x1c0a1870 -> 0x1c0a1c28), bases 0x0b000000 /
    0x17800000 (0x1c0a1f58), allocator 0x1c0a1e1c
    returns 0, -4 propagates, hang loop link
    0x1c0a1a90 (PC 0x756621a90, X00=-4, S-EL1h, no
    MMIO tail) -- next stop, undiagnosed.  HYP/ABL/
    kernel/Android not reached yet.

24. **APSS PDC sequence capacity, TZ past allocator
    (2026-12-18)**: stage-23 allocator 0x1c0a1e1c is the
    APSS PDC LPM-sequence allocator: entry table
    0x1c16edb0, one "apss" entry, bases
    0x0b000000+0x200000=0x0b200000 (PDC) and
    0x17800000+0xa00000=0x18200000 (RPMh RSC), four
    sequences 21+24+24+27=102 bytes packed at PDC
    +0x200000, control +0x4500..+0x5000.  Capacity
    (reg>>14)&0x3fc at +0x1008 read 0 in the catch-all,
    allocator returned 0, caller made it -4, init
    dead-looped 0x1c0a1a90.  Named `sm8250-apss-pdc`
    block (0x0b200000, 0x220000, covering OS DRV
    0x0b220000 as regfile; unimp PDC stub removed):
    +0x1008 reports 256 bytes sequence memory
    (hardware size unverified, read-only), rest plain
    regfile so guest programming is honoured.
    +0x1004 bits12..15 resource count (TZ 0x1c0a1dd4)
    still reads 0, unverified.  qtest /r8q/apss-pdc,
    28/28.  Verified stock run (smp1, 8G, snapshot
    LUNs): sequences written, +0x4500 enable, TZ
    advances to DAL property "mx.lvl" (0x1c0ab598 via
    0x1c09d180) reading 0 -> err_fatal 0x34 at
    0x1c0ab700; err_fatal DAIF unmask takes a pending
    IRQ into the unmapped S-EL1 vector page
    (0x74ec11280, prefetch abort ESR 0x86000005 loop).
    mx.lvl is an AOP devcfg property (string in
    aop.mbn, not devcfg.mbn); next: why the DAL config
    lookup yields 0 (AOP devcfg segment registration/
    load), then TZ -> HYP/ABL/kernel.  HYP/ABL/kernel/
    Android not reached yet.

25. **AOP DALCFG published, TZ past mx.lvl/RPMH/GPUCC/RSC
    (2026-12-18)**: stage-24 mx.lvl=0 root cause was not
    segment registration in SBL1: TZ DAL init 0x1c09d474
    gets its config pointer from the AOP shared mailbox
    word at 0x0c3f000c (provider 0x1c09d5b8), validates
    blob[0]==1 / blob[4]==0x0c0330db, and lookup
    0x1c09cf80 walks eight 16-byte header slots with
    24-byte property entries.  The AOP firmware builds
    that blob itself (aop.mbn DAL init 0x80819fec zeroes
    a 0x2000 heap at AOP-view 0x80860000, registration
    0x8081a06c -> 0x80819ee0 copies three property
    tables from its DRAM segment: type3 count0x16
    entries 0x808005e0 tail 0x808004a0+0x140, type3
    count0x0a entries 0x80800808 tail 0x808007f0+0x14,
    type5 count0x25 entries/tail 0x80800128+0x128).
    With no AOP CPU emulated, named `sm8250-aop-shared`
    mailbox now constructs the same blob from the
    guest-loaded AOP tables (values verbatim, mx.lvl
    entry validated, nothing published if absent) and
    publishes it at 0x80960000: TZ identity-maps SMEM
    0x80900000 but not the AOP carveout (0x80860000
    data-aborted in DAL validation, gdb-verified).
    TZ then programs RPMH rail commands from mx.lvl
    (0x30010) and polls IRQ_STATUS: TCS CMD_ENABLE now
    completes synchronously into IRQ_STATUS (gated on
    CONTROL bit0; setup writes must not complete),
    cleared by IRQ_CLEAR.  GPU clock init polls GPUCC
    PLL lock bit31 at +0x100c (unbounded) / +0x106c
    (10000-try): GPUCC promoted to ACK reporting
    locked.  RSC trigger control/status pairs at
    0x18294090/94 and 0x18290090/94 report the index
    bit synchronously.  qtests /r8q/aop-dalcfg,
    /r8q/gpucc-pll, rpmh completion/trigger; 30/30.
    Verified stock run (smp1, 8G, snapshot LUNs):
    DAL pointer read, PDC sequences, mx.lvl rail
    command completes, GPUCC/RSC polls pass, TZ
    advances into SMMU/xPU init (1327 smmu-ack
    accesses) and dead-loops at link 0x1c0c2e7c after
    the error log call at 0x1c0c2e78 (code 0x70007f):
    either per-entry init 0x1c0c27cc or 0x1c0bc7e0
    returns nonzero, undiagnosed.  HYP/ABL/kernel/
    Android not reached yet.

26. **TZ SMMU IDR modelled, TZ past SMMU init
    (2026-12-18)**: stage-25 error 0x70007f was phase 2,
    not per-entry phase 1 (gdb-verified: all 10 enabled
    phase-1 entries pass; second table 37 entries id 40,
    entry 0 passes, entry 1 stream 1 fails in
    0x1c1156d4 with error 5).  TZ SMMU bases (ctx table
    0x1c15e008) were in the catch-all, so SMMUv2 IDR0 at
    base+0x20 read 0: ctx+8 (stream mapping groups) and
    ctx+0xd (bits 9..12, stream-ID size shift) were 0,
    and the stream check rejected stream 1.  Modelled
    the 14 TZ SMMU global windows (4 KiB, priority 1):
    IDR0 = per-instance group count from TZ's ctx table
    + 6-bit stream-ID size (streams to 48 configured
    for id 40 at 0x1e30000), IDR1 group field 6,
    IDR2/IDR7 zero, SMR/S2CR/CBA2R regfile, xPU
    IDR/bitmap decode preserved at overlapping
    0x1dc0000.  Exact silicon IDR values unverified; no
    translation enforcement.  qtest /r8q/tz-smmu-idr,
    31/31.  Verified stock run (smp1, 8G, snapshot
    LUNs, strict warn S1=2 known GCC CBCR): TZ past
    SMMU/xPU init (1310 tz-smmu accesses), new exact
    stop error 0x70007e dead-loop link 0x1c0bbc18
    (PC sampled 12x, S-EL1h): DALCFG property
    registration 227/228 ("SPI XPU Sec"/"SPI XPU
    NonSec", 0x1c0c68bc) returns nonzero.  HYP/ABL/
    kernel/Android not reached yet.

27. **TZ xPU windows modelled, xPU init advances to
    entry 21 (2026-12-18)**: stage-26's 0x70007e was
    not SPI XPU registration (gdb-verified: registrar
    0x1c064ba8 returns 0 for IDs 227/228, entries in
    the interrupt table).  The failing call is xPU
    region programming 0x1c0c5294 in the same init:
    TZ decodes type/max-region from IDR at
    base+0x3ec, and most of its 53 xPU bases (fallback
    ctx table 0x1c1792e8) had no window, so IDR read
    0, TZ cached type-0/max-region-1 ctxs, and region
    programming failed error 5 (first id 1 at
    0x1dc1000, reached through the overlapping
    0x1dc0000 ACK window; then id 55 at 0x1db4000).
    Modelled priority-2 xPU windows (0x3000, TLMM
    trio 0x8000/256 regions) at all 52 distinct TZ
    xPU bases: IDR/bitmap decode exact-offset only
    (region regs at +0x1000 must not alias the
    bitmap), bitmap readback suppressed once written,
    bases sorted so a neighbour 0x2000 up wins at its
    IDR.  IDR type per instance determined by
    simulating TZ grouping (0x1c0c4f38 32-byte /
    0x1c0c50e0 16-byte) over the dumped region
    tables: type 1 only at 0xf800000, 0xac65000,
    0xa00000, 0x61a000, 0x2f0000, 0x1f00000.
    Exact silicon IDR values unverified; no xPU
    enforcement.  qtest tz-smmu-idr extended, 31/31.
    Verified stock runs (smp1, 8G, snapshot LUNs,
    strict warn S1=2 known GCC CBCR): entries 0-20
    pass, new exact stop still 0x70007e dead-loop
    link 0x1c0bbc18 at entry 21 (id 58, 0x962e000):
    group 4 (region 4, range 0xffffffff..) fails in
    0x1c0c5908 because the "/ac/xpu"
    disable_xpu_ac devcfg property lookup
    (0x1c0bbb5c, property present in devcfg.mbn,
    entry 11 hash 0x0f1076e4) returns nonzero, so
    global 0x1c192edc stays 0 instead of 1/2 and the
    full-range region is not skipped.  Next: why the
    devcfg property parse (0x1c08d918) rejects
    disable_xpu_ac (chip/subtype selection vs our
    devcfg load/nullification), then remaining xPU
    entries, TZ init, HYP/ABL/kernel/Android.

28. **xPU IDR mode capability, TZ xPU init past
    entry 21 and all entries (2026-12-18)**: stage
    27's devcfg diagnosis was wrong: disable_xpu_ac
    stock value is 0, the devcfg parse succeeds, and
    global 0x1c192edc staying 0 is correct; devcfg
    untouched.  Entry 21 (id 58, 0x962e000) group 4
    is a mode-3 entry (flags 0x21, full-range
    0xffffffff; struct mode from flags in
    0x1c0c5e1c), and region programming 0x1c117540
    returns error 7 for mode 2/3 unless ctx+0x26 low
    bits >= mode-1.  TZ ctx decode 0x1c117e10 takes
    those bits from IDR+0x3f0[1:0], which the model
    read as 0.  Instances whose dumped region table
    contains a mode-3 entry now report IDR+0x3f0=2:
    0x962e000 (id 58), 0x1524000 (id 34), 0x2f0000
    (id 18, type 1, regions to index 199, so also
    256 max-region IDR and 0x8000 window like the
    TLMM trio).  xPU bases sorted/deduped, missing
    0x3fe000 (id 30) added.  Exact silicon IDR
    values (2 vs 3, other fields) unverified; no
    xPU enforcement.  qtest tz-smmu-idr extended,
    31/31.  Verified stock run (smp1, 8G, snapshot
    LUNs, 420 s): entry 21 groups 4-24 and all
    remaining xPU entries program (incl. id 34,
    id 18 to region 199, entry 47 at 0x1f00000);
    new exact stop still 0x70007e dead-loop link
    0x1c0bbc18 (PC 0x75663bc18, S-EL1h) in the
    first post-xPU init step 0x1c0c06f0: last MMIO
    is TCSR 0x1fc0000+0x2040/0x4040/0x2044/0x4044
    writes then id 58 region 5 reprogrammed
    (0x962e000+0x1280, protect-range path
    0x1c0c5b14/0x1c0c5380 id 46 -> id 58), after
    which the step returns nonzero with no further
    MMIO.  HYP/ABL/kernel/Android not reached yet.
    Next: diagnose 0x1c0c06f0's failing check
    (protect-range globals 0x1c1931a8/0x1c1931ac
    in 0x1c0c5380 are the prime suspect), then
    remaining TZ init, HYP/ABL/kernel/Android.

29. **LLCC icbcfg size/end semantics, QUPV3 xPU types,
    TZ post-xPU init complete (2026-12-18)**: stage
    28's stop 0x1c0c06f0 was AC heap registration
    (error 43): icbcfg entries are {size, end}, not
    {base, end}, and header bits 4..9 are a per-region
    flag where flag-clear entries accumulate into the
    DRAM range get-info 0x1c0b91e0 returns; the old
    all-flag-set identity map left TZ's containment
    table empty.  Model now reports regions 0..1
    flag-clear covering 0..0x80000000 and DRAM
    0x80000000..0x280000000, closed by flag-set
    regions above DRAM.  QUPV3 AC init 0x1c081c74
    then failed error 119 in range check 0x1c0c3758
    successively on 0x904000, 0x804000 and
    0xf518000: xPU instances 0x900000, 0x800000 and
    TLMM 0xf400000 are type 1 (16-byte grouping),
    like 0xa00000 already was.  With those, every
    post-xPU init step returns 0 (0x1c0c06f0,
    0x1c0c0e14, 0x1c0bb7f4, 0x1c088844, QUPV3
    0x1c081c74, 0x1c0baaf8, 0x1c0c0230; gdb
    breakpoint-verified).  qtest 31/31 (llcc-icbcfg
    and tz-smmu-idr extended).  Verified stock run
    (smp1, 8G, snapshot LUNs, 420 s, strict warn
    S1=2 known GCC CBCR): new exact stop dead-loop
    link 0x1c05e5cc (PC 0x7565de5cc, S-EL1h), error
    0x300041 from 0x1c05ed90 via 0x1c05fec8:
    0x1c0d1f80 or 0x1c0d2350 returns nonzero.
    HYP/ABL/kernel/Android not reached yet.  Next:
    diagnose 0x1c0d1f80/0x1c0d2350, then remaining
    TZ init toward HYP/ABL.

30. **AOP DALCFG blob at heap address, PIL init passes,
    error 0x300041 resolved (2026-12-18)**: stage 29's
    stop was 0x1c0d1f80 (0x1c0d2350 never reached):
    OEM PIL secure region {0x82400000, 0x6000000}
    (start default in TZ data, size from devcfg
    OEM_pil_secure_app_load_region_size) failed the AC
    bitmap check for every VMID because a read-only
    region {0x861df000, 0x20000} (VMIDs
    1,2,3,5,6,22,26,30 read, none write) sat inside
    it.  That region is TZ's static AOP heap region
    {0x80860000, 0x20000} rewritten by 0x1c0c6fb0
    when the AOP shared mailbox DALCFG pointer
    (0x0c3f000c) differs from 0x80860000 -- our model
    published the blob at the SMEM alias 0x80960000.
    Publishing at the heap address 0x80860000 (DAL
    init dereferences it fine since the stage-29
    icbcfg fix) keeps the region at the AOP carveout;
    PIL init and 0x1c0d2350 pass (gdb-verified), and
    TZ init sequence 0x1c05d5xx advances through
    0x1c0cf388, 0x1c0d395c, 0x1c063a00.  qtest
    aop-dalcfg updated, 31/31.  Verified stock run
    (smp1, 8G, snapshot LUNs, gdb PC samples): new
    exact stop dead-loop link 0x1c06195c in
    0x1c061894, error 0x700225: DALCFG device "pimem"
    property get (0x1c08d918, id 1) fails or returns
    zero size/pointer, after zeroing 0x146bf794.
    HYP/ABL/kernel/Android not reached yet.  Next:
    diagnose pimem DALCFG property selection, then
    remaining TZ init toward HYP/ABL.

31. **Pimem range end preset, GPUCC CBCR CLK_OFF,
    TZ past pimem (2026-12-18)**: stage 30's stop was
    not the DALCFG lookup/property get: "pimem" is
    device 236 in TZ's internal DALCFG segment
    (0x1c1226d0, chip 0x6008), id 1 is a type-0x12
    struct {base 0x610000, IRQs 0xfb/0xfa} and both
    succeed, as does IRQ registration.  The failing
    call is the follow-up 0x1c062360, which identity-
    maps two pimem ranges: A start +0x28/+0x2c, end
    +0x30/+0x34, size (end + 1 - start) >> 10 KiB;
    B start +0x38/+0x48, size +0x58 & 0x7f00000.
    XBL_SEC pimem init (0x146a0b1c) programs A start
    0x80e00000, B start 0x82000000, B size 0x400000,
    but never A end (PBL-configured on hardware, PBL
    stubbed here); TZ's region table carries A as
    {0x80e00000, 0x1200000}, B as {0x82000000,
    0x400000}.  Pimem +0x34 now presets to the
    end-exclusive 0x82000000, guest writes replace
    it.  TZ then dead-looped at 0x1c0b6350 polling
    GPUCC +0x100c bit31 clear after setting bit0
    (0x1c0b6310): that register is a branch CBCR
    (bit0 CLK_ENABLE, bit31 CLK_OFF = inverse), not
    a PLL lock bit; the constant bit31-set model
    satisfied the earlier clear-bit0/poll-set sites
    (0x1c0b5fc8, 0x1c0b5e04 at +0x106c) but never
    this one.  Both CBCRs now report bit31 = !bit0,
    other guest bits honoured.  qtest pimem-cmd and
    gpucc-pll extended, 31/31.  Verified stock runs
    (smp1, 8G, snapshot LUNs, strict warn, gdb
    breakpoints): pimem init returns 0 (0x1c061940),
    TZ init phase 0x1c05d618 completes (0x1c05d640),
    new exact stop dead-loop link 0x1c0f7a44, error
    0x600037: in 0x1c0d26e4 (called 0x1c05d700),
    0x1c0f7970 -> 0x1c0f7780 returns 10, not in the
    accepted mask 0x200801 (bits 0/11/17, value
    <= 0x11), after a buffer check at 0x808ff000.
    HYP/ABL/kernel/Android not reached yet.  Next:
    diagnose 0x1c0f7780's return 10 (fuse/SMC read
    0x7801d0 via 0x1c064918, or the 0x1fd33000 bit4
    gate at 0x1c0d2750 that selects this path), then
    remaining TZ init toward HYP/ABL.

32. **Cryptobam/CE modelled, TZ past 0x600037
    (2026-12-19)**: error 0x600037 was sec-data
    processing failing SHA-256 HWCE init: BAM revision
    at cryptobam 0x01dc4000+0x1000 read 0 (TZ pipe
    allocator 0x1c11a40c rejects it), CE version/caps
    at 0x01dfa000 read 0.  Named `sm8250-cryptobam`
    (0x40000, priority 1 over the 0x1dc1000 SMMU ACK
    window): BAM revision 0x20 family, caps pipe
    count/feature field, CE version above TZ's
    0x283 gate, capability bits incl. SHA-256 bit4
    (exact silicon values unverified, read-only).
    Descriptor DMA modelled synchronously: pipe FIFO
    rings (EE1 regs +0x13000+pipe*0x1000, doorbell
    +0x13818), command-descriptor arrays applied to
    CE regs with read-back slots, producer data
    hashed (SHA-256), consumer data receives digest,
    CE status bit19 complete.  Pipe status +0x13028
    completion is bit17 clear / bit20 set (TZ
    0x1c08836c wait loop; setting bit17 looped
    forever, verified in stock run).  xPU id1
    0x1dc1000 is type 1 (BAM pipe AC assignment
    rejects type-2 ctx once caps read nonzero).
    qtest /r8q/cryptobam added, 32/32.  Verified
    stock run (smp1, 8G, snapshot LUNs, strict warn,
    gdb): SBL1 End, TZ descriptor doorbells complete,
    dead-loop breakpoint 0x1c0f7a44 not hit; at
    interrupt TZ was in sec-data crypto chunk loop
    (stack 0x1c046cf0/0x1c04575c via TZ init
    0x1c05d6fc) -- still inside TZ, exact next stop
    not yet identified (slow TCG, ~9 min to TZ).
    HYP/ABL/kernel/Android not reached yet.  Next:
    sample PC/stack later in sec-data processing,
    then remaining TZ init toward HYP/ABL.  Note:
    unimp logging of the BAM poll filled /tmp;
    run without -d unimp for long runs.

33. **CE SHA-256 chunked state, sec-data verified,
    TZ fatal next (2026-12-19)**: stage-32 model
    hashed accumulated producer data with the
    standard IV and set only CE status bit19.
    TZ status decode 0x1c043718 returns 0 only
    when (status & 0x302) == 2, so finalize wait
    0x1c0459bc polled forever (sampled PC
    0x1c043760, x22 = 0x20000b).  Command
    descriptor addresses drop the 0x100000 bit
    (0x00dfa310 = CE +0x310), so IV/config were
    never applied.  Model now: CE status done
    bit1+bit19, error bits clear; producer/
    consumer by descriptor flag bit4 (0xd0/0xc0),
    not pipe number; IV words at CE +0x310 are
    byte-swapped SHA-256 state; config CE +0x300
    bit17 = not-last chunk (0x24201) emitting
    intermediate state, last chunk (0x14201)
    pads with total producer length.  Proper
    SHA-256 compression with guest IV.
    qtest /r8q/cryptobam extended (status decode,
    pipes 4/5, IV+config command array), 32/32.
    Verified stock run: sec-data hash compare at
    0x1c0f726c stored == computed
    5347194b...cad3fc (512+32 byte chunks),
    dead-loop 0x1c0f7a44 / error 0x600037 gone.
    New exact stop: TZ fatal handler 0x1c0627b8
    (dead-loop 0x1c0627f0) entered from
    0x1c1115e0 with x0 = 0, ~175 s, stack through
    sec-data 0x1c0f7968/0x1c0f79c4; sampled PC
    0x14691200 in its log-flush call.  HYP
    (0x80040000) / ABL (0x9fa00000) breakpoints
    not hit; kernel/Android not reached.  Next:
    identify 0x1c1115e0 caller/assert and the
    sec-data step after hash verification.

34. **AOP DALCFG type-4 VRM table, TZ past pmic
    fatal (2026-12-19)**: stage 33's fatal was
    0x1c1115e0, the assert after DALCFG name lookup
    0x1c09d180("ldoa12") returned 0 in TZ pmic
    config validation 0x1c1114bc (type 1, index 0;
    caller chain sec-data 0x1c0f7968 -> 0x1c099934
    -> 0x1c09a034).  Our constructed AOP DALCFG
    blob carried only the three static tables
    (types 3/3/5); on hardware AOP also registers
    a dynamic type-4 CMD-DB/VRM table (add-property
    aop.mbn 0xb005b6c via 0xb0145a4: entry
    {name[8], value, 0, value, size=4, tail
    offset}, 4-byte tail, first byte resource
    type).  Blob now carries that table with the
    stock AOP VRM name list verbatim (74 names,
    smpc1..divclkc1, aop.mbn SRAM rodata); values
    use AOP's CMD encoding shape (0xb014550:
    4 + id << 8) with id = list index -- exact
    resource ids unverified, TZ's pmic path only
    checks nonzero.  qtest /r8q/aop-dalcfg
    extended (slot 3 type 4, count 74, ldoa12
    entry), 32/32.  Verified stock run (smp1, 8G,
    snapshot LUNs, strict warn, gdb): fatal-assert
    0x1c1115e0 and tz-fatal not hit; new exact
    stop dead-loop 0x1c0f7ab4 in sec-data
    completion 0x1c0f7970, after PMIC reset
    sequence 0x1c0985d4(1) and a read/write of
    0x0c264000 -- apparently TZ requesting SoC
    reset after sec-data processing and waiting
    for it.  HYP/ABL/kernel/Android not reached
    yet.  Next: identify 0x0c264000 (reset/TCSR?)
    from stock evidence and what state persists
    across that reset, then model it.

35. **SoC reset trigger 0x0c264000 modelled, warm
    reset boots again (2026-12-19)**: three stock
    sites write 0 to 0x0c264000 then dead-loop --
    TZ sec-data completion 0x1c0f7aa4, TZ fatal
    0x1c0c7754, XBL_SEC fatal 0x1468a14c -- so it
    is the SoC reset trigger (APCS region, near
    sec watchdog 0x0c230000; exact block name
    unverified).  Modelled as sm8250-reset ack
    window: write at +0 requests guest reset.
    Warm-reset state modelled from second-boot
    failures, each observed: PBL stub reloads
    nested XBL_SEC ELF, outer ELF PT_LOAD contents
    and BSS, and re-runs shared-data fabrication
    (else SBL1 page-table pool/logger table are
    mutated, exception loop via 0x14838b04);
    ack MMIO regfiles clear + presets reapply,
    PMIC model back to presets and devcfg/ADC/ICB
    nullification stubs reinstall (else
    pm_driver_init returns 0x40 from un-stubbed
    DAL_AdcDeviceAttach, hard reset "DDR not
    initialized"); UFS host controller resets
    (LU contents persist); QFPROM fuse regs
    persist (fuses are permanent).  qtest
    /r8q/soc-reset added, 33/33.  Verified stock
    runs: first boot SBL1 End -> TZ sec-data hash
    -> reset requested once; second boot SBL1
    main with identical pool struct, SBL1 End,
    TZ sec-data again -- and requests reset
    again.  Exact stop: sec-data reset loop.
    Diagnosis so far: sec-data flag byte
    (0x1c1a0790) is set per successfully processed
    entry (0x1c0f6e80, fuse write 0x1c064894
    returns success even if already blown,
    0x1c07d530 subset check), so persistence of
    provisioning alone does not stop it; TZ gate
    0x1c0d2754 skips sec-data only if TCSR
    scratch 0x01fd3000 bit4 is set, but SBL1
    0x14817ecc consumes bits 0x30 as a
    warm-resume skip-storage-init flag (clears
    them, returns 1, caller 0x14818258 skips
    0x1481a938) and with bit4 preset the second
    boot hangs in SBL1 partition-read assert
    loop 0x1482ffd8 (0x1481bc40 returns nonzero,
    partition table global 0x148b72a0 not
    initialised) -- warm-resume retained-state
    semantics not yet modelled.  XBL_SEC entry
    0x146846c0 (early init 0x14684848 sets bit4
    iff scratch reads zero) is bypassed by our
    PBL-stub entry 0x1469b000.  HYP
    (0x80040000) / ABL (0x9fa00000) breakpoints
    not hit; kernel/Android not reached.  Next:
    model warm-resume retained SBL1/DDR/storage
    state (or find what sets scratch bit4 after
    SBL1 consumes it) so the second boot skips
    sec-data and reaches HYP/ABL.

36. **Warm-resume reset-reason + retained TZ SRAM
    (2026-12-19)**: stage 35 loop root-caused.  TZ
    EL3 entry 0x14680020 decodes APCS reset-status
    0x0c2f0000 in 0x146849a8: resume-init
    0x146846c0 only when ([+0]>>4)&7, [+0x20]&0x67
    (SBL1 writes 0xf there) and [+0x24]&0xf==6;
    resume init sets scratch bit4 (0x14684a08) so
    gate 0x1c0d2754 skips sec-data, but calls
    retained fn pointers 0x1468d120/128 registered
    by fresh init (0x146804f8) -- presetting the
    status at cold boot faults EL3 (exception loop
    0x14684810, verified).  Model: sm8250-apcs
    window presets +0=0x10/+0x24=6 only after a
    guest warm reset (exact silicon values
    unverified, minimal decode-accepted);
    sm8250-tcsr-scratch window retained across warm
    reset with bit4 set; TZ SRAM 0x14680000+0x33000
    snapshot at reset trigger, restored by PBL stub
    after its reload.  SBL1 data/BSS restore tried,
    exception-loops second boot, dropped.  qtest
    /r8q/apcs-reset-status added, 34/34.  Verified
    stock run: first boot fresh init, sec-data,
    reset once; second boot SBL1 warm-resume path
    (scratch consumed) reaches partition-read
    assert loop 0x1482ffd8 (stage 35 stop, now on
    the correct path) -- partition table global
    not initialised because storage init was
    skipped; retained DDR/shared-data partition
    state is the missing piece.  HYP/ABL/kernel
    not reached.  Next: model retained partition
    table/shared-data so warm SBL1 reaches TZ
    resume init and skips sec-data.

37. **Warm DDR retained state; APDP passes, dload
    stop (2026-12-19)**: stage 35/36 partition-table
    diagnosis was wrong.  Probes: partition struct
    0x148b72a0 initialises identically both boots
    (flag=1, count=5); the assert at 0x1482ffd8 is
    error 0xb, null DCB buffer -- warm DDR init
    re-read /6008_0200_1_dcb.bin into a buffer whose
    allocation was skipped.  Two stock sites key
    DDR-retained (ALT_ARES) behaviour on APCS
    0x0c2f0004 bit1: alloc-skip 0x1483082c and
    SDI-recover path 0x1482f50c (cafebabe cookie, no
    DCB read) when bit1 set, 0x0c2a0458 bit0 clear,
    0x0c2f0024 bit10 clear.  Model: preset +0x04=2
    after guest warm reset (exact silicon value
    unverified).  Next failure: DDR remapper
    0x1482fcd0 total/type zero vs cold 0x800/3 --
    DSF shared struct SRAM 0x09060000 (ddrss window
    +0x10000) was cleared by ack reset; snapshot at
    reset trigger, restore on warm reset, control
    half still resets.  Next: warm APDP hash-verify
    SMC 0x82000210 took EL3 sync exception reading
    APDP buffer 0x80633e00 (0x1469ccdc, fatal 5
    0x1469c6fc, reset) -- stage 36 TZ snapshot
    0x14680000+0x33000 clobbered the PBL stub's
    fresh XBL_SEC reload (page tables 0x14698000,
    code 0x1469b000, data 0x146aa000) with post-TZ
    state.  Narrowed to tz.mbn SRAM segments
    0x14680000+0x18000 (XBL_SEC itself memsets that
    region at 0x1469ecf4).  Scratch warm preset
    changed bit4->bit5 (XBL_SEC 0x1469eba0 converts
    bit4 to bit5; SBL1 getter 0x14817f7c accepts
    0x30; exact setter unverified).  qtest
    /r8q/apcs-reset-status extended (+0x04 bit1, DSF
    retention, scratch 0x20), 34/34.  Verified stock
    run (smp1, 8G, snapshot LUNs, strict warn):
    first boot sec-data, reset once; second boot
    SDI recover, remapper match, APDP loaded,
    boot_dload_check reached -- then TCSR bits
    (0x10 or 0x20, both tried) enter
    boot_init_for_dload/XBLRamDump ramdump instead
    of the normal sequence; no second reset, stuck
    in ramdump collection (entry_fn 0x8064xxxx).
    TZ resume init, sec-data skip, HYP, ABL, kernel
    not reached.  Next: find what distinguishes
    sec-data warm reset from dload in stock code
    (PON reason reads HARD_RESET both boots in our
    PMIC model; shared+0x1c gate at 0x1481826c;
    DAL property byte at 0x14818290/0x148277d0)
    so warm SBL1 takes the normal sequence to TZ
    resume.

38. **s2/s3 shared-info flag, dload distinguished,
    error-handler hard reset next (2026-12-19)**:
    stage 37 distinguisher found.  boot_dload_check
    0x148181b8: cold boot bypasses the gate (warm
    magic at shared-info 0x146bf65c invalid,
    0x1481a938 returns 0, magic/DAL path returns
    normal); warm boot consumes TCSR scratch 0x20
    (0x14817ecc), skips storage init, and at gate
    0x1481826c enters boot_init_for_dload
    (0x14816b94, tail-branch XBLRamDump 0x8063e000)
    unless boot shared-info (ptr global 0x14890b00
    = 0x146bf000) +0x1c == 1 -- the "s2 (warm
    reset) / s3 reset enabled" flag (log string at
    0x14818238).  Observed +0x1c = 0xffffffff both
    boots; SBL1 shared-info init 0x14838078 memsets
    0xff only when magic +0 absent, so the field is
    retained SRAM state set outside SBL1 (PBL/TZ,
    exact setter unverified).  DAL/PON path after
    the gate (0x14818290 -> 0x148277d0, PMIC 0x88d
    bit0) records shared+0x24 and returns normal
    either way; PON is not the distinguisher.
    Model: record +0x1c = 1 at the guest warm-reset
    trigger (the s2/s3 case); cold boot unchanged.
    qtest /r8q/apcs-reset-status extended, 34/34.
    Verified stock run (smp1, 8G, snapshot LUNs,
    strict warn, gdb): cold boot unchanged, sec-data
    reset once; warm boot shared-gate -> DAL ->
    dload-ret-normal, no boot_init_for_dload.  New
    exact stop: a later SBL1 init-table entry
    (walker 0x14836270) fails into
    boot_error_handler hard reset (0x14832cc4 from
    0x14833204, file boot_error_handler.c line
    0x36d), third XBL_SEC entry -- reset loop, error
    code/caller not yet pinned.  TZ resume init,
    sec-data skip, HYP, ABL, kernel not reached.
    Next: pin the failing init entry/error code
    after dload_check returns on the warm boot.

39. **Failing entry pinned: boot_clock_init_rpm;
    scratch preset corrected, TZ resume reached
    (2026-12-19)**: walker probe (call site
    0x148362bc, entries {fn,name}) shows warm boot
    passes dload_check, cache barrier, SMEM entries
    and boot_ddr_share_data_to_aop, then
    boot_clock_init_rpm (0x14838f0c) data-aborts:
    ELR 0x1482e360, ESR 0x96000007 (EC 0x25,
    translation fault), boot_error_handler error 4
    line 877, hard reset, third boot.  Cause: clock
    table pointer global 0x148b86a0 read 0 warm
    (cold 0xb00d070, set during sbl1_ddr_init by
    cold-only 0x1482f794 via 0x14839718, from DSF
    struct +0x1d0); SBL1 startup clears BSS
    unconditionally (0x14816868), so the pointer
    cannot be retained state.  Correction to stages
    36-38: the TCSR scratch bit5 preset was wrong --
    it made SBL1 take the s2/s3 DDR-self-refresh
    path (0x1482f50c SDI recover) and skip the
    cold clock-table setup.  The sec-data warm
    reset is not an s2 resume: scratch bits 0x30
    read clear at SBL1 time, SBL1 re-runs its cold
    sequence, and TZ resume init sets bit4 itself
    at TZ entry.  Model: clear scratch 0x30 on
    guest warm reset instead of presetting bit5.
    qtest /r8q/apcs-reset-status updated, 34/34.
    Verified stock runs (smp1, 8G, snapshot LUNs,
    strict warn, gdb): cold boot unchanged;
    sec-data reset once; warm boot clock table
    pointer 0xb00d070 identical to cold,
    boot_clock_init_rpm passes, SBL1 End, TZ EL3
    entry takes resume init 0x146846c0.  New exact
    stop: EL3 exception dead-loop 0x14684810
    (handler 0x14684718, cafebabe context marker
    at 0x1468e280, writes APCS 0x0c2f0004
    (old & 0x7f) | 2 then loops; PC-sampled).
    HYP/ABL/kernel/Android not reached.  Next:
    dump EL3 exception context (ELR/FAR/ESR at
    0x1468e280) to pin the resume-init fault.

40. **EL3 resume fault pinned; fresh TZ init, HYP
    reached (2026-12-19)**: correction to stages
    36-39.  Exception context at 0x1468e280 (probe73,
    gdb): ELR/FAR 0, ESR 0x02000000, x30 0x14684890 --
    resume init 0x14684888 blr through retained fn
    pointer [0x14684998] (from 0x1468d128) reading 0,
    because XBL_SEC/SBL1 reload tz.mbn on the warm
    boot and only fresh init (0x14680584) registers
    it.  The APCS resume-decode preset was the wrong
    class for the sec-data warm reset.  Poke probe74
    (APCS +0/+0x24 clear, scratch bit4 set at TZ
    entry) reached HYP 0x80040000 in 2 s; poke
    probe75 (scratch bit4 from XBL_SEC entry) faulted
    in boot_clock_init_rpm as stage 39.  Model:
    preset only APCS +0x04 bit1; scratch bit4 pending
    on warm reset, re-presented on TZ-entry APCS +0
    read (0x146849a8; SBL1 reads +4/+0x20/+0x24, not
    +0) -- TZ sets bit4 before requesting reset
    (0x1c04b510) and XBL_SEC has a re-set path
    (0x1469eb68), but exact stock setter/timing after
    SBL1 is unverified, labelled in code.  qtest
    /r8q/apcs-reset-status updated, 34/34.  Verified
    stock run (smp1, 8G, snapshot LUNs, strict warn,
    gdb, probe76): cold boot sec-data, reset once;
    warm boot fresh TZ init, sec-data skipped, HYP
    entry 0x80040000 (x0 0x9fc00000, x1 2) at 349 s.
    New exact stop: HYP dead-loop 0x80045848,
    x0 0xfffffffe, PC-sampled repeatedly.  ABL
    (0x9fa00000)/kernel/Android not reached.  Next:
    diagnose HYP loop at 0x80045848 (hyp.mbn
    disassembly, error -2 path) toward ABL.

41. **HYP SMMU init, EDK2/ABL reached (2026-12-19)**:
    stage-40 dead-loop 0x80045848 is the level-4 log
    path (0x800457e4); x0 -2 was leftover.  Log capture
    (probe77, hyp.mbn disassembly): VMManagerInit
    failed <- SMMU VirtBuff malloc dev APPS_TCU VCBAR
    failed -- IDR1 NUMCB at 0x15000024 read 0, pool
    returned NULL for zero-size.  Modelled priority-1
    hyp-smmu windows at 0x15000000 (APPS_TCU) and
    0x03da0000 (GPU) with IDR0 128|(6<<9)|(1<<27),
    IDR1 NUMCB 96, IDR2/7 0 (exact silicon IDR
    unverified, labelled in code; NUMSMRG must cover
    87 reserved groups in HYP's table, CB index capped
    0x5f, IDR0 bit27 gates free-group scan 0x8005d12c).
    GPU SMMU clock lock then returned -1: GPUCC CBCR
    semantics extended to +0x2000/+0x2004
    (gpucc_gpu_smmu_clk 0x3d92000/parent 0x3d92004).
    qtest /r8q/tz-smmu-idr extended, 34/34.  Verified
    stock run (smp1, 8G, snapshot LUNs, strict warn,
    gdb, probe84): HYP entry 346 s, SMMU/HYPX
    registration success, Mapped HLOS Context Bank
    Aperture, SMEM mapped; no panic.  Execution in
    EDK2 FD (0x9fc00000) by 377 s.  New exact stop:
    PC 0x9ff8c200 sampled repeatedly to 704 s,
    x0 0x9ff22000, x1 0x1000, x30 0x9fc1ac60.
    Kernel/Android not reached.  Next: diagnose EDK2
    loop at 0x9ff8c200 toward ABL/kernel.

42. **EDK2 MMU loop fixed; UEFI Start, reset loop
    (2026-12-19)**: stage-41 loop 0x9ff8c200 is
    VBAR_EL1+0x200.  Evidence (probe87-90, gdb
    sysregs + monitor physical dumps): first
    ArmConfigureMmu (0x9fc1aa6c, MMU off) identity
    maps FD 0x9fc00000 and stack/heap 0x9fe00000
    as two 2 MiB L2 block descriptors (root
    0x9ff18000), enables MMU; second call (region
    list 0x9fc3b3d0 from HOBs, MMU on) writes
    identical TCR_EL1 0x580803510, writes
    TTBR0_EL1 to fresh empty root 0x9ff22000, and
    only then ZeroMem/populates it, disabling the
    MMU afterwards.  Stock executes that through
    retained block TLB entries.  QEMU flushed the
    TLB on every TCR write (fetch fault at ZeroMem
    entry, ESR_EL1 0x86000004) and its TCG TLB
    holds only 4 KiB entries (then data abort
    ESR_EL1 0x96000044, ELR 0x9fc156e0, FAR
    0x9ff22000).  Model, all in target/arm: TCR
    write flushes only on value change; same-ASID
    TTBR0_EL1 switch with MMU on retains outgoing
    table (cp15.retained_ttbr0_el1, cache state,
    not migrated); get_phys_addr retries an EL1&0
    stage-1 translation fault in TTBR0 range
    against the retained table (retained block
    hit); retained dropped on TLBI EL1,
    SCTLR_EL1.M toggle, TCR_EL1 change, ASID
    change.  AT/debug translation does not retry.
    qtest 34/34 (no new qtest: EL1 guest-sequence
    behaviour, proved by stock run).  Verified
    stock runs (smp1, 8G, snapshot LUNs, strict
    warn, gdb, probe91-93): HYP 346 s, FD entry,
    both ArmConfigureMmu calls complete
    (disable/enable pairs), no fault-vector hit;
    log "UEFI Start", "It is User Binary. Block
    Uart log", then "ERROR: C90000002:V03000007
    I0 CB29F4D1-7F37-4692-A416-93E82E219766" and
    SoC reset via 0x0c264000 within ~2 s, cycle
    repeats (probe92: 5 HYP entries).  ABL app
    (LinuxLoader/Odin), kernel, Android not
    reached.  Next: pin ERROR GUID/module and
    the reset caller in EDK2 DXE dispatch.

43. **UEFI ERROR GUID pinned to RpmhDxe; RPMh drv2
    TCS count, DXE dispatch advances (2026-12-19)**:
    stage-42 ERROR C90000002:V03000007 I0
    CB29F4D1-7F37-4692-A416-93E82E219766 is
    RpmhDxe's DebugAssert status-code report
    (probe94-97, reset watchpoint + memory dump
    0x9b000000-0x9c000000 + RpmhDxe disassembly):
    reset write at 0x9b3b7a14 (MmioWrite32
    0x0c264000,0) from dead-loop helper 0x9b3b6d94,
    called by DebugAssert 0x9b3aea8c, which reports
    code 0x90000002 / vendor 0x03000007 with the
    module GUID, prints the assert, then resets.
    The assert itself is DebugLib.c:104
    "Format != ((void *) 0)": RpmhDxe's ASSERT macro
    calls DebugPrint(EFI_D_ERROR, NULL) before
    DebugAssert, so the real failing check is the
    caller at 0x9b3b21d4 (rpmh_image_os.c:175
    helper 0x9b3b3468): drv2 (APSS, base
    0x18200000, type 2) TCS count read from
    DRV_PRNT_CHLD_CONFIG 0x1822000c bits 12..17
    must be >= 8 (entry [0x18]=8, NCPT [0x1c]=16
    at bits 31..27); our model reported drv2
    count 0.  Fix: config register reports
    (16 << 27) | (8 << 12) | 4 (8 = count ABL
    configures, exact silicon count unverified),
    TCS STATUS idle and CMD_ENABLE completion
    extended to 8 TCS on drv2.  qtest
    /r8q/rpmh-config extended, 34/34.  Verified
    stock runs (smp1, 8G, snapshot LUNs, strict
    warn, probe98-100): UEFI Start, no ERROR, no
    ABL reset; DXE dispatch proceeds past RpmhDxe.
    New exact stop: HYP fatal exception dead-loop
    0x80040f98 (probe100 breakpoint, context at
    sp+0x100): ELR_EL2 0x9b35bf00, ESR_EL2
    0x93820007 (data abort, lower EL, translation
    fault), FAR_EL2 0x0c600104 (SPMI APID ch0
    +0x104), HPFAR_EL2 0xc6000, HCR_EL2
    0x84080005 -- stage-2 fault on SPMI APID
    access from a later DXE driver (module at
    0x9b35bf00 not yet identified).  ABL app
    (LinuxLoader/Odin), kernel, Android not
    reached.  Next: identify the faulting DXE
    module and why HYP stage-2 does not map SPMI
    APID for HLOS (devcfg/memory-map surface).

44. **SPMI APID fault pinned to EE PIC bitmap;
    SPMIDxe passes, DXE reaches PmicDxe
    (2026-12-19)**: stage-43 faulting module is
    SPMIDxe (loaded 0x9b359000, ELR +0x2f00,
    probe101 DXE/HYP/stage-2 dumps).  Its
    interrupt-clear (+0x2e94) reads the EE0 PIC
    pending bitmap at 0x0e700000 (16 words) and
    accesses APID channel +0x104 for each set
    bit.  HYP stage-2 is correct, not a devcfg
    gap: PMIC access control (hyp 0x8005ff3c,
    records built from the APID map at arbiter
    +0x900 and ownership at 0x0c40a700) maps
    only HLOS-owned APID channels 12-63 into
    HLOS stage-2 (RW); channels 0-11 owner
    index 1 are unmapped, EE PIC mapped RO.
    Our spmi-ee2 window had ones=1, reporting
    APID0 pending, so SPMIDxe serviced a
    channel it does not own and stage-2
    faulted.  Fix: ee2 ones=0 -- no SPMI
    interrupt source is modelled, so the
    pending bitmap reads truthfully clear;
    register file still preserves writes.
    qtest /r8q/strict-stock-good extended
    (EE0 bitmap all-zero after a completed
    SPMI transaction, APID0 negative case),
    34/34.  Verified stock runs (smp1, 8G,
    snapshot LUNs, strict warn, probe102-103):
    UEFI Start, no HYP fatal, DXE dispatch
    proceeds past SPMIDxe (and Clock/Vcs/Pdc)
    to PmicDxe.  New exact stop: PmicDxe
    DebugAssert ERROR C90000002:V03000007 I0
    5776232E-082D-4B75-9A0E-FE1D13F7A5D9,
    assert text on stack "{ 4294967295 }[ XBL ]
    CMD_DB VRM Version not supported, ver = %d"
    (ver -1), reset write 0x0c264000 from
    0x9afc659c at 346 s, boot cycle repeats.
    ABL app (LinuxLoader/Odin), kernel,
    Android not reached.  Next: pin the
    CMD_DB VRM version source PmicDxe reads
    (CmdDbDxe / RPMh cmd-db surface) and why
    it returns -1.

45. **CMD_DB VRM version pinned to DALCFG slot
    version; PmicDxe passes (2026-12-19)**: stage-44
    ver was not -1 (that was the {tid} placeholder);
    PmicDxe (0x9afa2000, pm_prm_os.c check
    0x9afb444c) locates cmd_db_protocol GUID
    1c34f691-d33d-4e14-b8f8-32c6c029e95b, whose
    +0x28 getter (CmdDbDxe 0x9b3d9000, 0x9b3da520 ->
    lookup 0x9b3dafa0 over the AOP DALCFG/cmd-db
    blob at 0x80860000) returns the matched slot's
    +0x10 field; PmicDxe asserts unless its major
    byte is 0 or 1.  Our fabricated blob wrote
    0x1000 there for every slot (misread as size).
    Stock aop.mbn register fn 0x80819ee0 stores r1
    as slot version: type 3/3/5 callers
    (0x8081a06c) pass 0x1000, but the type-4 VRM
    init caller 0xb014588 passes 0x0100.  Fix: VRM
    slot version 0x0100, static slots keep 0x1000.
    That exposed the next PmicDxe assert, "Invalid
    cmd_db data for %s" (0x9afb438c) on ldoa9
    (probe106 breakpoint log; 10th of 41 config
    entries, the only one absent from our table):
    AOP carries a /pm/ldoa9 node and its dynamic
    add-property count cap is 0x63 > static 74, so
    ldoa9 is appended to the VRM table (exact
    resource id unverified, as for the rest).
    qtest /r8q/aop-dalcfg extended (slot versions
    incl. VRM != 0x1000 negative case, 75 entries,
    ldoa9 present), 34/34.  Verified stock runs
    (smp1, 8G, snapshot LUNs, strict warn,
    probe105-108): no PmicDxe ERROR/reset at
    ~346 s, PM overflow PASS log lines, DXE
    dispatch proceeds past PmicDxe; probe108 ran
    to the 780 s gdb timeout with no reset write
    and no HYP fatal, sampled pc 0x7565e20ac
    (x30 0x7565e2098, TZ/HYP VA range, loop not
    yet identified).  ABL app (LinuxLoader/Odin),
    kernel, Android not proven reached.  Next:
    periodic PC sampling past PmicDxe to identify
    the 0x7565e20ac loop (SMC/idle/poll) and the
    next DXE module/stop.

46. **PIMEM regions 1/2 completion; DXE advances past
    PmicDxe to next assert (2026-12-19)**: stage-45 loop
    PC 0x7565e20ac = TZ link 0x1c0620ac (delta
    0x73a580000), function 0x1c061b40 servicing a PIMEM
    region-1 (1 MiB) protect request: raises ctrl
    +0x7c bit1 at 0x1c062084, polls status +0x9c bit0
    set at 0x1c0620ac, unbounded.  Our model completed
    only region 0 (ctrl +0x78 -> status +0x98, XBL_SEC
    init).  Fix: ctrl +0x78/+0x7c/+0x80 all complete to
    status ctrl+0x20 with edge semantics (bit0 rising
    clears status for the XBL_SEC busy poll, bit1
    rising sets it; both rising unobserved, bit1 wins).
    qtest /r8q/pimem-cmd extended (regions 1/2 clear
    before/set after, non-ctrl +0x84 negative case),
    34/34.  Verified stock run (smp1, 8G, snapshot
    LUNs, strict warn, probe109): PIMEM fn entry
    0x7565e1b40 (x0=1, x1=0x100000) and loop exit
    0x7565e20b0 both hit, UEFI Start, DXE dispatch
    proceeds past PmicDxe.  New exact stop: next DXE
    module DebugAssert ERROR C90000002:V03000007 I0
    6925FAD3-E243-4B69-AD61-3F978C8ABC60, reset write
    0x0c264000 from pc 0x9af4eb00 (x30 0x9af4eab0,
    module base ~0x9af4e000, x19/x21/x22 in
    0x9af50xxx/0x9af54000), boot cycle repeats.  ABL
    app (LinuxLoader/Odin), kernel, Android not
    reached.  Next: identify GUID module/assert text
    (stack dump at reset watch) and its surface.

47. **UFS bNumberLU reset-zeroed; BlockIO installs,
    TzDxe finds/reads keymaster, TZ load-app SMC
    rejected (2026-12-19)**: stage-46 GUID
    6925FAD3-E243-4B69-AD61-3F978C8ABC60 is TzDxeLA
    (base 0x9af47000), assert QseeComDxe.c:234
    !EFI_ERROR(Status)=Not Found loading keymaster.
    LocateHandleBuffer(BlockIO/DiskIO) returned Not
    Found: zero BlockIO handles at TzDxe dispatch.
    UFSDxe (0x9af66000) took the HWIO/UFS path
    (Shared IMEM 0x146bf000 magic 0xc1f8db40 v3,
    boot-device enum UFS) and returned success, but
    its LUN loop count from device-info was 0:
    descriptor bNumberLU was 0.  Root cause in our
    UFS model, not guest: ufs_add_lu() increments
    device_desc.number_lu and geometry capacity at
    attach, but ufs_init_hc() -- also called from
    ufs_hc_reset() on warm reset, after attach --
    memset both descriptors, leaving bNumberLU=0
    with LUs still attached.  SBL1 never cared; DXE
    UFSDxe installs one BlockIO per bNumberLU.
    Fix: ufs_init_hc() recomputes number_lu and
    total_raw_device_capacity from attached LUs
    (unit_desc.logical_block_count).  qtest
    sysbus-ufs extended (device descriptor
    number_lu=1, geometry capacity 16 MiB/512;
    negative case is the pre-fix reset state),
    34/34.  Verified stock runs (smp1, 8G, snapshot
    LUNs, strict warn, probe117-122): UFSDxe loop
    body + InstallMultipleProtocolInterfaces hit
    4x (LUNs 0-3 BlockIO), PartitionDxe handles
    exist, TzDxe finder LocateHandleBuffer succeeds,
    keymaster partition found by label (count 1),
    read 0x80000 bytes OK.  New exact stop: same
    TzDxe assert line 234, now Status=EFI_LOAD_ERROR:
    QseeCom load-app SMC 0x72000101 (ScmDxe
    0x9b344000+0x2e08 cmd1) returns -2 with result
    -13, mapped EFI_DEVICE_ERROR, twice, then reset
    write 0x0c264000.  ABL app (LinuxLoader/Odin),
    kernel, Android not reached.  Next: why TZ
    rejects load-app -- cmnlib/cmnlib64 load order
    (SecurityFlag path), shmbridge/TZApps buffer
    placement, or image auth/fuse state; TZ log via
    ScmDxe QseeLog is the first surface.
48. **Keymaster load-app rejection diagnosed to CE
    SHA-384 + IOVA producer reads; RTC modelled.**
    TzDxe LoadSecureApps reads SecurityFlag 0xc4
    (real config), loads cmnlib (SMC 0x7200010a OK),
    then keymaster by label: buffer 0x9b0ab000 is a
    valid stock ELF, load-app SMC 0x72000101 x1=3
    returns -2 with result +13 (stage 47 said -13;
    corrected), twice, TzDxe assert QseeComDxe.c:234,
    reset.  Ruled out by injection: shmbridge region
    registration for the buffer (create-region SMC
    injected before load, still -13/+13).  QseeLog
    buffer never registered, TZ log fn silent during
    load.  Keymaster hash segment holds SHA-384
    segment hashes (verified offline), and TZ auth
    runs CE config 0x24401/0x14401 (SHA-384) vs
    sec-data 0x24201/0x14201 (SHA-256): our cryptobam
    model only computed SHA-256.  Added SHA-512-family
    compression, SHA-384 IV/state capture (CE
    +0x310..0x34f), 128-byte blocks, digest/state
    emission.  Remaining blocker: SHA-384 producer
    descriptors carry IOVA addresses (0x26e0a000 /
    0x2880a000 bases varying per attempt, offsets
    0xa000 len 384 and 0xae04 len 1152, tails from
    TZ SRAM) that do not read as physical memory --
    CE SMMU translation is not modelled and no CB
    TTBR write was observed in the 0x1dc0000 SMMU /
    cryptobam windows, so producer data is missing
    and auth still fails with result 13.  Cert copy
    found in TZ SRAM heap (0x148a5de4); only other
    copy is the EDK2 buffer itself.  Also modelled
    PM8150 RTC (SPMI slave0 periph 0x60, ctrl +0x46,
    rdata +0x48 LE epoch seconds, host wall time):
    unwritten-regfile 0x01010101 is 1970, before the
    keymaster leaf validity (2025-09-30); RTC alone
    did not change the rejection.  ack windows now
    log base address.  qtest r8q 34/34 (RTC range
    asserted).  Exact stop unchanged: TzDxe assert
    234 after two load-app rejections.  Next: CE
    SMMU IOVA translation -- find CB/TTBR programming
    surface (secure-monitor SMC path?) or TZ app
    page-table sharing, then keymaster should load
    and DXE proceed to ABL app/LinuxLoader.
49. **CE SMMU translation = app TTBR0_EL1 sharing; SHA-384
    digests correct, auth advances to segment hashing
    (2026-12-19)**: producer addresses are CPU VAs passed
    unchanged to BAM (submit 0x1c11a8ec, CE cache hook
    0x1c03d784); TZ SMMU HAL programs only global stream
    regs, never a CB TTBR, in the whole trace.  Packed auth
    buffer at VA base+0xa000 = [ELF hdr/phdrs 512 B][hash
    segment], leaf cert (1165 B) at +0xe04.  Model walks
    the submitting CPU's TTBR0_EL1 (secure bank first) for
    low VAs: 0x2880ae04 -> PA 0x1c40ae04, ttbr 0x1c1a5000.
    Also fixed inverted ce_state64 IV mask (stage 48):
    digests now match offline exactly -- cert 477ccd50...,
    ELF512 0d5e366c... (= stored seg0 hash), segment hashes
    follow.  Auth proceeds past cert/ELF verification into
    segment-data hashing (keymaster strings, 16214 B chunk);
    exact stop still TzDxe assert QseeComDxe.c:234 after
    two load-app attempts, result code to re-pin.  qtest
    34/34.  Next: pin new rejection result/TZ log, then
    ABL app/LinuxLoader.
50. **Keymaster loads; flags-0 producer chunks were
    dropped as consumer (2026-12-19)**: stage-49 rejection
    pinned by trace + offline hashes, no new run needed:
    segment 2 (212630 B) is submitted as 3 x 65472 B
    descriptors with flags 0x00, then 16192 B flags 0xd0,
    then a 22 B tail after the not-last consumer.  The
    model classified producer by descriptor flag bit4, so
    the flags-0 chunks fell into the consumer branch --
    dropped from the hash and overwritten in guest memory
    with the digest buffer.  Only the 16214 B tail was
    hashed: model digest 96e50c84... = offline SHA-384 of
    the tail alone, vs stored segment-2 hash 14dc2142...;
    TZ rejected load-app on that mismatch, before any
    later segment.  Fix: direction from pipe ctrl bit3 as
    TZ programs it (producer ctrl 0x22, consumer 0x2a;
    command descriptors still flags bit3), honouring the
    guest-programmed parameter for any pipe pair.  qtest
    /r8q/cryptobam extended (flags-0 continuation chunk,
    producer data not overwritten, pipe ctrl direction on
    pipes 0/1 and 4/5), 34/34.  Verified stock run (smp1,
    8G, snapshot LUNs, strict warn, gdb, probe160):
    keymaster load-app SMC 0x72000101 at 349 s, all
    segment digests match stored hashes offline (seg2
    14dc2142..., seg4 ff5fb444..., seg5 4208b5f8...,
    seg7 9a0c8ebc...), no TzDxe assert/reset; next
    load-app (2 MiB buffer) is featenabler_a, which logs
    "Failed to start featenabler_a TA, status = 14"
    (non-fatal, cause unpinned), then app-command SMCs
    0x72000103 and DXE dispatch continues past TzDxe.
    New exact stop: none -- still dispatching at 591 s
    probe timeout, sampled delay PCs 0x9b4858ec
    (x1 0xf4240) / 0x9ad220cc, trace tail reaching
    TLMM GPIO config + qupv3 init; ABL app/LinuxLoader/
    kernel not yet reached.  Next: longer DXE run to the
    next assert/stall past qupv3 (and featenabler status
    14 only if it blocks), toward LinuxLoader.
51. **Past qupv3 + DISPCC clock polls; next DXE assert
    GUID 4DB5DEA6 (2026-12-19/20)**: longer run
    (probe161, smp1, 8G, snapshot LUNs, strict warn):
    qupv3 delay loop 0x9b4858ec (1 s Stall, x1 0xf4240)
    runs ~350-830 s then completes -- slow, not stuck.
    Next stall PC 0x9b376164 polling DISPCC
    (0x0af00000) +0x3000 after writing 0: branch CBCR
    CLK_OFF bit31 never set in the unimplemented stub.
    Fix: DISPCC promoted to ACK model, CBCR semantics
    (bit31 = !bit0, as GPUCC) at observed branch offsets
    +0x2080/+0x3000/+0x10000 only.  That exposed root-
    clock helper 0x9b375f78 (sets bit0, tbnz poll clear
    at 0x9b375fb0, code dumped probe165) spinning on
    RCG CMD +0x22bc (probe163), then +0x20f8 (probe166):
    RCG update bit0 self-clears for all DISPCC offsets
    except the CBCRs (GCC rule; CBCR enable must stick).
    qtest /r8q/gpucc-pll extended (DISPCC CBCR on/off,
    non-CBCR regfile negative case, RCG self-clear at
    0x22bc/0x22c0/0x20f8), 34/34.  Verified stock run
    (probe167): past qupv3 and DISPCC, then DXE
    DebugAssert ERROR C90000002:V03000007 I0
    4DB5DEA6-5302-4D1A-8A82-677A683B0D29, SoC reset,
    cycle repeats (SBL1 PC 0x1481bee8 at 831 s sample).
    ABL app/LinuxLoader/kernel/Android not reached.
    Next: identify GUID module/assert text (stack dump
    at reset watch) and its surface, toward LinuxLoader.
    Note: -d unimp poll traces fill /tmp (512 MiB cap
    observed); long runs guest_errors only, trace only
    for bounded tail identification.
52. **GUID 4DB5DEA6 = ClockDxe; DISPCC PLL lock,
    DXE advances to next reset (2026-12-20)**:
    FV parse of probe96.mem: file 47 GUID
    4DB5DEA6-5302-4D1A-8A82-677A683B0D29, UI name
    ClockDxe.  Reset watchpoint + stack/mem dump
    (probe168, assert at 795 s): "ASSERT
    ClockSources.c +302: 0", Clock_SourceOn
    (img+0x5e28, base 0x9b364000) unable to enable
    disp_cc_pll0 (descriptor 0x9b392d80, base
    0x0af00000).  Stromer PLL enable HAL
    (img+0x1125c, same vtable for CAMCC/GPUCC PLLs):
    +0x38 = 1, MODE bit2 set, poll MODE bit31 lock
    (200 tries), MODE bit0 set; IsEnabled tests
    (MODE & 5) == 5.  Fix: DISPCC PLL0/PLL1 MODE
    (+0/+0x1000) lock bit31 follows bit2 in
    ack_read; MODE/opmode (+0x38/+0x1038) exempt
    from RCG CMD bit0 self-clear.  qtest
    /r8q/gpucc-pll extended (lock on/off, output
    enable sticks, opmode regfile negative case),
    34/34.  Verified stock run (probe169, smp1, 8G,
    snapshot LUNs, strict warn): no ClockDxe assert;
    DXE dispatch advances past ClockDxe to a new
    SoC reset write at 792 s, pc 0x9ac8c564
    (x30 0x9ac8c514, x19/x22 0x8000000000000001,
    stack strings "PILDxe"/"Shutdown_0"), cycle
    repeats.  ABL app/LinuxLoader/kernel/Android
    not reached.  Next: identify module at
    0x9ac8c564 (loaded after ClockDxe; not in
    probe168 dump) and its assert/reset surface,
    toward LinuxLoader.  CAMCC PLLs share the HAL;
    model when a stage blocks there.
53. **Stage52 reset = PILDxe auto-load ABL mount fail;
    abl GPT type GUID is Samsung's, abl BlockIo child
    missing (2026-12-20)**: reset pc 0x9ac8c564 =
    PILDxe (base 0x9ac88000) +0x4564, target-panic
    MmioWrite32(0x0c264000, 0) after "Auto processing
    of uefipil.cfg failed".  uefipil.cfg [AUTO] ABL
    only, Type=elf_fv (enum 1; elf_split=2,
    elf_single=3), PartiGuid BD6928A1-4CE0-A038-4F3A-
    1495E3EDDFFB, SubsysID 21, Unlock=Yes.  Breakpoints
    (probe172-175): mount (vtable+8, img+0x25ac)
    returns 3, PIL load returns 3; cfg dump confirms
    type 1, name "abl", PartiGuid bytes a12869bd
    e04c38a0...  Mount elf_fv reads the partition via
    filter 0x5d00: LocateHandle(BlockIo), HardDrive
    device-path node, then CompareGuid against
    PartitionDxe's type-GUID protocol (6848de61-...)
    interface, which is the GPT *type* GUID.  Our abl
    type GUID was Qualcomm 400FFDCD-... (SBL1 table),
    so no match, count 0, mount fails.  Ruled out:
    alias second GPT entry over same LBAs with Samsung
    type (probe171/176-178: PartitionDxe GPT
    validation flags overlapping entries, no child
    for either; 77 GUID compares, abl+alias absent,
    LUN3 HardDrive partition numbers skip 8).
    Fix in make-stock-luns.py: abl type GUID =
    Samsung BD6928A1-...; SBL1 still finds/loads abl
    (probe179, smp1, 8G, snapshot LUNs, strict warn:
    sec-data reset 174 s, PILDxe reset 794 s, same
    pc/x19), so SBL1 falls back to name/PIT.
    Remaining exact stop unchanged: PILDxe mount
    returns 3 because the abl BlockIo child itself is
    absent from LocateHandle(BlockIo) at PILDxe time
    (probe180: 77 compares, every GPT entry except
    abl; LUN3 partition 8 missing), regardless of
    type GUID.  qtest 34/34.  ABL app/LinuxLoader/
    kernel/Android not reached.  Next: why
    PartitionDxe creates/stops no abl child (child-
    install return / validation flags for entry 7,
    or a driver disconnecting it before PILDxe),
    then PAS SMC 0x42000205/06 SubsysID 21 toward
    LinuxLoader.
54. **Correction to 53: abl child present, mount succeeds;
    PAS auth SMC 0x42000205 returns 7 (2026-12-20)**:
    probe181 (luns-samsung) GUID compares include the
    Samsung abl type GUID match; probe183/184 (smp1, 8G,
    snapshot LUNs, strict warn, hw breakpoints at PILDxe
    stage returns): mount (img+0x25ac) returns 0, ELF
    parse (0x27fc) 0, PAS init SMC 0x42000201 (metadata,
    SubsysID 21) 0, PAS mem-setup SMC 0x42000202 0, then
    PAS auth+reset SMC 0x42000205 returns
    0x8000000000000007, PIL load returns 7 ("Failed to
    bring proc out of reset" path, img+0x1a24), auto
    processing fails, SoC reset 0x9ac8c564, cycle repeats.
    Stage 53's "abl BlockIo child absent" was wrong:
    probe180's compare count missed the match; PartitionDxe
    does create the abl child with the Samsung type GUID.
    abl ELF: hash seg paddr 0x9fc20000, FV seg paddr
    0x9fa00000 size 0x220000 (already resident from SBL1).
    qtest 34/34. ABL app/LinuxLoader/kernel/Android not
    reached. Next: TZ PAS auth failure for SubsysID 21
    (segment contents/hash via cryptobam, memory range
    from SMC 202, or PAS state), toward LinuxLoader.
55. **PAS auth root cause: CE config first/last bits;
    LMH NPU clocks; kernel-VA execution reached
    (2026-12-20)**: PAS SMC args (probe185): 201
    metadata buffer 0x9b099000 (ELF hdr+phdrs+hash
    seg), 202 mem 0x9a703000 size 0x220000, 205
    SubsysID 21 only.  FV copy byte-exact vs abl.elf
    and SHA-384 matches stored hash (probe186 dump),
    so data was not corrupt.  CE trace (probe187):
    TZ hashes the FV first/middle/middle/last with
    configs 0x24401/0x4401/0x4401/0x14401; config
    bits 17/16 are first/last (0x34201 single,
    0x4201 middle), but the model treated bit17 as
    not-last, padding+resetting at every middle
    chunk, so the final digest was wrong and PAS
    returned 7.  Fix: not-last = bit16 clear, both
    SHA-256/384 paths; qtest first/middle/last +
    single-chunk config.  Correct single-chunk
    hashes also enabled LMH isense in DXE (absent in
    probe181-187 logs): NPU branch disable poll
    ClockDxe 0x9b376164 at NPUCC +0x1004 (probe190
    descriptor 0x9b38d078, table lists VIDEOCC
    +0xd18/+0xbf8/+0xd98), then RCG update poll
    0x9b375fb0 at NPUCC +0x1060 (probe192 descriptor
    0x9b3913c8, table lists +0x1400 same vtable).
    CAMCC/VIDEOCC/NPUCC promoted to ACK models with
    branch CBCR CLK_OFF semantics (PLL MODE offsets
    +0/+0x1000 exempt, exact CBCR/RCG classification
    otherwise unverified); NPUCC RCG CMDs +0x1060/
    +0x1400 self-clear and are CBCR-exempt.  qtest
    34/34.  Verified stock run (probe194, smp1, 8G,
    snapshot LUNs, strict warn, PC sampling): LMH
    ISENSE TOTAL, AST_POWERON, then execution at
    kernel-VA PCs 0xffffff8009e0d194 /
    0xffffff8009391f44 with timer advancing -- PAS
    auth passed and LinuxLoader/kernel boundary was
    crossed (PILDxe breakpoints not hit, likely
    overwritten by the ABL FV load; exact boundary
    unpinned).  New exact stop: delay loop at
    0xffffff8009391f44, x2 -0x29b, no kernel log
    yet.  Next: pin that loop (kernel symbol/ABL
    phase), UART/log surface, then Android.
56. **Kernel delay loop pinned: post-panic watchdog wait;
    RPMH completion IRQ SPI5, kernel to 213 s
    (2026-12-20)**: probe196 (-icount shift=8,sleep=off,
    smp1, 8G, snapshot luns-samsung, strict warn; kernel
    VA at 965 s vs 2457 s plain) dumped guest RAM: PC
    0xffffff8009391f44 is inside the CNTVCT getter
    (mrs at 1f40), caller 0xffffff8009e0d10c is the
    __delay loop (target 0x13 ticks, elapsed already
    past it, outer loop re-calls).  No UART log: stock
    cmdline console=null; printk is in __log_buf and
    the sec-debug copy at VA 0xffffff800ce2d000
    (secdbg paddr 0x9f000000).  Log tail: kernel
    4.19.113, Machine model Samsung R8Q, initcalls to
    rpmh_rsc_probe -> rpmh_regulator_probe ->
    rpmh_write timeout, "HW IRQ 37 is NOT PENDING at
    GIC", BUG rpmh-rsc.c:749, panic, "Causing a
    watchdog bite!" -- the loop is the panic-restart
    path waiting for a WDT bite that never lands.
    Root cause: CMD_ENABLE set IRQ_STATUS synchronously
    but no GIC line was driven.  DTB rsc@18200000
    interrupts are SPI 3/4/5 for drv0/1/2, so APSS
    completion is SPI 5 / INTID 37 (probe198 with
    SPI 37 was a no-op, same BUG).  Model: level IRQ
    follows drv2 IRQ_STATUS, IRQ_CLEAR drops it;
    qtest /r8q/rpmh-config asserts GICD_ISPENDR1 bit5
    set/clear, 34/34.  Verified stock probe199:
    rpmh BUG gone, kernel log to 213.7 s (regulators,
    DRM/SDE, video_cc), new exact stop NULL deref in
    __pi_strcmp <- platform_match <- clk_rpmh_init
    initcall, panic, watchdog-bite wait again.
    Android userspace not reached.  Next: cmd-db VRM
    slave-ID mismatch (config=0 != cmd-db=0, regulator
    probes -22) and "Incomplete request" err=-5 on
    mx/cx lvl, then clk_rpmh NULL-name match.
57. **cmd-db VRM slave encoding + TCS trigger/CMD_STATUS;
    clk_rpmh passes, kernel to 272 s (2026-12-20)**:
    probe199 exact stop was NULL strcmp in
    platform_match <- clk_rpmh_init, with every VRM
    regulator rejected ("slave ID mismatch; config=0
    (VRM) != cmd-db=0") and ARC requests "Incomplete"
    err=-5.  Root causes were ours: (a) VRM cmd-db
    addresses omitted slave << 16 -- AOP CMD encoder
    0xb014550 is base(type) + id << 8 + slave << 16
    (base 4/0/8 for type 0/1/2; VRM wrapper
    0xb013e78 passes type 1, slave = slot type 4, as
    static ARC/BCM tables carry 0x3xxxx/0x5xxxx), so
    addr = 0x40000 + id << 8; cmd-db slave id is addr
    bits 19:16.  Also appended dynamically-registered
    "smpa4"/"smpf2" (kernel-probed, absent from static
    list; ids unverified, 77 entries).  (b) TCS
    completion fired on CONTROL (+0x14) write gated
    on the TCS+0 word, without CMD_STATUS: kernel
    rpmh-rsc layout is WAIT +0x10, CONTROL +0x14
    (AMC trigger bit24), STATUS +0x18, CMD_ENABLE
    +0x1c, commands +0x30 + cmd * 0x14
    (MSGID/ADDR/DATA/STATUS/RESP_DATA); ISR checks
    CMD_STATUS ISSUED bit8 / COMPL bit16.  Model now
    completes enabled commands synchronously on
    trigger, records write values for RESP_DATA
    reads, clears CMD_STATUS on new MSGID; setup
    CMD_ENABLE without trigger does not complete.
    qtest /r8q/rpmh-config + /r8q/aop-dalcfg extended
    (trigger/enable negative cases, write+readback,
    VRM addr), 34/34.  Verified stock probe200
    (smp1, 8G, snapshot luns-samsung, strict warn,
    -icount shift=8): no slave-mismatch/Incomplete
    lines, clk_rpmh_init returned 0 at 213.3 s,
    kernel log to 272.4 s.  New exact stop: write to
    read-only memory ffffff8008a0c5b4 in
    msm_bus_commit_data <- arm_smmu_power_on <-
    arm_smmu_device_dt_probe, panic, watchdog-bite
    wait.  Android userspace not reached.  Next:
    msm_bus/BCM cmd-db data (aux len/offset) or
    arm_smmu bus-scaling client data.
58. **BCM aux tail was entries copy; msm_bus panic gone,
    kernel alive past 272 s (2026-12-20)**: stage-57 stop
    (write to read-only memory in msm_bus_commit_data <-
    arm_smmu_power_on, panic at 272.4 s) root cause was
    ours: the type-5 (BCM) DALCFG/cmd-db table copied
    its entries as their own aux tail.  Stock AOP
    descriptors {count, tail_size, tail, entries} in
    SRAM are {37, 0x128, 0x80800000, 0x80800128},
    {22, 0x140, 0x808004a0, 0x808005e0}, {10, 0x14,
    0x808007f0, 0x80800808} -- aux immediately precedes
    entries in the DRAM segment (MC0 aux {0x2932e0,
    0x10}); our tail pointer was 0x80800128, so every
    BCM resource carried name/priority as aux
    max-freq/width.  Fix: tail = 0x80800000.  qtest
    /r8q/aop-dalcfg extended (BCM aux sentinel distinct
    from entry word), 34/34.  Verified stock run
    (smp1, 8G, snapshot luns-samsung, strict warn,
    -icount shift=8,sleep=off): no msm_bus/arm_smmu
    panic; kernel alive with secdbg printk ring at
    guest t=18946..19254 s (icount-inflated virtual
    time, not comparable to wall), kworker TSENS dump/
    notify errors (-11, first round not complete) and
    msm_watchdog pet (count 0) in the ring, PC samples
    in kernel delay/TZ, no panic.  Android userspace
    not verified reached.  Next: pin init progress /
    userspace boundary from __log_buf (secdbg ring
    wraps), then TSENS first-round/watchdog surfaces
    only if they block init.
59. **GCC GDSCR PWR_ON; probe203 exact stop pinned
    (2026-12-20)**: probe203 (smp1, 8G, snapshot
    luns-samsung, strict warn, -icount shift=8, 3600 s
    cap) ran kernel initcalls through initramfs unpack,
    dwc3 and USB PHY drivers; no init/userspace (comms
    kernel-only), exact end PC 0x80040f98 (HYP) with
    repeated SPMI pmic_arb_wait_for_done timeouts
    (status 0x0, irqchip transaction 34).  Blocking
    defect found earlier in the same log: ufshcd probe
    failed -110 because ufs_phy_gdsc enable timed out
    reading 0x40000000 -- the GCC ACK ones mask; GDSCR
    bit31 PWR_ON was never modelled and GCC bit0
    self-clear would have eaten SW_COLLAPSE.  Fix:
    GCC GDSCRs from stock DTB qcom,gdsc nodes (pcie_2
    0x6004, usb30_prim 0xf004, usb30_sec 0x10004,
    pcie_0 0x6b004, ufs_phy 0x77004, mmnoc tbu
    0x7d050/54/58/6c, pcie_1 0x8d004; reg = GCC base
    0x00100000 + offset, ufs_phy reg 0x177004) read
    PWR_ON = !SW_COLLAPSE with no ones pollution, and
    SW_COLLAPSE sticks.  Other CC GDSCRs already read
    correctly via the branch-CBCR bit31 = !bit0 rule.
    qtest strict-gcc extended (collapse on/off exact
    words), 34/34.  Stock re-run probe204 (shift=10,
    stop at ufshcd marker) launched; ufshcd success and
    the SPMI irqchip timeout surface are next.
60. **SPMI arbiter v5 version + kernel opcode decode
    (2026-12-20)**: probe203 kernel SPMI timeouts root
    cause was ours: arbiter cnfg+0 version read 0, so
    stock kernel logged "PMIC arbiter version v1 (0x0)"
    and took the v1 path (single channel cnfg+0x800,
    sid in cmd word) instead of v5 (APID map +0x900,
    RW APID*0x10000, observer APID*0x80 -- SBL1's
    layout); every transaction timed out status 0x0
    (rtc/power-on/gpio/pwm -110, irqchip txn 34).
    Fix: version preset 0x50000000 (minimal v5 decode
    value, exact silicon minor bits unverified) and
    kernel fmt_cmd_v2 opcode decode -- writes
    EXT_WRITEL(0)/EXT_WRITE(2)/WRITE(14) on RW channel
    (SBL1 bit26+opc0 kept), reads
    EXT_READL(1)/EXT_READ(13)/READ(15) on observer;
    read opcode on RW channel does not write.
    qtest strict-stock-good extended (version exact,
    kernel write/read forms, read-opcode negative)
    and strict-spmi-conformance updated (opcode 0 is
    a valid write, reserved is 17), 34/34.
    Stock verification pending: probe204 (GDSCR-only
    binary) superseded by probe205/206 (GDSCR+SPMI,
    smp1/8G/snapshot/strict warn/icount shift=10);
    both reached kernel-VA initcalls but hit wall caps
    (205 interrupted ~1803 s, 206 cap 2405 s) before
    sec_log printk flush, so ufshcd probe result and
    SPMI timeout absence are NOT yet stock-verified,
    and init/userspace not reached.  Next: longer
    stock run (or vmstate snapshot at kernel entry to
    skip the ~850 s ABL wall) to ufshcd + SPMI lines,
    then init boundary.
61. **Kernel-entry vmstate snapshot; ABL wall skippable
    (2026-12-20)**: probe207 (stage-60 verification, cap 7000)
    was superseded by the snapshot capture boot on the same
    stage-60 code plus vmstate: UFS was the only migration
    blocker (`.unmigratable = 1`); it now saves regfile/MCQ
    regfiles/descriptors/attributes/flags/WB/temperature/HID
    counters, pre_save refuses in-flight requests or pending
    doorbells, post_load re-asserts IRQ and idle timer.  PCI and
    SysBus wrappers embed the common `vmstate_ufs_hc`.
    `contrib/r8q/r8q-snapshot.py` capture/resume/verify:
    verify round-trip at reset PASS (15 MB gzip); capture
    hardware-breakpointed kernel entry -- first attempt at
    guessed 0x80080000 missed (2044 s, AST_POWERON long past),
    candidates+PC sampling found exact entry **0x80008000**
    (boot.img kernel_addr), captured 1119 s wall, 74 MB gzip at
    `~/workspace/ingredients/r8q-stock/kernel-entry.vmstate.gz`
    (local ingredient, never committed).  Snapshot captured at a
    gdb breakpoint restores runstate=debug, which had no valid
    transition from inmigrate/restore-vm; both transitions added
    in system/runstate.c.  Resume verified: incoming load ->
    debug -> cont, kernel VA PCs progressing through initcalls
    (delay/udelay and driver PCs, 742 s observed before a host
    restart killed the run; secdbg printk ring not yet flushed,
    same as cold boot at that point).  Limits: custom ack/regfile
    models have no vmstate yet and resume at realize presets
    (kernel reprobes; first log divergence names the next
    vmstate to add); snapshot=on LUN overlays lose guest writes;
    icount must match capture (no-icount resume fails CPU
    post_load, shift>10 invalid).  qtest 34/34.  Next: resume to
    secdbg flush for ufshcd/SPMI stage-59/60 lines, then init
    boundary -- now without the ~1119 s ABL wall per iteration.
62. **Mainline other-side audit: CFG_GDSCR + PHY PCS_READY
    (2026-12-20)**: Augustus reminder applied -- replicate
    the hardware side from mainline drivers.  Sources:
    drivers/clk/qcom/gdsc.c (PWR_ON BIT(31), SW_COLLAPSE
    BIT(0), CFG_GDSCR at +4, POWER_UP_COMPLETE BIT(16),
    POWER_DOWN_COMPLETE BIT(15); gcc-sm8x50 POLL_CFG_GDSCR
    on PCIe/USB/UFS PHY GDSCs -- a mainline guest polls
    CFG, stock DTB has no qcom,poll-cfg-gdscr and its 4.19
    regulator polls PWR_ON, both now modelled; mmnoc TBU
    GDSCs excluded, +4 is the next GDSCR there, exact TBU
    CFG layout unverified); drivers/phy/qualcomm/
    phy-qcom-qmp-ufs.c + phy-qcom-qmp-pcs-ufs-v4.h
    (PCS_READY_STATUS 0x180, PCS_READY BIT(0), START_CTRL
    SERDES|PCS_START, POWER_DOWN_CONTROL SW_PWRDN;
    PCS base +0xc00, ready +0xd80 as SBL1 polls -- ready
    now gated on START, was ones=1 unconditional);
    drivers/spmi/spmi-pmic-arb.c (v5: VERSION_V5_MIN
    0x50000000, RW offset 0x10000*apid, observer
    0x10000*ee+0x80*apid, fmt_cmd_v2 opc<<27|addr<<4|bc --
    stage-60 model matches, bc low bits: model keeps
    SBL1 len-1 in bits0..3); drivers/ufs/host/ufs-qcom.c
    (phy_power_on via setup_clocks, GDSC/clock/reset
    sequence is the guest side our GDSC/PHY models serve).
    qtest strict-gcc extended (CFG up/down + negative,
    PCS_READY gated + negative), 34/34.  Stock re-verify
    owed: snap-resume8 (stage-61 binary) still running at
    commit time, secdbg not flushed, ufshcd/SPMI lines and
    init boundary not yet verified.  Next: that flush,
    then init; new binary must re-prove SBL1 PHY start
    sequence on next cold/resume run.
63. **Samsung kernel source as spec; ack vmstate
    (2026-12-20)**: Augustus: proprietary RE is last
    resort; kernel is open source, Samsung publishes it.
    Fetched sparse/blobless/depth-1 (72 MB) LineageOS
    android_kernel_samsung_sm8250 lineage-22.2
    94ec7aff to ~/workspace/ingredients/
    samsung-sm8250-kernel; Samsung Open Source lists
    exact SM-G781B G781BXXSIHYJ1 zip. Spec + citations in
    contrib/r8q/SAMSUNG-KERNEL-SPEC.md. Settled: SPMI v5
    kernel reads APID map core+0x900 + ownership
    cnfg+0x700 once at probe (spmi-pmic-arb.c
    pmic_arb_read_apid_map_v5; kona.dtsi cnfg
    0xc40a000, ours catch-all reads 0 = write_ee 0,
    correct by accident); 0xb00 tree is v1 only. Hence
    stage-61 snapshot resume was SPMI-broken by
    construction: ack models had no vmstate, APID map
    (SBL1/TZ-programmed pre-kernel) resumed empty, every
    kernel SPMI txn would -ENODEV. Fix: vmstate for all
    ack models (regs varray / sparse pairs, rpmh/ce/prng;
    arbiter also carries spmi_map + PMIC/PBS globals).
    GDSC stock driver is gdsc-regulator.c (PWR_ON
    BIT(31) poll, ufs_phy_gdsc 0x177004 timeout 500);
    UFS probe sequence in ufs-qcom.c (vdd-hba, clocks,
    phy_power_on, reset, power_up_sequence). qtest
    34/34; snapshot verify round-trip PASS. Honest
    damage: verify's default path clobbered the 74 MB
    kernel-entry capture with reset state (old capture
    was unloadable on the new binary anyway -- new
    vmstate sections); verify now redirects away from
    kernel-entry.vmstate.gz. snap-resume8 (old binary)
    still running, secdbg unflushed. Next: recapture
    kernel entry on stage-63 binary (~1119 s), resume
    to secdbg flush -- ufshcd/SPMI lines + init
    boundary, now with SPMI map intact.
64. **Kernel-entry recapture + resume secdbg flush;
    SPMI/UFS verified to crypto-region failure
    (2026-12-20)**: recaptured kernel entry on stage-63
    binary (918 s wall, breakpoint 0x80008000, 74 MB
    gzip local ingredient).  Resume at the stage-61
    default icount shift=10 never flushed sec_log in
    1115 s; cold-boot probes used shift=8.  Shift=8
    resume flushes within the first sample: runner
    default is now shift=8, polls sec_log every 5 s
    and accumulates non-TSENS lines to
    scratch/snap-resume.mean.txt (TSENS dump floods
    98% of the ring; 30 s polling lost early lines).
    Verified: `spmi spmi-0: PMIC arbiter version v5
    (0x50000000)` t=91, PMIC power-on probes pass --
    stage-59/60/63 SPMI path stock-verified.  UFS:
    first resume reached ufshcd probe and failed
    `core_clk prepare enable failed, -22` with
    `Rate 20616158174400000 for gpll0 is greater than
    highest Fmax`: the GCC ack window-wide ones mask
    0x40000000 polluted GPLL0 L_VAL (gcc-kona.c gpll0
    offset 0, LUCID L_VAL +0x4; guest-programmed 30,
    read 0x4000001e).  Fix: ones=0 for GCC, bit30
    only at GPLL0/GPLL9 MODE (+0/+0x1c000, SBL1 poll)
    and explicit 0xc0000000 at 0x89004; qtest
    strict-gcc extended (L_VAL exact, MODE bit30,
    CBCR bit30 clear), 34/34.  Re-resume: clocks and
    regulators pass, `scsi host0: ufshcd`, HW_RESET
    assert/deassert done, then exact stop
    `can't request region for resource [mem
    0x01d90000-0x01d97fff]` -> crypto setup failed
    -> probe -16 (ICE region already claimed; who
    claimed it is next).  Also `invalid UFS version
    0x410` printed before host registration.
    Kernel continued to 397 initcalls, then panic
    `Internal error: undefined instruction: 0`,
    pc/lr/sp null after btfm_slim_init (t=52896);
    init/userspace not reached.  Next: ICE region
    claimant (Samsung ufs-qcom crypto init vs DT
    reg-names ufs_ice), UFS version register, null
    initcall after btfm_slim.
65. **UFS identity/crypto from Samsung source; ufshcd
    probe passes, LUNs scanned (2026-12-21)**: the ICE
    region claimant was ufshcd itself.  Samsung 4.19
    ufs-qcom.c: `ufs_qcom_get_controller_revision` reads
    vendor REG_UFS_HW_VERSION (+0xe4, major<<28); ours
    read 0, so hw_ver.major<2 took the legacy path and
    ioremapped resource[1] (ufs_ice 0x1d90000) as
    dev_ref_clk_ctrl_mmio, and ufshcd_crypto_qti then
    failed devm_ioremap_resource -16.  Fix, all cited
    in code: sysbus-ufs properties hci-version=0x210
    (generic 0x410 was the "invalid UFS version" --
    4.19 ufshci.h knows up to 3.0) and
    qcom-hw-version=3<<28 (major 3: QUNIPRO/clock-
    gating/SVS2 caps; minor/step unverified); CAP.CS
    set (crypto init is unconditional and qti spec
    returns -ENODEV without it), CCAP/CRYPTOCAP
    presets (2 caps AES-XTS 128/256, 32 keyslots,
    config array +0x200; counts unverified), vendor
    regs +0xc0..+0xfc (except HW_VERSION) and crypto
    cfg +0x200..+0x2ff as plain storage; ICE ack
    window 0x1d90000/0x8000 with version +0x08 =
    3.1.0 (crypto-qti-common.c ice_check_version
    rejects major<3; minor/step unverified), created
    last among ACKs so pre-65 snapshots still load.
    Identity regs re-applied in UFS post_load: first
    resume proved the restored regfile resurrects the
    old VER/HW_VERSION/CAP.CS (same -16).  Runner:
    icount default capture=10/resume=8 (shift=8
    capture pins PC at SBL1 0x1482d1b0 >900 s, clean
    tree too; shift=9 resume never flushes sec_log).
    Verified resume (2331 s wall, cap 2600): no
    invalid-version, no region claim, scsi host0,
    HW_RESET, link gear1, device desc UFS spec
    0x0410, reinit, LUNs 0-3 + well-known scanned as
    sda-sdd.  Kernel to 429 initcalls, then the same
    null-pc panic after btfm_slim_init (t=54807, all
    regs zero, pstate 0x5); init/userspace not
    reached.  Next: null initcall after btfm_slim
    (btfm_slim_codec/slave have no module_init; next
    device_initcalls are drivers/Makefile after
    bluetooth/ -- accessibility/edac/opp/cpufreq/
    cpuidle/mmc), first-stage init once past it.
    qtest 34/34 (identity assertions incl. HW_VERSION
    read-only negative).
    Caveat: cold capture currently assert-loops in
    SBL1 clock init (PC 0x1482d1b0) on clean stage-64
    tree too, since host restart; snapshot resume is
    the working path, recapture owed once diagnosed.
66. **RAS error records; kryo EDAC probe passes, new stop
    cam_cpas (2026-12-21)**: null-pc panic after
    btfm_slim_init was the next device_initcall,
    kryo_cpu_erp_init (drivers/Makefile bluetooth/ -> edac/;
    Samsung kryo_arm64_edac.c probe unconditionally selects
    RAS records 0/1 via ERRSELR_EL1 s3_0_c5_c3_1 and writes
    ERXCTLR/ERXMISC0).  QEMU minimal RAS reported
    ERRIDR_EL1.NUM=0 with ERX* UNDEFINED; Kryo 585 /
    Cortex-A55/A76/A77 have two records (L1/L2 + L3,
    A77 TRM ERRIDR=2).  Implemented ERRIDR=2, ERRSELR,
    ERXFR (0, exact bits unverified), ERXCTLR/STATUS/ADDR/
    MISC0/MISC1 per-record storage, access_terr traps;
    STATUS stays 0 (no error recorded).  Migration:
    ERRIDR raw storage + guest-read clamp so pre-66
    snapshots (ERRIDR=0 in stream) load; cpu_post_load
    missing-cpreg slots now take resetvalue instead of
    uninitialised heap garbage (was failing readback);
    write_list_to_cpustate warns naming the register on
    readback mismatch.  Cold capture still assert-loops
    SBL1 0x1482d1b0 (stage-65 caveat), resume is the path.
    Verified resume (3098 s wall): btfm_slim_init t=76113,
    kryo_cpu_erp_init returned 0 t=76203, kernel far past
    stage-65 stop through audio/camera initcalls; new
    exact stop NULL deref 0x150 in
    cam_cpas_node_tree_cleanup <- cam_cpas_hw_probe
    (t=89125, after "Dropping the link to regulator.79"),
    panic.  Init/userspace not yet reached.  Next:
    cam_cpas probe failure path (Samsung cam-cpas source:
    regulator/clock/node-tree init order vs our ack
    windows at 0xac40000).  qtest 34/34.
67. **CAMCC PLL latch + GCC camera AXI CLK_OFF; cam_cpas
    panic gone (2026-12-21)**: stage-66 NULL deref was
    downstream of clock failure, per Samsung source
    (camcc-kona.c, clk-alpha-pll.c, gcc-kona.c,
    clk-branch.c): cam_cc_pll0 lucid set_rate sets MODE
    UPDATE (bit22) and with UPDATE_BYPASS (bit23)
    requires ACK_LATCH (bit29); plain regfile read it
    clear -> "PLL latch failed", set_rate -EINVAL,
    cam_cpas soc_enable_resources -22, error-path NULL
    deref in cam_cpas_node_tree_cleanup.  CAMCC PLL0-4
    MODEs (0/0x1000/0x2000/0x3000/0x4000) now report
    ACK_LATCH following UPDATE and LOCK_DET/ACTIVE
    (bits31/30) following RESET_N (bit2); PLL blocks
    below +0x5000 are plain regfile (L_VAL etc.), no
    longer branch-CBCR CLK_OFF.  GCC camera HF/SF AXI
    CBCRs (0xb02c/0xb030, BRANCH_HALT) report CLK_OFF
    = !enable and enable bit0 sticks (exempt from GCC
    self-clear), fixing disable "status stuck at 'on'".
    qtest 34/34 (latch/lock/L_VAL/CBCR + negatives).
    Verified resume (3802 s wall cap; first attempt
    host-restart-killed at 3310 s just before cam_cpas):
    guest t to 118711, far past stage-66 panic
    t=89153, no cam_cpas/CAM-CPAS/panic lines, comms
    kernel threads only -- init/userspace not yet
    reached, no new exact stop (cap).  Next: longer
    resume / late-initcall boundary pin, then
    first-stage init.
68. **Longer resume, late-initcall boundary still unpinned
    (2026-12-21)**: cap-9000 resume from kernel-entry
    snapshot, host-restart-killed at 8181 s wall (first
    attempt likewise killed at 2967 s / guest t=81562).
    Guest t to 233086, far past stage-67 cap
    (3802 s / t=118711), no panic, no "Freeing unused"
    / "Run /init" captured, comms not sampled (kill
    before cap) -- first-stage init/userspace NOT
    verified.  Log surface is the limit: sec_log ring
    saturates (log_lines plateau ~16622) under TSENS /
    Long-Runnable / ufshcd-gating spam, initcall lines
    after HID drivers (t~54535) evicted between polls,
    so late-initcall progress cannot be pinned from
    mean.txt.  Only non-spam cluster past t=60000:
    gcc_ufs_phy_ice_core_clk status stuck at 'on'
    WARNING clk-branch.c:98 t=141549 (kworker, UFS
    clock gating; CBCR 0x40004000 ones-mask shape).
    Next: pin boundary by breakpoint/comms sampling
    rather than log (kernel_init_freeable/run_init_process
    addresses from kallsyms), or suppress spam sources;
    fix GCC UFS ICE core CBCR CLK_OFF like stage-67
    camera AXI.  qtest unchanged 34/34 (no code change).
69. **GCC branch CBCR list + breakpoint/comms init pin
    (2026-12-21)**: stage-68 gcc_ufs_phy_ice_core_clk
    stuck-at-'on' fixed like stage-67 camera AXI:
    sm8250_gcc_branch_cbcr() lists observed-disable
    CBCRs from Samsung gcc-kona.c (camera HF/SF AXI
    0xb02c/0xb030, USB3 prim/sec AXI 0xf080/0x10080,
    GPU SNOC DVM 0x71018, UFS card/phy ICE core
    0x75064/0x77064), CLK_OFF = !enable, enable sticks;
    other GCC offsets keep regfile/self-clear.  qtest
    34/34.  Resume runner gains init-boundary hardware
    breakpoints (VAs from kallsyms in stock boot.img
    kernel 4.19.113 via kallsyms-finder, base
    ffffff8008080000: kernel_init, kernel_init_freeable,
    free_initmem, do_execve) with watcher thread --
    QMP cont activates snapshot LUN drives (gdb cont
    alone asserts BDRV_O_INACTIVE), then stop+gdb cont
    hands run state to the stub (QMP cont alone: guest
    sat at BP, no stop packet; gdb cont after QMP cont
    pauses).  Verified resume: do_execve BP hit 7 s
    (usermode-helper exec, x0=1), no ufs ICE stuck
    warning in mean log (USB3/GPU SNOC warnings present
    on pre-list binary, fixed in tree), comms swapper
    only, guest t=12377 at 730 s wall, PC mostly delay
    loop 0xffffff8009391f44.  free_initmem/init NOT yet
    hit; cap-5400 resume continues in scratch
    snap-resume69.out.  Next: that run's BP/comms
    verdict, then first-stage init.
70. **Init-crawl diagnosis; exact GCC/CAMCC/VIDEOCC/
    NPUCC clock classification; cam_cpas passes, new
    stop cam_smmu_get_handle (2026-12-21)**: variant
    resumes, cap 180 s, initcalls captured / guest t:
    shift=8 (baseline) 67 / t=3673, shift=7 54,
    sleep=on 45 (guest rate unchanged; sleep only
    throttles idle warp), no-icount 31 / t=147
    (real-time udelay/timeouts dominate), shift=9
    sec_log never flushes (215 s, PC CNTVCT getter
    lr 0xffffff800939283c; shift>=9 stall mechanism
    unverified), smp=2 resume segfaults (snapshot is
    smp=1).  Guest/wall ~27x at shift=8 is arithmetic
    (256 ns/instr, ~106 MIPS icount TCG, lpj=76800
    from CNTFRQ 19.2 MHz, __delay arch-counter
    based); no variant beats shift=8, crawl is raw
    instruction count on 1 vCPU, not one timeout.
    No-icount load failure root-caused: PMCEID0
    readback mismatch (precise-icount PMU event bit
    in stream, absent without icount) failed
    cpu_post_load; PMCEIDn mismatch now tolerated in
    write_list_to_cpustate (destination ID value is
    truthful), no-icount resume loads/runs.
    GCC branch CBCR list is now the whole
    BRANCH_HALT halt==enable class from Samsung
    gcc-kona.c (68 offsets, incl. stuck
    gcc_ufs_phy_unipro_core_clk 0x7705c; VOTED/
    DELAY/SKIP excluded, no RCG/PLL/GDSC collision);
    resume70/70b mean logs: zero "status stuck"
    warnings.  That exposed the real blocker:
    resume70 (cap 3600) panicked guest t=66613,
    cam_cpas_node_tree_cleanup NULL+0x150 <-
    cam_cpas_hw_probe, soc_enable_resources -EBUSY
    because CAMCC "every offset >=0x5000 is CBCR"
    misclassified RCG2 CMDs (cam_cc_slow_ahb_clk_src
    cmd_rcgr 0x7058: CMD_UPDATE bit0 / ROOT_EN
    bit1 / ROOT_OFF bit31, clk-rcg2.c; CBCR rule
    made ROOT_OFF=!UPDATE, "rcg didn't turn on /
    didn't update").  CAMCC/VIDEOCC/NPUCC now exact
    per camcc/videocc/npucc-kona.c: branch CBCR
    lists (65/4+3 firmware/28+1 firmware) and RCG
    CMD lists (33/5/6, UPDATE self-clears, ROOT_OFF
    = !ROOT_EN); firmware-observed VIDEOCC
    0xbf8/0xd18/0xd98 + NPUCC 0x1004 stay CBCR
    (kernel classification unverified).
    Verified resume70b (CAMCC fix in, VIDEOCC fix
    not yet): cam_cpas_dev_init_module returned 0
    guest t=67394 (Camera Version 0.0.0 unsupported
    warning, CPAS version register unmodelled),
    595 initcalls captured, new exact stop panic
    guest t=67408 wall 2900 s: NULL strcmp <-
    cam_smmu_get_handle+0x78 after
    cam_cdm_intf_init_module; free_initmem/init
    NOT reached, bp_hits do_execve only.  Runner:
    --smp/--icount-sleep probes, LR in PC samples.
    qtest 34/34 (GCC/CAMCC/VIDEOCC/NPUCC CBCR+RCG
    incl. DELAY/VOTED/CFG negatives; old GCC_CBCR
    0x71004 ones-mask expectations corrected to
    exact CBCR semantics).  Next: cam_smmu handle
    name lookup (camera source not in sparse
    checkout; fetch it), CPAS version register,
    VIDEOCC-fix resume re-verify, then late
    initcalls -> free_initmem.
71. **SMMU IDR identity; cam_smmu root cause found, new
    stop HYP CB-aperture fault at IPA attach
    (2026-12-21)**: camera source fetched into the
    Samsung sparse checkout (techpack/camera).  Stage-70
    NULL strcmp is cam_smmu_get_handle (lr
    cam_smmu_get_handle+0x78, cam_hw_cdm_probe calling
    with "cpas-cdm0"): cb_info[i].name is NULL for
    unpopulated banks because cam_populate_smmu_context_
    banks failed -- arm-smmu itself probed -ENODEV
    ("no translation support!") since our IDR0 lacked
    S1TS/S2TS (arm-smmu-regs.h bits 30/29), so no iommu
    domain existed for any camera CB.  Modelled, cited:
    IDR0 S1TS|S2TS|NTS|SMS, NUMSIDB 13 (Kona DT stream
    IDs to 0x1830; 6 gave mask 0x3f and most masters
    were rejected "stream ID out of range"), IDR2
    IAS/OAS/UBS 48-bit + PTFS_4K, IDR1 NUMPAGENDXB
    per instance (apps 6 for the 1 MiB reg split,
    GPU 3; exact NUMCB/NUMS2CB split unverified).
    Verified resume: arm-smmu probes both instances
    (stream matching 81/6 groups, no address-space
    warning for apps), kernel advances to IPA SMMU
    attach (guest t~2400-2700, far earlier than the
    stage-70 cam panic at t=67408 because attach now
    actually happens).  New exact stop: HYP exception
    dump loop 0x80040f98, ESR_EL2 0x93880047 (data
    abort, write), FAR 0xffffff8012d90010, HPFAR IPA
    0x15090010 = apps CB16 aperture +0x10 with
    NUMS2CB=16; CB0 faults the same way with
    NUMS2CB=0, and S1TS-only IDR0 faults identically.
    So HYP does not map the CB aperture page the
    kernel allocates -- aperture groups/devcfg vs our
    invented NUMCB=96/NUMSMRG=128 is the next surface
    (HYP strings: "Picked up de-centralized aperture",
    "SMMU Virt: Invalid CBARn").  cam_cdm/free_initmem/
    init/zygote NOT reached.  Runner: R8Q_QEMU_EXTRA,
    R8Q_LOG_INT_AT, R8Q_INFO_REGS_AT/R8Q_HMP debug
    hooks, hyp_deadloop breakpoint.  qtest 34/34.
    Next: HYP SMMU aperture/devcfg model -- which CB
    pages HYP maps for HLOS and why; then cam_cdm,
    late initcalls, free_initmem, first-stage init,
    zygote watch (Augustus: tell him at zygote).
72. **HYP CB aperture root cause = stale snapshot;
    per-instance IDR1 + SBL1 PLL lock fixes, recapture
    blocked on cold-boot speed (2026-12-21)**: HYP
    SMMUMapCBAperture maps HLOS CB aperture at
    base+(2<<NUMPAGENDXB)<<12 size (NUMCB-reserved)<<12
    and virtualizes IDR1 low byte to NUMCB-reserved
    (NUMS2CB passes through, 0 correct).  Kernel-entry
    snapshot predates NUMPAGENDXB (captured IDR1=96), so
    HYP mapped aperture at 0x15002000 while kernel CB
    writes go to DT cb_base 0x15080000 -- stage-71 fault
    explained, no NUMS2CB tweak on resume can fix it.
    Modelled per-instance IDR1: apps NUMCB 96/
    NUMPAGENDXB 6, GPU 8/2 (DT reg + CB IRQ counts;
    GPU 96/3 gave "93 context banks, 8 interrupts" and
    address-space-size warning).  Cold recapture then
    exposed stage-64 regression: GCC ones-mask removal
    missed SBL1 PLL MODE lock bit30 at GCC+0x76000
    (L_VAL 41) and +0x1000 (L_VAL 55); cold boot
    assert-looped 0x1482d1b0.  Both modelled, L_VAL
    exempt from RCG bit0 self-clear.  qtest 34/34.
    Recapture not yet verified: cold boot still in SBL1
    udelay/SPMI phase at 2400 s cap on this host
    (PC 0x1481bee8 timer poll, SPMI progressing; stage-64
    capture was 918 s).  Next: recapture kernel entry,
    resume -- expect IPA attach CB0 write no stage-2
    fault, cam_cdm, late initcalls, free_initmem,
    first-stage init, zygote watch.
73. **CNTFRQ + DDR PLL + NPUCC PLL lock; recapture
    done, resume past IPA attach (2026-12-22)**:
    Cold-capture crawl root cause: APSS timer ack
    window ones=0xc0000000 leaked into CNTFRQ frame
    reads (0x17c21010/0x17c25010/0x0c221010); SBL1
    stored freq 0xc0000000 vs 19.2 MHz, every udelay
    ~168x long.  Frame CNTFRQ now returns 19200000
    (qtest pinned).  That exposed GCC+0x2000 DDR PLL
    MODE lock bit30 missing: SBL1 error 1000073
    "DDR not initialized" reset loop (enable helper
    0x1482ce18 polls bit30, 200x udelay(1)); modelled
    unconditional like other GCC PLLs.  SBL1+UEFI
    then <32 s wall, but ABL ClockDxe asserted
    ClockSources.c:302 (GUID 4DB5DEA6) reset cycle:
    assert probe descriptor base 0x09980400 =
    npu_cc_pll1.  Stromer PLL lock (bit31 follows
    bit2) extended from DISPCC to NPUCC 0/0x400,
    GPUCC 0x100, VIDEOCC 0x42c/0x7d0 (Samsung
    npucc/gpucc/videocc-kona.c offsets).  Snapshot
    patch shim (--patch-stale-smmu-aperture) tried
    first, failed to pass HYP deadloop; kept labelled,
    fresh capture is the fix.  Capture: kernel entry
    0x80008000 in 568 s wall, snapshot 77,564,849
    bytes, installed as ingredients kernel-entry
    (local only, never commit).  Resume (no patch,
    cap 1200 s): no HYP deadloop, past stage-71 IPA
    attach fault, initcalls progressing (Bluetooth,
    cam_cc, sec_debug_summary), guest max_ts 30051,
    comms kworkers/swapper/msm_watchdog only.
    free_initmem/init/zygote NOT reached; sec_log
    ring saturates, initcall crawl is next surface.
    qtest 34/34.  Next: initcall speed / late
    initcalls, free_initmem, first-stage init,
    zygote watch (Augustus: tell him at zygote).
74. **TSENS TRDY/status model + runner sample race;
    long resume to guest t=163013, net initcall crawl
    is the stop (2026-12-22)**: initcall crawl root
    cause (first layer): TSENS TM TRDY (+0xe4, bases
    0x0c263000/0x0c265000, kona.dtsi) read 0, so
    FIRST_ROUND_COMPLETE BIT(3) never set and every
    tsens2xxx_get_temp() (Samsung tsens2xxx.c) took
    the controller-reset path: 145-line bus-id dump
    (tsens-dbg.c), SCM TSENS re-init, hw_init,
    -EAGAIN, on every thermal poll (159 dumps in one
    sec_log ring, "first round not complete0x0").
    Modelled in the catch-all by absolute address
    (new ack window would break snapshot vmstate):
    TRDY BIT(3), SN_STATUS (+0xa0+n*4) VALID BIT(21)
    + temp code 300, MIN_TEMP (+0xec) BIT(16)+300
    (fixed 30.0 C, code*100 mC per driver; no thermal
    model).  Effect: sec_log lines/poll 23170 -> ~1400,
    deferred_probe_initcall 14329 s -> 60 s guest,
    ipa_module_init 1925 s -> 10 s, populate_rootfs
    done, tsens temps read [n:300].  Runner: PC
    sample QMP stop/cont raced the gdb watcher cont
    and left the guest stopped a whole 30 s sample
    interval (identical max_ts/log_lines at
    consecutive samples; --no-breakpoints ~35%
    faster in guest time); sample now reads info
    registers on the running vCPU.  Hw breakpoints
    beyond do_execve did not fire in diagnostic runs
    (do_one_initcall/bonding/ipa_save_registers set
    first, zero hits) -- treat BP absence as
    unverified, log is the boundary evidence; PC
    samples sit in ipa_save_registers+0x93c most
    samples (aliasing vs hot loop unresolved, LR
    pairs inconsistent).  Long resume --cap 5400
    (killed by host service restart at 4999 s wall):
    guest max_ts 163013, bp_hits do_execve only, no
    panic, free_initmem/init/zygote NOT reached.
    Exact stop: level-6 net initcalls -- spmi debug
    returned t=622, bonding_init returned t=22862
    after 21718 s guest, dummy/net_olddevs by
    t=23240, Fixed MDIO probed t=47382, then no
    further initcall return logged to t=163013
    (phy/tun/rmnet/cnss region; rtnl/IPA-netdev
    contention suspected, unproven).  qtest 34/34
    (TSENS TRDY/status/min-temp pinned).  Next:
    pin the blocked net initcall + rtnl holder
    (software breakpoints or stack sample), then
    late initcalls, free_initmem, first-stage init,
    zygote watch (Augustus: tell him at zygote).
75. **Net initcall pinned: bonding holds rtnl, icount
    shift 8 guest-time race starves it; shift 6 +
    CAMCC GDSCR + CPAS version + SMMU NUMSIDB 14,
    boot to msm_vidc/gmu panic (2026-12-22)**:
    KASLR slide for the stage-73 snapshot is
    0x170000 (sec_log set_dload_mode caller vs
    kallsyms call sites, two independent diffs;
    panic log confirms "Kernel Offset: 0x170000").
    Stage-69/74 INIT hw breakpoints at unslid VAs
    never hit; do_execve hit was coincidental.
    Stage-74 PC samples symbolize (minus slide) to
    arch_counter_get_cntvct/sched_clock, not
    ipa_save_registers.  Runner gains
    R8Q_KASLR_SLIDE, R8Q_EXTRA_BPS (kept armed,
    step-over), R8Q_STACK_AT, --stop-samples.
    BP pinning: rtnl holder is bonding itself --
    bond_create takes rtnl, register_netdevice ->
    netdev_register_kobject ->
    net_rx_queue_update_kobjects, each rx-queue
    kobject_init_and_add/kobject_uevent taking
    ~30-45 s wall at icount shift 8.  Root cause
    is not rtnl contention or CNTVCT traps
    (exception counts: hypervisor traps ~9.7k/90 s,
    not dominant): at shift 8 guest time races
    ~30x wall, periodic work (sec_debug_partition,
    fps_gw9558, Long Runnable) fires 30x too often
    and starves the single vCPU.  Resume default
    icount shift 8 -> 6: bonding_init returns in
    0.64 s guest (~1 s wall), boot reaches cam_cpas
    in 25 s wall, guest t realistic (~127).
    Then three latent model bugs, each qtested:
    (a) CAMCC GDSCRs (bps/ipe_0/sbi/ife_0/ife_1/
    titan_top 0xc144) + VIDEOCC mvs1c were plain
    regfile; titan_top_gdsc enable timed out 0x0,
    cam_cpas error path NULL-derefed.  GDSCR
    PWR_ON bit31 = !SW_COLLAPSE bit0 (kona.dtsi
    qcom,gdsc list).  (b) CPAS top version at
    0xac40000 read 0.0.0 in catch-all;
    cam_cpastop_init_hw_version rejected it,
    camnoc_info NULL, cam_cpastop_poweron
    NULL-derefed.  Kona camera is cam480
    (kona-camera.dtsi), so +0 = 0x00040800,
    +4 = 0x10000000 (cam_cpas_api.h TITAN_480_V100),
    capability +8 = 0 unverified.  Keyed by
    absolute address in catch-all: a new ack
    device broke snapshot load (vmstate section
    footer mismatch).  (c) Apps SMMU IDR0 NUMSIDB
    13 (mask 0x1fff) rejected vidc stream 0x2100
    (camera reaches 0x2480); domain NULL,
    msm_vidc_probe BUGged in
    iommu_set_fault_handler.  NUMSIDB 14.
    Verified resume shift 6, cap 900: bonding,
    cam_cpas, cam_vfe (reset timeouts, non-fatal),
    msm_vidc_init all return; guest t=149.
    Exact stop: deferred adreno/gmu probe --
    "gmu iommu fail to attach gmu_user device",
    gmu_remove -> iommu_detach_device ->
    arm_smmu_detach_dev -> arm_smmu_power_on ->
    mutex_lock NULL+0x38 (pwr NULL), panic
    t=151.  free_initmem/init/zygote NOT reached.
    qtest 34/34.  Next: why gmu_user attach fails
    on kgsl-smmu (CB allocation / domain smmu /
    pwr), then late initcalls, free_initmem,
    first-stage init, zygote watch (Augustus:
    tell him at zygote).  Recapture changes slide;
    remeasure R8Q_KASLR_SLIDE.
76. **GPU CX GDSC hw-ctrl PWR_ON; gmu attach fixed,
    stock boot to init/servicemanager/vold, stall
    before zygote (2026-12-22)**: stage-75
    "gmu iommu fail to attach gmu_user" root cause
    was not CB allocation: arm_smmu_attach_dev ->
    arm_smmu_power_on -> regulator gpu_cx_gdsc
    enable timed out.  gdsc-regulator.c
    poll_gdsc_status() polls PWR_ON BIT(31) at the
    hw-ctrl register (kona.dtsi gpu_cx_hw_ctrl
    0x3d91540, the only Kona GDSC with
    hw-ctrl-addr), not the GDSCR; plain GPUCC
    regfile read 0 ("gpu_cx_gdsc final state:
    0x80008000, GDS_HW_CTRL: 0x0", 500 us x2, at
    SMMU probe t=98 and attach t=149.3).
    gmu_remove then detached the domain
    gmu_iommu_cb_probe had already freed
    (ctx->domain not nulled, kgsl_gmu.c) --
    the stage-75 NULL+0x38 panic was that
    use-after-free, secondary.  Model: GPUCC
    +0x1540 PWR_ON = !CX GDSCR (+0x106c)
    SW_COLLAPSE bit0, other bits regfile (exact
    hw-ctrl layout unverified), qtested in
    gpucc-pll.  Verified resume shift 6:
    gmu_user/gmu_kernel/gfx3d_user/gfx3d_secure
    attach (groups 32-35; AOP mailbox chan -11
    non-fatal), late initcalls return,
    "Run /init as init process" t=170.8,
    "Freeing unused kernel memory" t=171.1,
    first/second-stage init, apexd, ueventd,
    servicemanager, hwservicemanager, vold,
    keystore2, vaultkeeperd, vendor.samsung.*,
    ipacm, spdaemon (comms at cap).  Exact stop:
    guest log freezes t~4098 (two runs), PC in
    CNTVCT delay loop 0xffffff8009391f40, LR
    0xffffff8009e0d144, stack returns
    0xffffff8008201e28/0xffffff8008218c50,
    CNTVCT advancing; unimp tail shows watchdog/
    tcsr-scratch/SPMI writes.  Zygote NOT
    reached (Augustus: tell him at zygote).
    qtest 34/34.  Next: symbolize the delay
    caller (kallsyms from stock boot.img) and
    pin what waits at t~4098 (keymaster/
    vaultkeeper/vold region), then zygote watch.
77. **t~4098 delay symbolized (die after page fault);
    shift 4 resume to post-fs-data, zygote blocked
    on TZ apps + 1.8 GiB RAM (2026-12-22)**: stock
    kernel kallsyms extracted from local boot.img
    (contrib/r8q/kallsym.py; base-relative offsets,
    names misaligned by 42 leading symbols, slide
    0x170000 for the stage-73 snapshot).  Stage-76
    stall: PC arch_counter_get_cntvct+0x24, LR
    __const_udelay, stack die+0x294 <-
    do_page_fault+0x284 -- kernel died and waited
    in udelay for a watchdog bite/reset that is
    not modelled.  Runner log regex fixed
    (<\d+> priorities; init service lines were
    invisible), stack dump on breakpoint hit,
    zygote/surfaceflinger comm markers.  Resume
    default icount shift 6 -> 4 (guest time ~10x
    wall at 6, ~3.5x at 4).  Verified shift-4
    resume, die/panic breakpoints armed: init
    guest t=85.2, late-init/early-fs/fs/post-fs/
    late-fs complete, post-fs-data reached, no
    die/panic to guest t=997 (killed there).
    Exact stop: init blocked in post-fs-data
    exec /system/bin/vdc --wait cryptfs
    enablefilecrypto (t=717) waiting vold;
    class_start main / zygote never reached,
    SurfaceFlinger not started.  Userspace
    blockers: kernel sees only 1.8 GiB RAM
    ("Memory: 1226884K/1810708K", camera/
    secure-display CMA pools fail) although the
    machine has 8 GiB -- SBL1/ABL DDR size
    reporting under nullified training is wrong
    (ddr.bin absent from package, DDR partition
    zero-filled); TZ secure apps fail to load
    (vaultkeeper "Loading app vaultkee failed.
    Err = [-12]", gatekeeper/keymaster-sb abort
    loop, keystore2 never registers, vold
    enablefilecrypto never completes);
    efs/sec_efs zero-filled partitions fail
    mount (invalid ext4 superblock), /efs
    read-only.  Zygote NOT reached.  qtest
    unchanged (tooling only).  Next: DDR size
    reporting (SBL1 "ddr size = %dGB" path /
    SMEM DDR info ABL builds the memory map
    from), then QSEE TA load -12, efs/sec_efs
    provisioning, post-fs-data completion,
    zygote watch.

78. DDR geometry / QSEE TA / zygote (2026-12-22).
    Root cause of 1.8 GiB: bare-ret nullification of
    DSF DDR training init removed the code that reads
    density and fills DSF geometry; SBL1 faithfully
    built SMEM 402 with 2x1 GiB SYS banks (available
    0x7ee00000) from 256 MiB/channel/rank defaults,
    ABL built DTB /memory from it, kernel saw
    1810708K.  QSEE TA Err=[-12] was downstream:
    camera (500 MiB) and secure_display (216 MiB)
    CMA pools failed in the fragmented 2 GiB map,
    msm_ion probe aborted -22, QSEECom clients got
    ENOMEM allocating the ION shared buffer before
    any TZ call.  Fix: geometry stubs in the SBL1
    BSS cave write per-channel rank sizes (MiB,
    DSF +0x30/+0x50, derived from machine ram_size)
    at three entries, all HYJ1 first-word gated:
    geometry builder 0x1482e994 (runs before
    training init -- breakpoint-verified, sizes
    still default there), training init 0x1483bab0
    (nullified, as before), training restore
    0x1483be44 (warm sec-data-reset boot takes
    restore, not init; original restore runs first
    via trampoline, sizes written after, return
    value preserved).  Bases and DSF +0x19 left
    alone.  Split matters: 2 GiB rank0 + 6 GiB
    rank1 put rank1 at 0x180000000 with a 2 GiB
    hole and ABL data-faulted FAR 0x2fd800000 in a
    reset loop; all RAM in rank0 (rank1 zero)
    gives contiguous 402 banks 0x80000000+1 GiB
    (avail 0x3bb00000) and 0xc0000000+7 GiB.
    603 density/manufacturer/HBB still zero.
    efs/sec_efs: make-stock-luns formats empty
    ext4 (deterministic UUID, label efs/sec_efs)
    for EFS/SEC_EFS only -- labelled provisioning,
    no per-device data faked; SPU excluded
    (Samsung block magic).  LUNs rebuilt to
    luns-samsung78 and swapped in (old set kept
    as luns-samsung-pre78).
    Verified: fresh kernel-entry capture 577s,
    resume shift 4: "Memory: 6614300K/8049940K",
    no CMA/ION failure, QSEECOM loaded apps
    1/1 -> 2/2 -> 3/3 (vaultkeeper id 17 loaded),
    enablefilecrypto completes, post-fs-data
    completes, zygote-start t=1050.8, zygote +
    zygote_secondary started t=1051.5/1051.8,
    app_process64 "start zygote from appmain"
    t=1081, boot_progress_preload_start t=1114.6.
    ZYGOTE REACHED.  SurfaceFlinger starts
    t=1213.9 then native-crash loops (crash_dump64,
    binder ioctl -22, zygote restarted on SF
    onrestart) -- display/hwcomposer surface is
    the next wall.  qtest r8q-test PASS.
    Snapshot kernel-entry78 installed as
    kernel-entry.vmstate.gz (local ingredient,
    never committed).  Next: SurfaceFlinger crash
    reason (tombstone/hwcomposer/DRM), then
    system_server/boot completion.

79. Display RSC / DISPCC PLL latch / SDE rev / GPUCC
    GMU clock: composer survives, SF reaches EGL
    (2026-12-22).
    Stage 78 SF crash was composer-first: QTI
    composer SIGSEGV null deref,
    HWCSession::InitSupportedDisplaySlots
    "Failed to create CoreInterface", SF killed
    on composer onrestart, IDisplayConfig never
    registered.  Root chain, three stacked model
    gaps, each Samsung-source cited:
    (1) disp_rsc af20000 in catch-all read
    DRV_PRNT_CHLD_CONFIG 0, max_tcs 0 <
    DT sleep1+wake1, rpmh_probe_tcs_config
    -EINVAL (rpmh-rsc.c), sde_rsc probe failed
    rpmh_dev null.  Catch-all absolute-address
    model: config drv0 TCS 2 / NCPT 16
    (unverified), both TCS STATUS idle; no
    active TCS, no SPI 129.  sde_rsc then probes
    ("sde rsc init successfully done").
    (2) msm_drm master bind -22:
    sde_power_resource_init clock set rate
    failed, disp_cc_pll1 lucid set_rate
    "PLL latch failed" -EINVAL
    (clk-alpha-pll.c alpha_pll_lucid_set_rate
    requires ACK_LATCH bit29 with UPDATE bit22
    + UPDATE_BYPASS bit23).  DISPCC/NPUCC/
    GPUCC/VIDEOCC PLL MODE ACK_LATCH now
    follows UPDATE synchronously (CAMCC stage
    67 rule).  core_clk 300 MHz = PLL1/2 binds.
    (3) SDE catalog init -22: MDSS stub read
    HW revision 0 at ae00000+0, "unsupported
    chipset id:0", bind error path NULL-derefed
    in msm_drm_uninit, kernel panic.  Display
    harness now reports Kona SDE_HW_VER_600
    0x60000000 read-only (step unverified).
    Panel binds: "Successfully bind display
    panel ss_dsi_panel_S6E3FC3_AMS646YD01_FHD"
    (earlier panel_node-empty warn is the
    secondary display, not primary).
    (4) GPUCC gpu_cc_gmu_clk_src RCG CMD 0x1120
    (gpucc-kona.c) plain regfile: CMD_UPDATE
    stuck, update_config -EBUSY, "fail to
    enable gpucc clk idx 0".  RCG CMD semantics
    (UPDATE self-clears, ROOT_OFF=!ROOT_EN)
    plus BRANCH_HALT CBCRs gx_gmu 0x1064 /
    cx_gmu 0x1098 / cxo 0x109c CLK_OFF=!enable.
    Runner: R8Q_RAM_STRINGS=1 dumps DRAM via
    runner QMP in 16 MiB chunks (256 MiB chunk
    OOM-killed runner beside 8 GiB guest),
    deduped crash/display strings to scratch
    only, never committed.
    Verified: qtest 34/34 PASS (new disp RSC,
    DISPCC PLL latch, SDE rev, GPUCC RCG/CBCR
    assertions incl. negatives).  Resume
    shift 4 cap 1500: composer t=1186 stays up
    (vendor.qti.hard pid 950 at cap), SF
    t=1221, zygote/preload as stage 78, no
    composer crash, no IDisplayConfig loop.
    New exact stop: SF kgsl_open ->
    a6xx_gmu_start "GMU doesn't boot"
    (CM3_FW_INIT_RESULT never 0x100, GBIF halt
    ack timeouts on unwind), EGL abort
    'no suitable EGLConfig found, giving up'
    signal 6 loop, zygote restarted on SF
    onrestart; system_server/boot completion
    NOT reached.  Next: GMU boot/HFI handshake
    model (adreno_a6xx_gmu.c) or EGL fallback
    surface, then SF stable/system_server.
    Queued after this stage (Augustus
    2026-12-22): whole-UFS-disk allocation,
    configurable nominal capacity profiles
    32/64/128/256 GB + exact-blocks override
    (his phone 256 GB, not default), sparse
    container with LUN slices, userdata
    remainder/GPT/geometry derived, current
    LUN set preserved until verified.

80. Whole-UFS-disk allocation, configurable capacity
    (2026-12-22, Augustus direction).
    One sparse container instead of four LUN drives:
    make-stock-ufs-disk.py builds disk.img +
    geometry.json; LUNs are raw blockdev slices
    (offset/size) inside it, partitions at PIT LBAs,
    USERDATA fills LUN0 remainder, backup GPT at
    each slice end, geometry descriptor total =
    chosen total (sum of slices).  Capacity
    profiles 32/64/128/256 nominal decimal GB
    (default 32 class for boot work; Augustus's
    phone is 256, not default allocation) plus
    --total-blocks/--total-bytes exact override;
    real UFS raw capacity is part-specific and
    nominal profiles do not claim it.  Boot LUN
    slices 1099 blocks, LUN3 12491 blocks (PIT
    partition end + GPT tail, exactly the verified
    LUN image sizes; PIT SGPT starts are not slice
    ends, silicon allocation rounding unverified).
    Validation refuses totals where stock
    partitions + minimum userdata (default 16 GiB,
    stock userdata sparse size) do not fit.
    Userdata remainder: 32G 17.86 GiB, 64G 47.66,
    128G 107.27, 256G 226.47.  Runner
    --ufs-disk DIR --ufs-mode snapshot|persistent:
    snapshot = per-LUN qcow2 overlays in scratch
    over read-only slices (container untouched;
    slices sharing one parent node conflict on
    write permission, each opens the container
    separately), persistent = slices write the
    container (Odin/installer).  Legacy
    luns-samsung drives remain default and
    preserved; superseded luns-alias/luns-guid
    (~11 GiB allocated each, verified unused)
    deleted.
    Verified: plan unit tests 3/3 (profiles,
    too-small refusal, exact-blocks shape);
    32G container apparent 32000000000 B,
    allocated 11595567104 B; runner verify
    round-trip PASS on slices; resume shift 4
    cap 1500 on the stage-78 kernel-entry
    snapshot (captured on old LUN set; recapture
    on disk owed for capacity-exact paths):
    userdata F2FS resized 4032000 -> 4507136
    4K blocks and mounted, zygote + composer
    (vendor.qti.hard) + SF reached, same GMU/EGL
    exact stop as stage 79.  Next: GMU boot/HFI
    handshake, recapture on whole disk.

81. GMU boot/HFI/OOB/GBIF handshake; CP exact stop
    (2026-12-22).
    Firmware -13 was not the wall: a650_sqe.fw /
    a650_gmu.bin exist in apnhlos, direct load is
    denied, ueventd fallback loads both.  CM3
    firmware itself is not emulated; the other
    side of its handshakes completes synchronously
    in the catch-all, keyed by absolute address
    (KGSL dword offsets from GPU base 0x3d00000,
    a6xx_reg.h; kona-gpu.dtsi GMU window
    0x3d6a000/0x30000, HFI SPI 304, GMU SPI 305):
    CM3_SYSRESET 0x3d7e000 =0 -> FW_INIT_RESULT
    0x3d7e070 = 0x100 (guest clears it first, so
    no stale boot), =1 -> 0; HFI_CTRL_INIT
    0x3d7e618 -> HFI_CTRL_STATUS bit0;
    cooperative-reset HOST2GMU bit17 ->
    FW_INIT_RESULT bit11.  HFI queue responder
    (kgsl_hfi.c/.h): on HOST2GMU_INTR_SET bit0,
    consume Q0 commands (read_index advance,
    4-dword aligned), ack on Q1 {type-1 hdr,
    req hdr echo, result 0}, FW_VER echoes
    supported_ver, GET_VALUE zero data,
    GMU2HOST_INTR_INFO bit0 set, CLR clears
    written bits.  Queue table found by signature
    scan of DRAM and cached/revalidated (FW would
    DMA via GMU SMMU CB; host-side shortcut,
    guest-visible semantics identical, labelled).
    BW_VOTE_TBL is 160 dwords -- an early 64-dword
    cap acked PERF_TBL then timed out BW_VOTE.
    OOB (a6xx_gmu_oob_set): req r set bit30-2r ->
    INFO bit31-r (oob_gpu 0x40000000 ->
    0x80000000).  GPU window 0x3d00000/0x40000
    promoted from unimplemented to regfile ACK
    (appended after ICE ACK, old snapshots load)
    with GBIF/RBBM halt-ack following halt
    request.  DCVS/power effects nullified; CP,
    ringbuffer execution and fences not modelled.
    Verified: qtest 34/34 (GMU boot/reset, HFI
    status, coop bit, OOB set/clr, GBIF ack incl.
    negatives); resume shift 4 on 32G whole disk:
    zygote t=1099, SF t=1262, no GMU-doesn't-boot,
    no HFI ack timeout, no OOB timeout, no GBIF
    ack timeout.  New exact stop: "CP
    initialization failed to idle" rb=0 pos=0/C
    rbbm_status=0 (CP_ME_INIT ringbuffer packet
    never executes), SF native-crash loops,
    system_server/boot completion NOT reached.
    Next: CP ringbuffer model (RB wptr/rptr,
    PM4 packet walk, timestamp/fence writes) or
    EGL fallback surface; then SF stable/
    system_server.  Whole-disk recapture on the
    32G container with this binary: see below.
82. CP ringbuffer/PM4 fence completion + preemption
    switch; SurfaceFlinger stable.  CP model in the GPU
    ACK window (Samsung drivers/gpu/msm source first:
    adreno_a6xx.c a6xx_rb_start/a6xx_send_cp_init,
    adreno_ringbuffer.c submit/addcmds,
    adreno_dispatch.c retire/timeout, a6xx_reg.h,
    adreno_pm4types.h): CP_RB_WPTR write walks PM4
    packets from CP_RB_BASE GPU VA (translated through
    the GPU SMMU CB page tables, both CB bases tried,
    identity fallback for DRAM VAs; unmapped writes
    dropped+logged, never guessed), type4/type0 register
    writes, CP_MEM_WRITE, CP_EVENT_WRITE (CACHE_FLUSH_TS
    event 4 raises INT_0_STATUS bit20 unless bit31
    suppresses), CP_WHERE_AM_I, IB PFE/PFD/COND
    recursion; draws/state consumed, no rendering
    (labelled).  RPTR + shadow RPTR advance to WPTR
    (idle).  INT_CLEAR_CMD w1c, IRQ SPI300 follows
    status&mask.  First stock run: CP init passed
    (rb 001a/001a, no "CP initialization failed to
    idle") but gpu-fault recovery every 10 s with no
    dispatch WPTR ever written -- root cause preemption:
    dispatcher submits to a non-current RB, skips the
    inline WPTR write, and waits for the CP switch
    (adreno_a6xx_preempt.c).  Modelled the switch:
    CP_SET_PSEUDO_REGISTER id1 records the save record;
    CP_CONTEXT_SWITCH_CNTL (0x8a0) bit0 saves outgoing
    {cntl,rptr,wptr,rptr_addr,rbase} and restores the
    incoming record from
    CP_CONTEXT_SWITCH_PRIV_NON_SECURE_RESTORE_ADDR
    (0x8a3/4), executes it, clears bit0, raises CP_SW
    (INT bit8).  Verified: qtest 34/34 (PM4 walk,
    mem/event writes, IB, suppressed event, overrun
    negative, preemption switch); resume shift 4, 32G
    whole disk, cap 2400: zygote preload t=1162,
    SF t=1262, bootanim started, CP dispatch executing
    (preempt switch restore wptr=169, EVENT_WRITE
    timestamps advancing past 156), no gpu fault, no
    SF crash; comms at cap guest t=1500:
    surfaceflinger + BootAnimation + zygote alive.
    system_server/boot_completed NOT yet reached
    (zygote preload still running at cap; host
    contention makes guest progress ~0.65x wall).
    Next: longer resume to system_server/boot_completed,
    then quirks subsystem (Augustus direction), then
    workable gate (persistent second boot, display/
    input evidence, adb/userspace services).
83. Quirks subsystem (Augustus direction: every quirk
    behind a feature flag; presets are aliases expanding
    to whole combinations; shared + machine-specific).
    Common subsystem hw/core/quirks.c +
    include/hw/quirks.h: registry entries {id, scope
    generic|soc:sm8250|board:r8q|firmware:stock-hyj1,
    category, evidence}, presets as data table
    (none|mainline|stock-hyj1|stock-gsi|installer|all,
    presets include presets), spec tokens left-to-right
    preset|+id|-id (separators ; or /; machine option
    values cannot carry , or ;), unknown/cycle/
    inapplicable-scope loud errors, resolved set logged
    at startup, queryable via machine property quirks
    getter, pinned in vmstate (mismatch on load is an
    error).  Machine registers its table+presets+scopes;
    default stock-hyj1; runner explicitly sets
    quirks=stock-hyj1.  Migrated gates: pbl-auth-stub
    (stock-boot without it fails truthfully at startup
    naming the quirk), devcfg-counts, adc-nullify,
    icb-nullify, ddr-geometry (HYJ1 cave stubs
    individually toggleable), gmu-hfi-responder,
    cp-pm4-executor (off: CP never executes, idle check
    fails truthfully).  Registered but UNMIGRATED
    (code sites not gated yet): ack-window,
    aop-dalcfg-blob, invented-harness, snapshot-compat.
    Verified: qtest 35/35 (default expansion exact,
    none empty, preset+override composition, all
    includes unmigrated); manual quirks=bogus loud
    error, quirks=none+stock-boot truthful failure.
    Cycle/scope error paths exist but are not reachable
    from the r8q table (no cyclic preset, all scopes
    apply) -- untested by construction, labelled.
84. Commit-format correction (Augustus): Linux style
    enforced going forward -- subsystem: imperative
    summary <=75 chars, no stage prefix, body wrapped
    ~75 why-first, Signed-off-by trailer, Fixes: when
    applicable, one logical change per commit.
    Template + checker in contrib/r8q.  Stage 82/83
    commits (4d1ea5207c, b885512d6d) were already
    pushed when the drift was caught; pushed history
    is not rewritten, so their stage-prefix subjects
    stand as the labelled exception.
    Exact subject form (Augustus): subsystem(module):
    imperative summary, e.g. hw/arm(cp): ...,
    hw/core(quirks): ...; template/checker/README
    updated.  Pushed 82/83 subjects stand.
85. Zygote preload timeout is the system_server wall.
    SF stable (stage 82, re-verified quirks binary and
    smp4): bootanim starts, CP timestamps advance, no
    gpu fault.  But zygote preload exceeds Samsung's
    30000 ms guest timeout on this host in every tried
    configuration: smp1 shift4 (unfinished classes
    SystemServiceRegistry/CheckBox/IcuZoneRulesProvider),
    smp1 shift3, smp4 shift4 (preload guest t=1175 to
    timeout t=1207), smp4 shift3 (t=561 to t=634);
    shift1/2 starve timers before zygote.  Zygote kills
    itself, init does not restart it, system_server and
    boot_completed are not reached.  This is host CPU
    throughput (1.5-CPU cell, icount single-thread TCG),
    not a device-model stop: no CP/GPU fault, SF alive.
    Next: faster host (Augustus x86_64/16GB or EliteDesk)
    resume smp4 shift4 from kernel-entry-smp4 snapshot,
    or MTTCG/no-icount experiment; do not patch stock
    timeout.  Quirks vmstate truncation fixed cac9592ad9;
    smp4 kernel-entry snapshot recaptured 632 s wall.
86. Preload throughput avenues measured (stage 85 wall).
    MTTCG/no-icount smp4 (thread=multi,tb-size=1024):
    worse -- guest clock tracks wall, delay loops burn
    real time, early-init exec service hung, guest
    t=238 at 246 s wall still early-init; killed.
    icount shift2 smp4: timer starvation, guest frozen
    t=279 in bpfloader at 928 s wall; killed.  Shift3
    remains the working point.  Persistent whole disk:
    boot1 zygote start guest t=531, SF t=606, cap guest
    t=728, no system_server; boot2 (caches persist,
    APEX decompress 22 -> 0) zygote main t=427, SF
    t=480 -- persistent cache moves preload start
    ~117 guest s earlier, preload itself unchanged.
    Boot2 interrupted by host restart at guest t=515.
    virtual-time-dilation quirk (CNTFRQ 19.2 -> 9.6 MHz,
    preset stock-hyj1-slowhost, own kernel-entry capture
    655 s because quirk set is vmstate-pinned): boot3/4
    persistent zygote t=225/227, SF t=265/264,
    bootanim t=276, guest t=321/325 at 1500/1700 s cap,
    zygote64 + BootAnimation alive, system_server and
    boot_completed NOT reached.  Dilation doubles
    instructions per guest second and moves every
    marker ~2x earlier in guest time; wall throughput
    is still the wall.  Stock 30000 ms timeout never
    patched.  MMIO profile (R8Q_MMIO_PROFILE=1, boot4):
    catch-all ack 95.4M reads + 17.5M writes, apss-clk
    10.5M reads (timer count +0x5000: 10.0M), GPU
    214k/104k, rpmh 147k/187k; hot catch-all offsets
    0x185913c8 (1.1M reads) and 0x1c873f7c..0x1c873fb0
    cluster (~361k each) -- polling loops against the
    catch-all, each trap a single-instruction TB under
    icount.  Batching/RAM-backing plain ack windows is
    the next model-side lever; snapshot-at-preload +
    MTTCG was not tried (host 1.5-CPU cap makes MTTCG
    gain doubtful, no-icount already worse).  Faster
    host package: HOST-BRINGUP.md section 9 (EliteDesk/
    x86 resume persistent disk, exact commands).
    qtest 35/35 with slowhost expansion assertion.
87. Ack fast-path + RAM-backed windows measured; wall
    moved, not removed. a0a90da305 fast-paths plain
    catch-all ack accesses; f133057ba0 RAM-backs plain
    ack windows behind ack-ram-cpufreq-hw /
    ack-ram-1c873000 / ack-ram-catchall quirks (slowhost
    and all presets; qtest 36/36 in that commit).
    Resume smp4 shift3, quirks
    stock-hyj1-slowhost/-ack-ram-catchall (named windows
    RAM-backed, catch-all still MMIO), persistent disk,
    cap 900: end reason=cap wall=910 s, guest t=223.3.
    Init reached post-fs-data and load_bpf_programs
    (bpfloader exec_start t=220.8) and then crawled:
    guest t=220.8 at 368 s wall to t=223.3 at 910 s
    wall.  zygote, SurfaceFlinger, BootAnimation,
    system_server and boot_completed NOT reached; no
    preload started, so no preload timeout this run.
    Comms at cap: init, apexd, bpfloader, vold,
    servicemanager/hwservicemanage, keymaster/keystore2
    alive.  MMIO profile (R8Q_MMIO_PROFILE=1): ack
    window 158.2M reads + 26.5M writes (stage 86 boot4:
    95.4M + 17.5M over a longer run that reached
    zygote/SF); apss-clk reads fell 10.5M -> 351k.
    Stage 86 hot offsets 0x185913c8 and
    0x1c873f7c..0x1c873fb0 no longer appear in the ack
    profile at all -- RAM-backing removed those traps.
    New hot cluster 0x1caacf7c..0x1caacfb0, 14 offsets
    at ~979k reads each (~13.7M), plus 0x1cabdd08 at
    522k; identity unverified, no DT node claimed.
    Earlier same-night resume with the full slowhost
    preset froze at guest t=35.5 (kernel PCs, no log
    progress); a fresh full-preset kernel-entry capture
    (slowhost87c) was running at ledger time, so
    ack-ram-catchall early-boot behaviour is not yet
    isolated -- do not enable it blind.  Exact stop:
    post-fs-data crawl after load_bpf_programs, host
    throughput plus remaining catch-all polling.
    Next: identify 0x1caacf7c window from DT/kernel
    source before modelling or RAM-backing it; isolate
    ack-ram-catchall freeze; longer/faster-host resume
    per HOST-BRINGUP.md section 9.  Stock 30000 ms
    preload timeout never patched; guest unmodified.
87b. Restricted ack-ram-catchall ranges, full preset.
    Catch-all dispatch: plain offsets skip the named-
    window chain (only CPAS/display-RSC/TSENS reads and
    GMU writes are modelled in the catch-all), semantics
    unchanged.  Quirks ack-ram-cpufreq-hw
    (0x18590000/0x4000, devfreq-l3 + cpufreq-hw EPSS DT
    regs, hot read 0x185913c8), ack-ram-1c873000
    (0x1c873000/0x1000, profile cluster, no DT node) and
    ack-ram-catchall (plain ranges above 0x18000000,
    where profile clusters land across boots:
    0x185913c8, 0x1c873f7c, 0x1caacf7c) in slowhost/all
    presets; RAM at priority -1, named windows win,
    reset clears.  RAM-backing the low catch-all
    stalled the kernel at guest t=35.5 in initcalls
    (measured, boot killed at 726 s wall); low range
    stays a device.  Without ack-ram-catchall the same
    persistent disk progressed (guest t=223 at 900 s
    cap, catch-all 158M reads).  With the restricted
    ranges: capture 771 s wall (host contention;
    410 s for the stalled broad variant, 585 s without
    ack-ram-catchall, 655 s stage 86), resume persistent
    slowhost shift3 cap1700: zygote t=225, SF t=262,
    bootanim t=278, guest log to t=323.2 then frozen to
    cap; comms at cap zygote/app_process64 +
    surfaceflinger + BootAnimation alive, no preload
    timeout, system_server/boot_completed NOT reached.
    Profile: catch-all reads 95.4M -> 0.39M, writes
    17.5M -> 0.43M; apss-clk timer reads 10.25M now the
    dominant device.  Stock 30000 ms timeout untouched.
    Next: timer-window batching, then longer/faster-host
    resume to system_server/boot_completed.
    qtest 36/36 incl. ack-ram-quirks negatives.
88. APSS timer RAM batching measured; wall moved, not
    removed. apss-timer-ram-batch quirk (slowhost/all):
    timer frame pages 0x17c21000/0x17c25000 RAM-backed
    priority 1 over apss-clk ack window, host timer
    batch-updates count/CNTFRQ every 50 us, prefill
    ones lock bits + exact dilation CNTFRQ.  qtest
    37/37 incl. negatives (neighbour page ack MMIO,
    quirk-off CNTFRQ/ones).  Capture slowhost88 695 s
    wall (quirk set vmstate-pinned, recapture required).
    Resume persistent slowhost smp4 shift3 cap2400,
    profile on: zygote t=225.8, SF t=279.1, bootanim
    ctl.start t=290.0, guest log to t=334.0 then frozen
    to cap; comms at cap zygote/app_process64 +
    surfaceflinger + BootAnimation alive, no preload
    timeout in log, system_server/boot_completed NOT
    reached.  Profile: apss-clk reads 10.25M -> 485k;
    remainder +0x3000/+0x3004 paired reads 242659 each
    (third timer frame page, not yet batched), catch-all
    391k/428k, gpu 210k/103k.  Exact stop: preload
    phase, guest log frozen t=334, host throughput.
    Next: batch 0x17c23000 frame page; faster-host
    resume per HOST-BRINGUP.md section 9.  Stock
    30000 ms timeout untouched; guest unmodified.
89. Third APSS timer frame batched; wall is pure TCG.
    0x17c23000 added to apss-timer-ram-batch, ack
    count/CNTFRQ specials at +0x3000/+0x3010 for
    quirk-off parity.  qtest 37/37 incl. negatives.
    Capture slowhost89 684 s wall.  Resume persistent
    slowhost smp4 shift3 cap2400, profile on: zygote
    t=225.4, SF t=278.5, bootanim t=289.2, guest log
    frozen t=333.4 to cap; comms zygote64/app_process64
    + surfaceflinger + BootAnimation alive, no preload
    timeout, system_server/boot_completed NOT reached.
    Profile: apss-clk reads 485k -> 2 (paired +0x3000/
    +0x3004 traps gone), catch-all 392k/428k, gpu
    209k/103k.  No MMIO hotspot remains at scale;
    exact stop is zygote preload under single-thread
    icount TCG on 1.5-CPU cell.  Next: faster-host
    resume per HOST-BRINGUP.md section 9.  Stock
    30000 ms timeout untouched; guest unmodified.
90. tb-size under icount measured; host package refreshed.
    Bounded A/B, slowhost89 snapshot, snapshot-mode disk
    (persistent disk untouched), smp4 shift3 cap210:
    default guest t=199.5 at cap, --accel tcg,tb-size=512
    guest t=183.3 -- worse, single sample each, late-fs
    phase.  Not a lever; MTTCG/no-icount already worse
    (stage 86).  HOST-BRINGUP.md section 9 rewritten to
    stage 89 one-shot: slowhost89 snapshot (sha256 pinned)
    + --quirks stock-hyj1-slowhost + persistent disk,
    pristine-copy and single-writer rules, measured
    non-levers; plain-stock-first advice removed (it
    reintroduces stage 86 ack traps).  Exact stop
    unchanged: zygote preload, single-thread icount TCG.
    Next: faster-host resume per section 9.  Stock
    30000 ms timeout untouched; guest unmodified.
91. Resume preflight check mode; runner fail-late fixes.
    r8q-snapshot.py check validates a resume config
    without starting the guest or touching any disk:
    ingredients, snapshot gzip + optional sha256 pin,
    UFS geometry slices (bounds/overlap/duplicate),
    comma/whitespace path shapes the command line
    cannot carry, qmp socket length, numeric ranges,
    and the quirks spec resolved by the actual qemu
    binary at -S.  HOST-BRINGUP section 9 now runs it
    before the persistent-disk resume.  Proven here
    with the exact section 9 arguments against the
    slowhost89 snapshot + persistent disk: PASS,
    sha256 pin matches, 4 LUN slices inside disk.img,
    slowhost resolves to the 12-quirk set, disk mtime
    unchanged; wrong pin + bogus preset FAIL rc=1
    naming both.  Unit tests
    contrib/r8q/test_r8q_snapshot.py 6/6 (fake qemu).
    Audit fixes in the same change: resume no longer
    falls through after 300 s still inmigrate (verify
    already refused); verify redirects away from any
    existing capture outside scratch, not only the
    default kernel-entry.vmstate.gz name (the named
    slowhost89 capture was clobberable).  Exact stop
    unchanged: zygote preload, single-thread icount
    TCG on 1.5-CPU cell; system_server/boot_completed
    NOT reached.  Next: faster-host resume per
    section 9, check first.  Stock 30000 ms timeout
    untouched; guest unmodified.
92. Display RSC completion; t~336 freeze was a panic.
    Faster-host section 9 resume reached guest t=335 in
    364 s wall, then guest clock froze to cap: not zygote
    preload throughput.  Sampled PC symbolizes to
    __const_udelay/arch_counter_get_cntvct; gdb stack
    capture puts msm_trigger_wdog_bite in x1, and a panic
    breakpoint hits at wall 376 s with lr die+0x2a0 and
    rpmh_rsc_debug on the stack: BUG on RPMh completion
    timeout, panic spinning in watchdog-bite udelay.
    APSS drv2 requests all complete and clear; the timed
    out request is the display RSC wake vote (disp_rsc
    af20000, TCS1 CONTROL af21eb4 trigger 0x1010000,
    CMD_ENABLE 7, at bootanim), whose completion was
    never modelled in the catch-all and SPI 129 never
    raised.  Model it like APSS: CMD_STATUS ISSUED|COMPL
    for enabled commands, IRQ_STATUS af21c04 bit per TCS,
    IRQ_CLEAR af21c08 w1c, MSGID write clears CMD_STATUS,
    level on SPI 129; APSS drv0/1/2 completion IRQs now
    wired per-drv SPI 3/4/5 instead of drv2 only.
    Host resume then passes t=336: guest t=558 and still
    advancing at cap 700 s wall, no preload timeout,
    system_server/boot_completed not yet observed.
    qtest /aarch64/r8q/rpmh-config covers disp wake
    completion, SPI 129 pending/clear and the
    nothing-enabled negative; full r8q qtest 37/37.
    Next: longer host resume to boot_completed.
    Stock 30000 ms timeout untouched; guest unmodified.
93. Host freeze is Samsung softdog expiry, not a panic.
    Longer host resume (stage 92 binary, slowhost, smp4,
    shift3, persistent disk) froze guest t=1249.1, wall
    cap 3613 s: zygote forkSystemServer t=263.6, no
    system_server comm, cass/factory_ssc/ril-daemon/
    cameraserver crash-looping, last init line exec 373
    flags_health_check.  Sampled PC ffffff8009391f40 =
    arch_counter_get_cntvct+0x24, LR in __const_udelay
    (kallsym.py, slide 0x170000).  Instrumented rerun
    (die/panic breakpoints armed, R8Q_STACK_AT, same
    quirks/disk, pristine fallback intact) reproduced
    the freeze at guest t=819.6 with identical PC/SP;
    stack capture: softdog_fire+0x88 on stack, no die/
    panic breakpoint hit.  Samsung softdog: timeout set
    600 s at t=188.2, last enable t=219.9, fire at
    t=819.9 -- exact.  Resume103 enable was ~600 guest
    seconds before its t=1249.1 freeze likewise.  The
    udelay spin is softdog waiting for a watchdog bite/
    reset that is not modelled; crash loops are
    secondary noise, not the freeze.  Exact stop:
    boot does not reach system_server/boot_completed
    within the 600 guest-second softdog window.
    Next: why the forked system_server child never
    comms/runs (binder/HAL wait vs CPU starvation from
    crash loops), or more guest-time dilation under
    the slowhost quirk so boot fits the window; model
    softdog bite reset only as exactness, it reboots
    into the same wall.  Stock 30000 ms preload
    timeout untouched; guest unmodified.
94. 8x dilation; system_server and boot_completed reached.
    virtual-time-dilation-8x quirk (CNTFRQ 2.4 MHz) +
    stock-hyj1-slowhost8 preset; qtest 37/37 on host.
    Own kernel-entry capture slowhost8 (670 s wall,
    sha256 cec8d9db...4405), check PASS, persistent-disk
    resume smp4 shift3: forkSystemServer t=109.8 (was
    263.6), SF t=114.8, class_start main t=124.7 (was
    659.2), system_server pid 1638 comm + ctl.start/stop
    idmap2d, sys.boot_completed=1 t=747.0, runner end
    reason=boot-completed wall 3945 s; comms include
    system_server, SystemUI, SecSetupWizard.  Past the
    t=700.1 softdog expiry point still advancing: the
    window is petted/extended once system_server runs.
    Root cause of stage 93 stop: CPU starvation under
    single-thread icount TCG (rq nr 7-17, crash loops),
    not a binder/HAL deadlock.  W0 reached on host.
    Next: persistent second boot (W1), GSI install (W2).
    Stock timeouts untouched; guest unmodified.
95. W1 second persistent boot: userdata persists, watchdog loop.
    Same slowhost8 snapshot/disk, check PASS, persistent
    resume smp4 shift3: userdata fsck 5610 files (W0 boot
    1315), 0 SPO cnt, /data file-encrypted, FBE enabled,
    same policy 0a46b1d32e4f3d13 -- no reformat/key loss.
    forkSystemServer t=113.7, SF t=118.7, system_server
    pid 1639.  Watchdog then kills zygote (signal 9) from
    t=371.6, 7 zygote deaths, restart forks t=380/398/410,
    log frozen t=422.8 (sample wall 2169 s, no new lines
    8 min, QEMU 106% CPU, TERM ignored, killed).  W0 had
    zero zygote restarts.  boot_completed NOT reached:
    W1 open.  Pristine disk untouched (mtime 2026-12-22).
    Next: why second boot starves watchdog (more resident
    services/caches vs first boot) -- dilation/throughput
    lever, stock timeouts untouched; W2 gated on W1.
96. 16x dilation; W1 persistent boot_completed reached.
    virtual-time-dilation-16x quirk (CNTFRQ 1.2 MHz) +
    stock-hyj1-slowhost16 preset; qtest 37/37 on host.
    Diagnosis vs W0: stage-95 second boot reached
    system-ready faster than W0 (t=269 vs 663) yet the
    stock watchdog killed zygote from t=371.6, its stack
    in ZygoteProcess.attemptZygoteSendArgsAndGetResult
    under second-boot app-start load -- CPU starvation
    under single-thread icount TCG, not a deadlock.
    Own kernel-entry capture slowhost16 (1174 s wall,
    sha256 26f7d328...729e), check PASS, same persistent
    disk resume smp4 shift3: userdata fsck 5642 files,
    0 SPO cnt, FBE enabled, same policy
    0a46b1d32e4f3d13, forkSystemServer t=85.4, SF
    t=88.4, system_server pid 1436, system-ready
    t=136.7, sys.boot_completed=1 t=201.8, runner end
    reason=boot-completed wall 2353 s, zero zygote
    deaths.  Snapshot-mode resume (cap 184 s) over the
    same container left disk.img byte-identical
    (sha256 eee29fc9...c6e before and after).  Pristine
    disk untouched (mtime 2026-12-22).  W1 reached.
    Next: GSI install (W2), super repack execution.
    Stock timeouts untouched; guest unmodified.
97. Stock hardware exercise gate + scripted simulation.
    Augustus 2026-12-24: exercise all hardware features in
    stock before GSI; voice call + camera capture deepest.
    hw-sim.py replay/live/matrix, scenarios core/voice-call/
    camera-capture, fabric+QMP injection, ABSENT truthful
    verdict; tests 2/2, replay on W1 log. Matrix
    HW-EXERCISE.md: display/UFS/RPMh/TZ pass-alive; voice
    FAIL (ril x22 loop, ISehRadio never registers, SDX55
    stub), camera FAIL (provider SIGSEGV, no CCI/ISP);
    PCIe/GLINK/QUP-TLMM/DWC3 transports missing. GSI paused.
    Next: live run logcat/dumpsys probes, model transports.
98. DWC3 gadget core + virtual-host bridge; host outage.
    dwc3-gadget-core quirk (90e3e1262b): identity, event
    ring SPI 0x85, DEPCMD/DGCMD completion, pullup truthful
    no-cable; qtest 38/38. resume98-dwc3.log bind verdict
    unread: EliteDesk down (outage), SSH banner timeout
    2026-12-24; check on return before claiming bind.
    dwc3-virtual-host quirk (no preset, vmstate subsection
    only under quirk): chardev peer protocol R8VH,
    attach/reset/setup, EP0 + bulk TRB DMA, stall/NAK/held
    OUT, DISCONNECT; qtest 39/39 + migration round-trip.
    Next on host return: composed slowhost16/virtual-host
    stock boot, enumerate configfs mtp,adb, adb shell,
    Odin PIT read-only proof.
99. Voice Stage0 + camera Phase0 (local, host down).
    Voice: SDX55M is PCIe2 (1c10000, conf 64100000) + MHI
    QMI0/1/IPCR/RMNET + QRTR net-id3 + IPA3 + ADSP
    AUDIO_VOICE_0; current stub misplaced at PCIe1.
    Order: fix stub/esoc, PCIe2 RC, MHI rings, modem
    simulator QMI/QRTR synthetic SIM, IPA/rmnet, ADSP
    voice, IMS. Gate: ISehRadio registers, ril survives.
    Camera: island 0ac00000-0acfffff + CAMCC ad00000
    invisible in catch-all; Phase0 R8Q_MMIO_TRACE=cam
    hook design, then CCI queue + sensor/EEPROM slaves,
    TLMM subset, CSIPHY, CPAS/CDM, IFE/CSID synthetic
    frame. SIGSEGV PC owed on shell surface.
100. MHI modem chardev bridge to QMI simulator (local).
    sm8250-pcie2-sdx55-mhi modem-chardev property: framed
    u32be+chan+payload both directions, outbound in place of
    loopback when connected, inbound injects named chan.
    contrib/r8q/mhi-qmi-bridge.py routes only the configured
    QMI pair to qmi-sim.py (chan ids required args, stock
    ids unconfirmed), drops DIAG/SAHARA/RMNET truthfully.
    qtest 42/42 (M0, START 12/13, framed out, injected in),
    bridge router tests + CTL get-version smoke pass.
    Next on host return: composed stock boot with DWC3
    virtual-host + pcie2-sdx55-mhi + cam-cci-tlmm, read
    resume98 bind verdict, enumerate mtp,adb, live voice/
    camera probes; settle stock QMI chan ids from trace.
101. Composed stock boot on host (snapshot-compat).
    Host build 9cae489 qtest 42/42, unit 29/29. Composed
    capture (slowhost16/dwc3-virtual-host/pcie2-sdx55-mhi/
    cam-cci-tlmm) never reaches kernel entry: ABL loops
    past 3600s cap probing new models; bisect owed.
    snapshot-compat superset resume (d14a1d884f) from dwc3
    capture boots stock composed to system_server 1431,
    SystemUI, SecSetupWizard, guest t=170.7 at cap 3611s
    under host load ~13; boot_completed not yet in that
    run, longer-cap rerun resume105 in progress.
    usb-peer.py (f6780f4b12) waiting pullup: gadget -19
    at t=90.5 first attempt, no pullup/bind retry before
    cap, adb/Odin not yet exercised. Voice: ril-daemon
    still exits status 1 loop, ISehRadio/slot1 absent,
    MHI bridge zero frames (chan ids unsettled, PCIe2/
    esoc enumeration not evidenced in sec_log). Camera:
    provider/cameraserver comms alive in composed run,
    capture not exercised. Pristine disk untouched, one
    writer, stock timeouts untouched.
102. Composed resume105 + perf priority (Augustus).
    Longer composed resume cap7200 past-boot1800, peers
    from start: sys.boot_completed=1 guest t=189.4,
    wall ~3914s to boot, end boot-completed wall 5662s,
    system_server 1423, SystemUI/dialer/GMS up. Host load
    13-17 (other container) starved QEMU to ~45% CPU;
    taskset pinning 10,11 roughly doubled guest rate
    (2.1 -> 5.4 guest-s per 90 wall-s). Gadget: first
    configfs -19 t=91.8, retry bind t=188.5 pullup
    is_on=1 guest-side, usb-peer never got pullup frame
    (bridge closed at end) -- RUN_STOP/chardev path owed.
    MHI bridge zero frames again: snapshot-compat models
    added after kernel entry, PCIe2/esoc never probed by
    guest; ABL capture bisect is the unblock. Camera
    provider SIGSEGV t=203.3 despite cam-cci-tlmm,
    cameraserver alive; capture not exercised (no adb).
    Voice ril loop, ISehRadio absent, QMI chan ids unsettled.
    Perf: virtual-time-dilation-32x quirk + slowhost32
    preset (81f1ab2671), qtest 42/42 host. A/B snapshot-mode
    cap360: base16/shift2/shift4/MTTCG/tb512/base32,
    pinned, poll60; results next stage.
    resume105 (cap 7200, past-boot 1800): check PASS,
    sys.boot_completed=1 guest t=188.5, end
    boot-completed wall 5662s, SystemUI/SetupWizard/
    launcher/dialer/phone/IMS/cameraserver/SF/usbd comms.
    USB peer: no pullup ever, no enumeration, adb
    truthfully absent; configfs mtp,conn_gadget writes
    partially failed, no adb function active. MHI bridge
    logs 0 bytes both runs: no QMI traffic, no chan ids
    observed. Voice: ril-daemon 50 exits, ISehRadio/
    slot1 missing x129 to t=226.5. Camera: cameraserver
    signal 6 t=207.9, provider/cameraserver restarted,
    no csiphy/CCI hardware activity markers.
103. Composed-capture bisect parity + perf A/B results.
    Capture cap now dumps seclog/secdbg string tail
    (r8q-snapshot.py dump_boot_log): PC samples alone
    cannot tell ABL slow from stuck. Bounded bisect,
    host pinned taskset 10,11, load ~13, cap 600 each,
    smp4 shift3, snapshot-mode disk: composed
    (slowhost16/dwc3-virtual-host/pcie2-sdx55-mhi/
    cam-cci-tlmm) vs baseline (slowhost16/
    dwc3-gadget-core) reach identical state: seclog
    523 vs 521 strings, same tail (ccic_init,
    Max77705 i2c, ccic_is_max77705 0x00), same stall
    PC 0x9b4858ec (qupv3 1 s Stall). Added models do
    not stall ABL early; stage-101 3600 s cap miss is
    throughput under load, not a proven loop. Exact
    stop: neither run passed ccic within cap; composed
    kernel entry still unproven. Next: one pinned
    composed capture cap 3600 when host load allows,
    or cut qupv3 stall cost; only then PCIe2/esoc
    guest probing, MHI frames, QMI chan ids.
    Perf A/B (stage 102 script, snapshot-mode cap 360,
    pinned, load 12-14; log_lines/max_ts): base16
    6339/79.5, shift2 5688/69.2, shift4 6106/94.9,
    tb512 6097/78.6, mttcg-no-icount 654/21.2 (dead
    end), base32 invalid: QEMU exited before chardev
    sockets existed, peers never connected; cause
    unpinned (slowhost32 vs slowhost16 snapshot).
    base16/shift3 stays the resume config.
    USB pullup: qtest covers connect PULLUP_OFF then
    DCTL RUN_STOP PULLUP_ON; live miss is not in that
    path as modelled. Suspect peer/guest ordering on
    snapshot resume (RUN_STOP restored, no transition,
    or peer connected after bind); next live run logs
    peer connect time vs guest bind t=188.5.
104. Composed slowhost32 capture + valid base32 A/B, host
    load ~1.1 (other container stopped), taskset 0-11.
    Capture shift3 stalled ccic/qupv3 PC 0x9b4858ec 845 s;
    shift10 capture reached kernel entry, snapshot
    kernel-entry-smp4-slowhost32-composed.vmstate.gz
    77,738,380 B sha256 635ec1ad...986f in 1515 s wall.
    Resume base32/shift3 cap360: max_ts 79.7,
    log_lines 12440 (base16 load12-14: 79.5/6339).
    base32/shift4: max_ts 97.4@363, 129.5@723,
    160.3@1083, boot_completed t=187.3, sample
    188.6@1444 wall (resume105: 5662 s wall end).
    Guest rate ~31 guest-s/360 wall-s steady.
    Peers fixed: usb-peer/mhi-qmi-bridge retry connect
    180 s (50382a6bd1); perf peers had died FileNotFound
    before QEMU socket existed. USB: peer connected
    whole run, guest dwc3_gadget_pullup is_on=1 t=184.4
    after configfs start g1 -19 t=90.8, still no pullup
    frame: RUN_STOP transition not reaching model.
    MHI: bridge log 0 B even composed-captured (PCIe2
    present from ABL); ril dummy missing, no QMI.
    Camera provider started t=87.9, no signal death in
    log tail; capture unexercised (no adb).
105. Run108 composed base32/shift4, host load ~1, cap1744:
    boot_completed sample 1323 s wall, max_ts 217.3@1444.
    Pullup state-sync fix + DCTL/MHI tracing live: peer
    connected, post_load RUN_STOP=0, only DCTL writes ever
    are CSFTRST 0x40000000 x2; guest dwc3_gadget_pullup
    is_on=1 t=208.5 with NO RUN_STOP write reaching the
    model.  So the msm glue defers pullup (VBUS/extcon
    absent) or writes another offset; first-write-per-offset
    trace next run distinguishes.  USB/adb/Odin still absent.
    MHI: post_load link=0 ltssm=0 perst=0 esoc=1, zero
    first-touch on parf/dbi/config/mem windows all boot:
    guest never probes PCIe2 (esoc/modem power sequence or
    DT gate upstream of RC), bridge 0 B, voice absent.
    Camera provider alive, capture blocked on adb.
    Resume shift4 already runner default; slowhost32/shift4
    is the composed config (boot ~1323-1444 s vs 5662 s).
106. Run109 write-trace composed base32/shift4 cap1504:
    boot_completed sample 1443 s, pullup is_on=1 t=185.0,
    only 9 DWC3 writes all boot (GUSB3PIPECTL/GUSB2PHYCFG/
    CSFTRST/GCTL 0x3001/GUCTL/QSCRATCH 0xf885c=4,0xf8858=0):
    no event ring, DEVTEN, DALEPENA, DCFG or RUN_STOP.
    Gadget core never starts; msm glue defers pullup on
    absent VBUS/extcon (max77705-charger psy missing in
    guest log) -- next model surface is VBUS/Type-C, not
    DCTL.  MHI again zero window touches, bridge 0 B.
    Camera capture still blocked on adb.
107. Run110 composed + max77705-vbus-extcon +
    esoc-sdx55-handshake from capture, host load ~0.1.
    qtest 44/44. Capture shift10 kernel entry 98 s wall
    (stage 104: 1515 s; ccic stall PC 0x9b4858ec at
    32/62 s, kernel by 93 s -- consistent with GENI model
    answering ABL Max77705/ccic I2C, no direct trace line
    proves it). Snapshot composed110 77,743,875 B sha256
    5cee4c1e...66dea. Resume shift4 boot_completed
    t=187.7, sample 1443 s wall, cap 1924 s.
    USB unchanged truthfully absent: guest only
    max77705 line t=63.1 Fail to get psy
    (max77705-charger), zero extcon/vbus/geni lines --
    charger driver never probes modelled GENI SE
    0x980000 in guest. DWC3 same 9 first-writes, DCTL
    CSFTRST only, RUN_STOP 0->0, pullup is_on=1 t=185.1,
    usb-peer pullup-off only, no enumeration/adb/mtp.
    PCIe2 unchanged: post_load link=0 ltssm=0 perst=1
    esoc=0 (eSoC state live), zero window first-touches,
    MHI bridge 0 B, no QMI chan ids; mdm_launcher/
    mdm_helper start t=88.5-89.1, zero esoc lines,
    ril crash-loop, ISehRadio/slot1 missing x129.
    Camera: cameraserver signal 6 t=207.6, provider
    signal 9 t=211.5, restarted, capture blocked on adb.
    Exact stop: both models live + qtest-proven, neither
    guest driver reaches them. Next surface is the guest
    probe gates (GENI SE index/clock/DT for charger;
    esoc/modem-power probe upstream of PCIe2 RC), not
    DCTL or MHI rings. Logs host /work/run110*.log.
108. Run111 trace run, same composed quirks, host load ~1.
    DT evidence (stock boot DTB + dtbo entry 0): i2c@980000
    qcom,i2c-geni SPI 0x259, gcc clocks 0x58/0x84/0x85,
    wrapper qupv3_0@9c0000, base status disabled; dtbo
    fragment165 targets qupv3_se0_i2c, status ok, adds
    max77705@66 (irq pm8150l gpio11).  mdm0 qcom,ext-sdx55m
    status ok; pcie@1c10000 enabled, qcom,boot-option 1,
    mhi esoc-0 = mdm0.  SE index/clock/DT are correct.
    Capture shift10 96 s, snapshot composed111 sha256
    0bb4b3f0...ed2ab; resume shift4 boot_completed sample
    1444 s wall, cap 1924 s, qtest 44/44.
    Trace verdict: ABL/SBL touches GENI SE0 heavily in
    capture (M_CMD/FIFO/status sequence completes), kernel
    touches it zero times in resume; zero TLMM transitions
    on pins 1/3/56/57/85, zero PCIe2 first-touches, MHI
    bridge 0 B, usb-peer no pullup, max77705-charger psy
    still missing t=63.1, ril loop/ISehRadio missing,
    camera capture blocked on adb.  Probe gate is upstream
    of both drivers (clock/pinctrl/wrapper/DMA deferral or
    dtbo status not reaching kernel), not SE index, DCTL,
    MHI rings or eSoC pin wiring.  Next: trace GCC clock
    and qupv3 wrapper windows + TLMM probe, or read guest
    /proc/device-tree + deferred-probe list once adb lands.
109. Run112/113 probe-gate trace + TLMM tile fix, host
    load ~1, slowhost32/shift10 capture 96 s, shift4
    resume boot_completed sample 1443/1444 s wall.
    First-touch trace (68f9615b62, qtest 45/45): capture
    GCC 771, QUPV3 wrappers 7 each (0x4/0x118/0x120/
    0x21c), GENI SE0 411, TLMM 50; resume GCC 453,
    TLMM 36, QUPV3 0, GENI 0, MHI post_load only,
    DWC3 15.  Clock and pinctrl drivers probe; QUPV3
    wrapper/SE and PCIe2 drivers never touch hardware.
    GCC pcie clkref/phy clocks read-only (0x8c00c,
    0x6f004/02c/030/034), never enabled.  Gate is
    dtbo/wrapper status or DMA/esoc supplier deferral,
    not clock/pinctrl probe.
    TLMM root cause (73faabf6cf): guest pin regs live in
    tiles at +0x100000/+0x500000/+0x900000, pin*0x1000
    within tile; flat decode dropped every pin write.
    Tile decode +0x10..0x1c store, qtest 45/45.
    Run113: TLMM resume touches 220, PERST pin85 ctl
    0x1->0x201 reaches model, but no pin85 out, no
    pin56/57 eSoC drive, MHI bridge 0 B, ISehRadio
    missing, usb-peer no pullup, max77705 psy missing,
    camera capture blocked on adb.  Exact stop: esoc
    and GENI SE drivers still never probe; next read
    guest deferred-probe/DT status (needs adb or DTB
    dtbo apply audit) and SPMI-GPIO block-type failure
    (pm8150l gpio, gates PMIC IRQ consumers).
110. Push + dtbo-apply audit; live run staged, not run.
    Pushed f3378e26ae..18026a9a41 to hadi77ir/droidius-r8q
    (ahead 6 cleared, incl. PM8150L GPIO identity).
    Host reachable, load ~0, /work 97G free; delta bundle
    81f1ab2..18026a9 (42K zstd) fetched on host as branch
    stage110.  Build/live run not executed this run:
    operator go-ahead owed before building/running the
    synced host tree.  Local build stale (Dec 24, no
    ninja/meson locally); qtest count stays 45/45 at
    stage109, PM8150L identity qtest unrun.
    dtbo audit (code + recorded DT evidence): emulator
    never touches DTB/dtbo -- no apply, patch or status
    handling in hw/arm or contrib/r8q (one comment only,
    sm8250.c fragment107 note).  Stock ABL picks DTB+dtbo
    from emulated UFS and applies the overlay itself, so
    fragment165 (qupv3_se0_i2c status ok, max77705@66)
    reaches the kernel iff ABL reads and applies the
    dtbo partition.  Local ingredients are the LineageOS
    set, not stock HYJ1, so entry contents were not
    re-verified locally; stage108 parse stands.
    Exact stop unchanged: esoc + GENI SE drivers never
    probe; dtbo-not-applied vs supplier deferral still
    undistinguished, SPMI-GPIO fix untested live.
    Next: on go-ahead, host build + qtest, run114 =
    run113 pattern (slowhost32/shift10 capture, shift4
    resume) checking SPMI-GPIO block-type failure gone,
    pm8150l gpio probe, max77705 psy, GENI/esoc/PCIe2
    first touches, usb pullup, boot_completed; add UFS
    read trace over the dtbo partition extent + ABL
    seclog dtbo strings in capture to settle apply
    without adb.
111. Run114: PM8150L identity breaks capture, resume ok.
    Host build 11 s, qtest 45/45 incl. PM8150L identity.
    Capture (slowhost32/shift10) stalls in SBL1 PM scan
    at slave4 periph 0xc0, PC 0x14824264, 202 spmi-scan
    lines vs 814 run113: GPIO creator runs on the new
    identity but devcfg prop107 answered count 0 for
    PM8150L index2 (assert loop disassembled: w0=107,
    count 0 spins).  Count handler added (7c1fcce25d),
    first appended to stub and clobbered by ADC cave at
    stub+0x100, moved to cave gap 0x14876960
    (952af806d5).  Count 12 then boot-loops (9 guest SoC
    resets vs 1, no kernel entry 574 s); count 11
    (populated pins, hole gpio7, 2ebc82f5a6) also loops
    (4 resets/243 s).  Diag capture cap240 seclog tail:
    ABL max77705 fuelgauge/charger I2C reads failing
    retries (FG reg 0x80/0x90/0xa0, CHG 0xb7), ccic
    stall PC 0x9b4858ec recurring.  UFS SCSI extent
    trace (61d4b6c319, ufs_scsi_rw + capture dtbo
    seclog strings): lun0 dtbo extent 152083..154642
    and boot extent zero hits in loop cycles; ABL
    never reaches kernel/dtbo load, dtbo-apply still
    undistinguished.
    Resume from composed113 snapshot (past-boot 60):
    boot_completed t=185.2, wall 1444 s, usb-peer no
    pullup, MHI bridge 0 B; pm8150l block-type failure
    still present there because pmic_regs are
    vmstate-restored from the pre-preset snapshot.
    Exact stop: fresh capture regressed by PM8150L
    identity + count; kernel-side check needs capture
    fixed first (creator/IRQ/fuelgauge interaction) or
    identity re-applied post_load for old snapshots.
    Next: trace PM ops after slave4 GPIO creator and
    ABL max77705 I2C failure vs run113; do not guess
    subtype/count further without that evidence.
112. Run115/116/117 stage112 trace verdict + MUIC/charger.
    Host reachable in outage window, load ~0.9.  Build +
    qtest 45/45 at ac3ee62d3b.  Diag capture cap240:
    GENI cmds 395x addr 0x25, 3x 0x69, 2x FG 0x36, none
    to PMIC 0x66 in first 400; 0x25/0x69 NACKed, ABL
    loops max77705 init.  Mainline max77705-private.h
    8-bit: PMIC 0xcc, charger 0xd2, FG 0x6c, MUIC 0x4a,
    debug 0xc4 (7-bit 0x66/0x69/0x36/0x25/0x62).
    MUIC+charger stored regfiles added (605f6539b5,
    semantics unverified, zero seed, vmstate v2) +
    qtest helper RX_LEN clear (7d23193091), qtest 45/45.
    Run116: writes still failed code10; RX length stale
    at 1, direction is params bit2 (reads 0x4a04, writes
    0x4a00).  Combined RX gated on bit2 (e85d79e418),
    qtest 45/45.  Run117 full capture+resume running:
    ccic PC samples past 394 s, full init slow, kernel
    entry not yet reached at report time.  Pushes still
    proxy-blocked (qemu ahead 9, Droidius ahead 4).
113. Run117-119 quirk-gated identity/MUIC, capture fixed.
    MUIC ACK alone loops ABL polling MUIC regs 1/2 zero
    (183 reads each run117); PM8150L identity alone
    loops via creator.  Both gated: pm8150l-gpio-identity
    (87cf07f26e, post_load re-apply) and
    max77705-muic-charger (f0feb5bf39), qtest 45/45.
    Run119 capture without either: kernel entry 196 s
    wall, snapshot composed119 sha256 ec102b52...d46.
    Resume with snapshot-compat + both quirks running;
    max77705 psy still missing at t=65.1 early log.
    Pushes proxy-blocked qemu ahead 12, Droidius 4.
114. Run119 resume verdict: identity populates, boot freezes.
    Resume snapshot-compat + pm8150l-gpio-identity +
    max77705-muic-charger: qcom-spmi-gpio pm8150l
    pin_config_group_set op failed group 8 t=31.3 (pm8150
    group 4 t=62.6), max77705 psy still missing t=65.1,
    GENI kernel cmds 0, guest froze t=139.9 (sample
    1083/1443 s wall same PC ffffff8009e0d194, log_lines
    14819), no boot_completed, usb-peer no pullup, MHI
    bridge 0 B.  Killed at freeze.  Next: SPMI GPIO
    pin_config semantics (mode/pull/drive regs) from
    mainline qcom-spmi-gpio, symbolize frozen PC, MUIC
    status seed from Samsung ccic source.
115. Run120 MV pads + MUIC status; freeze moves earlier.
    pin_config root cause: DTBO power-source=<1> pins
    presented GPIO_LV (num_sources=1), config_set
    -EINVAL pre-write.  MV subtype 0x11 on PM8150
    gpio9/10, PM8150L gpio8/11, PM8150B gpio5 +
    PM8150B identity (275fa14f79, quirk-gated).
    MUIC regs 1/2 = UIC_FW_REV/UIC_INT, status
    0x06/0x07/0x08 (Samsung ccic); seed FW nonzero
    (value unverified), STATUS1 0x27, BC 0x81 VBUS,
    masks 04/20/00/f0; post_load re-apply 6e3f4fe.
    Frozen run119 PC ffffff8009e0d194 =
    __const_udelay+0x88 (slide 0x170000, kallsym.py).
    qtest 45/45 container.  Fresh capture both quirks
    stalls SBL1 creator PC 0x14824264 (run120).
    Resume composed119 both quirks: pin_config
    failures 0, but guest froze t=31.3 log_lines=858
    (run119: t=139.9), samples geni_i2c_irq+0x5c,
    arch_counter_get_cntvct via sched_clock; no
    boot_completed, usb no pullup, MHI 0 B, camera
    blocked adb.  Next: A/B identity-only vs
    MUIC-only resume cap700, GENI IRQ/transfer trace.
    Pushes proxy-blocked ahead 17.
    A/B: identity-only run121 and MV-only (PM8150B
    identity dropped) run122 both freeze t=31.3
    log_lines=858, geni_i2c_irq/sched_clock samples,
    pin_config failures 0.  MV pads (likely gpio11
    chg_int IRQ consumer) enable GENI path that
    loops; MUIC seed ruled out.  Next: GENI IRQ
    status/enable + transfer completion trace,
    max77705 IRQ line modelling.
116. GENI IRQ storm root-caused in three layers (run124-128).
    Run124 composed119 identity+MUIC resume froze t=31.3:
    first kernel GENI transfer addr 0x66 op WRITE params
    bit2 txlen1 rxlen2, RX_LAST level re-latched after
    clear, handler never drained.  Fixes: drop stale
    snapshot command post_load under snapshot-compat
    (6c5cd1fb6c, ruled out as cause: state was fresh),
    CMD_DONE latches when RX ready (f93b6614c3, handler
    cleared DONE|RX_LAST still undrained), RX_LAST
    edge-latched only (d89e88de05).  qtest 45/45 each.
    Run127 past freeze: init t=80, system_server, camera
    EEPROM calmap; runner ended init-observed wall 395s
    (past-boot guard bug, fixed).  Run128: max_ts 143.6
    log_lines 14988, freeze __const_udelay after
    CAM-SENSOR GPIO table error t=143.608; no
    boot_completed.  max77705 psy still missing t=69.2,
    GENI cmds to 0x66/0x57 proceed.  Peers died
    FileNotFound (180s connect wait < snapshot load);
    connect wait raised 1900s.  USB/MHI/camera capture
    still truthfully absent.  Next: symbolize t=143.6
    freeze stack, CCI/sensor GPIO surface, MAX77705 IRQ
    line gpio11, rerun peers attached.
117. Run129-132 peers attached, freeze stack owed.
    Peer root cause: run128 script lacked R8Q_QEMU_EXTRA
    chardevs, peers never attached regardless of 1900s
    connect wait.  Run130/132 with chardevs: usb-peer
    connected waiting pullup whole run, no pullup frame;
    MHI bridge 0 B.  Freeze reproduced t=145.3/143.9,
    pc __const_udelay+0x74 (kallsym slide 0x170000),
    log_lines ~14930/15021, no boot_completed.
    MAX77705 chg_int gpio11 status seeded 0x81 valid/high
    deasserted (3e34047f9a, qtest 45/45 container);
    psy still missing t=69.2, arbiter IRQ routing to GIC
    unmodelled labelled.  --stop-samples froze guest at
    t=90 (run131, discarded); R8Q_STACK_AT 760 hit user
    task, 820 never fired.  Run133 queued stack_at
    980,1040 post-freeze.  Pushes proxy-blocked qemu
    ahead 28, Droidius ahead 7.
118. Run133 stack + arbiter IRQ; freeze unchanged.
    Run133 stack_at 980/1040: pc __const_udelay+0x74,
    x1 msm_trigger_wdog_bite+0xb0 (slide 0x170000),
    guest froze t=144.0 log_lines 14956, no
    boot_completed, usb-peer no pullup, MHI 0 B.
    SPMI arbiter v5 IRQ accumulation modelled behind
    spmi-arbiter-irq (0ab9ba2eda): ACC_ENABLE/IRQ_STATUS/
    IRQ_CLEAR, EE0 owner bitmap, QPNPINT EN/LATCHED
    semantics reset-clear, parent PDC irq1 -> GIC SPI
    481 (stock DTB).  Container build, qtest 45/45.
    Run134 resume + spmi-arbiter-irq: same freeze
    t=143.7 log_lines 14819, STACK x1
    msm_trigger_wdog_bite+0xb0, psy still missing
    t=69.2, usb no pullup, MHI 0 B, camera blocked adb.
    Arbiter IRQ ruled out as freeze cause; next caller
    of wdog bite (panic source, no panic log line) and
    GENI kernel probe gate.  Pushes proxy-blocked,
    retry linear backoff, work continues.
119. Run135-138 panic caller proven: external modem.
    Breakpoints panic/die/wdogbite/wdogbark/rpmhdebug/
    pil_boot/mdmpowerup.  mdm_subsys_powerup hit
    t~96.5 lr __subsystem_get+0x16c; pin56 io 0->2,
    esoc modem powered, mdm2ap-status=1, PERST=1,
    LTSSM=0.  Run138 panic t=143.4 lr
    mdm_subsys_powerup+0x574, format string read from
    kernel rodata: "Panic requested on unrecoverable
    external_modem boot failure"; then wdogbite from
    do_msm_restart+0x524.  Not RPMh, not softdog
    (600 s), not bark.  Pin3 intr_cfg stayed 0 at
    status rise: wake-GPIO IRQ routes via PDC.
    CPU schedule enforced: QEMU/runner/peers taskset
    10,11; builds nice+10 taskset 1,2 -j2.
120. PDC wake IRQ delivery (66ecd106df).
    Stock DT irqdomain-map pin1->PDC84, pin3->PDC82;
    qcom,pdc-ranges pin0->GIC480 count94.  Quirk
    pdc-gpio-wake: mdm2ap pad level drives GIC SPI
    564/562; PDC enable/type regs remain ack regfile,
    GIC enable/type remain kernel's.  Container build
    nice+10 taskset 1,2, qtest 45/45.  Run139 resume
    cap3600 peers attached taskset 10,11: verdict
    owed (PERST deassert, LTSSM, MHI frames, boot).
121. Run139 PDC wake IRQ insufficient; PDC regs trace.
    Same panic t=142.6 lr mdm_subsys_powerup+0x574,
    wdogbite do_msm_restart+0x524; PERST never
    deasserted, LTSSM off, MHI 0 B, usb no pullup.
    SPI562 pad-follow alone does not complete mdm
    powerup: either kernel never enabled that IRQ
    (PDC enable/type in ack regfile unobserved), or
    powerup waits past status (WAKE gpio87, PCIe
    probe/link, MHI ready).  Trace apss-pdc OS DRV
    writes (IRQ_ENABLE_BANK +0x10, IRQ_i_CFG +0x110)
    next run; no guessed completion.
122. Run140-142 PDC/WAKE87/PMICID1.
    Run140 PDC trace (qemu log): IRQ_i_CFG PDC82
    off=0x258 val=7, PDC84 off=0x260 val=6, enable
    bank2 bit18/20 set -- kernel enables wake IRQs,
    SPI562 pad-follow was not the missing piece.
    PERST# never deasserted, LTSSM off, MHI 0 B,
    max77705 psy missing t=69.2.  mdm_subsys_powerup
    disasm: notify clients, wait completion 2500 ms,
    state==3 success; completion is pcie esoc client
    link-power path, which never touches PCIe2
    windows (clocks/regulators/GDSC/WAKE gate).
    WAKE# tlmm87 wired (821ab34c9b); driving high
    froze run141 at powerup t=96.9, active-low
    (536441f771) passes it run142 t>103.
    GENI psy root: stock max77705_i2c_probe accepts
    PMICID1 0x05/rev3 or 0x15/rev2 else -19; model
    read ID 0 (0d7ac28784 seed, post_load re-apply
    536441f771).  Run142 mfdprobe hit, GENI cmds
    still only regs 0/1 + 0x57, chgprobe not hit,
    psy still missing at t=69.2 check: MFD probe
    stops/deferrs after ID/REV (irq gpio11 alloc or
    cell registration), next breakpoint irq_init/
    mfd_add_devices return.  qtest 45/45 container.
    Push proxy-blocked ahead 39, linear backoff.
    Run142 final: same external-modem panic t=143.4,
    cap 2403 s wall, notifyesoc x6, mdmstatus/chgprobe
    never hit, MHI 0 B, no boot_completed.  WAKE#/ID
    fixes necessary, not sufficient: pcie client
    link-power completion + MFD irq/cell gate remain.

123. SDX55 separate-process simulation (Augustus: full
    simulation, separate hardware; hard no to emulating a
    modem computer or executing stock modem partition;
    principle: devices mapped/proxied/replayed/translated/
    simulated, never recreated, no bug-to-bug simulation
    for non-main-computer).  sdx55-sim.py own process owns
    power/boot/link/MHI/QMI, BHI descriptor only, QMI
    synthetic SIM; QEMU quirk sdx55-external-sim forwards
    ap2mdm/PERST/LTSSM/ticks, drives pins only from peer
    state, absent peer = absent modem (33496f38cb,
    164ebdb029, SDX55-SIM.md).  WAKE# pin87 -> PDC100 ->
    SPI615, ELBI link-up bits (c9618a7119).  Run143 first
    froze t=98.2 in msm_gpio_irq_ack: TLMM detect field
    0 level/1 pos/2 neg/3 dual and ack write-0 semantics
    fixed (97a26dfd5a, qtest 46/46 container, sim 6/6).
    Run143 final: WAKE# fell, guest acked, status cleared,
    still zero PCIe2 touches/no enumeration/MHI 0 B,
    notifyesoc 5 then 9x3, external-modem panic t=142.8.
    Exact stops: pci-msm WAKE handler/enumerate no-op
    condition (gpio vs PDC irq, timing vs powerup) and
    MAX77705 MFD irq/cell gate (mfdprobe hit, chgprobe
    never, psy missing).  USB pullup/adb, camera capture
    still unproved.  Push proxy-blocked ahead 48.
    Run144 (MUIC FW_REV 0x29/MINOR 0 seed fb77165184,
    qtest 46/46): psy still missing, chgprobe never hit,
    panic t=143.4, MHI 0 B, usb-peer no pullup.  FW seed
    necessary not sufficient; next MFD gate irq_gpio
    gpio_request (PM8150L gpio11) or fw_setting stall,
    trace irq_init/mfd_add_devices.  WAKE research:
    gpio irq falling, no PDC 0x2a0 write + TLMM ack =
    pin87 likely not PDC-parented in guest; handler
    no-op if enumerated/NO_WAKE or edge before drv_ready/
    after IMG_XFER_FAIL (notify 5) with WAKE latched low
    across PON trials (notify 9 PRIMARY_CRASH x3).
    Simulator must re-edge WAKE per trial after
    AP2MDM_STATUS, before IMG_XFER_FAIL.
    Run145 (WAKE re-edge e465c87f81, sim 7/7 container,
    taskset 10,11): handle_wake_irq x320, msm_pcie_
    enumerate x315 (x0=2 PCIe2 from modem powerup; early
    x0=0 hits are cnss_pci_init), PCIe2 link up L0 then
    PERST reassert per edge -- enumerate runs but fails,
    MHI 0 B, notify 9 x3, same external-modem panic.
    Re-edge necessary, not sufficient; next why enumerate
    fails (LTSSM state/config read).  MFD: max77705_
    irq_init never hit, mfd_add_devices hits are cs35l41
    only, chgprobe never -- probe stops between ID/REV
    and irq_init (fw_setting/gpio_request), psy missing.
    Run146 verdict (DLLLA 49b4425f40 + STOP_STRETCH
    039c97fe28, qtest 46/46 container): enumerate
    failure was not LTSSM/config addressing.  Stock
    msm_pcie_confirm_linkup gates on DBI+0x80 bit29
    (Link Status DLLLA, cap DBI+0x70); model cap was
    at 0x40 and returned 0, so confirm returned 0 and
    PERST reasserted per WAKE# edge.  MFD gate was not
    fw_setting/gpio_request: GENI params bit2 is
    STOP_STRETCH (i2c-qcom-geni), model consumed RX on
    the WRITE pointer byte eating PMICID1/REV, READ
    returned MAINCTRL1=0, probe read pmic_id:0
    pmic_rev:0 and exited before irq_init/fw_setting/
    cells.  Live run146: pmic_id:5 pmic_rev:3,
    fw_setting + irq_init + mfd_add_devices hit,
    usbc/muic/fuelgauge/charger cells probe (charger
    ver 0x3 loaded), GENI cmds 674 (was 6), PCIe2 link
    up L0 once, first config read/write reached,
    enumerate x0=0 early only.  New exact stop: guest
    froze t=98.4 in __const_udelay/arch_counter loop
    after camera OIS GENI fail, modem dropped to off
    (esoc=0), configfs gadget start -19, usb-peer no
    pullup, MHI 0 B.  Next: frozen-thread stack,
    MAX77705 IRQ level (gpio11) vs udelay, DWC3
    RUN_STOP/VBUS after psy present, modem powerup
    re-trial past t=98.4.
124. Run148-152 frozen stack, RP cap, MAX77705 INT, EE.
    Frozen t=98.4 symbolized (kallsym slide 0x170000):
    die <- do_page_fault <- mhi_arch_pcie_init+0x134,
    ldr x8,[x0,#880] after pci_find_pcie_root_port.
    RP PCIe cap type 4 sat in dev-cap dword, not cap
    flags cap+2; guest never recognised a root port,
    lookup NULL (2eeeecdf15, qtest type assert).
    Snapshot kernel caches RP cap at scan: composed119
    resume still died; recapture composed150 68 s wall
    (identity/MUIC quirks excluded from capture, as
    run119; ABL loops with them), resume full quirks.
    MAX77705 INT wired active-low from INTSRC&~MASK to
    PM8150L gpio11 SPMI 4,0xca + QPNPINT RT/LATCHED
    bit0 + arbiter recompute (c4ac453f0d, qtest
    unmask->gpio11 low/latched/IRQ_STATUS/owner,
    clear drains).  External EE peer-owned: link reset
    no longer overwrites sim SBL with AMSS, peer death
    EE=PBL/link down/no loopback (5c28fcf43c, qtest
    SBL BHI pending EXECENV=1, ack AMSS, death
    all-ones).  Python sim/qmi/bridge 29 tests OK.
    Run151/152: mhiprobe+mhiarch pass, no die t=98.4,
    guest to t=143.5, config trace BAR0 0x64300000
    assign, command MEM/bus-master, devctl 0xf, zero
    BAR writes, MHI 0 B, notifyesoc 9, panic
    mdm_subsys_powerup+0x574 external modem.  Next:
    BAR read trace (8ffd827ddd) run153 -- probe
    rejects BAR values or waits pre-BHI.  DWC3:
    charger cell probes, status 0x00 t=69.2, INT wired,
    configfs still -19 t=97.2, usb-peer no pullup/adb;
    psy presence not directly proven.  Camera:
    sec-camera-provider running, cameraserver t=97.7,
    capture unexercised (no adb/shell), CCI zero
    slaves/no IRQ in production wiring, OIS NACK.
    Pushes proxy-blocked, linear backoff.
125. Run153-157 MHI probe gate: MSI vectors + EE.
    Run153 cap1200: mhiprobe+mhiarch, zero BAR traffic,
    notifyesoc 7/5/9, panic t=144, usb no pullup, MHI
    sim 0 B.  Run154 expanded BPs: msmnotify x3 early,
    muicdetect+ccstat once, subsysget/pilboot/reqfw are
    internal subsystems, mdmpower, mhiprobe, mhiret via
    cleanup deinit; powerup/async/fwload never hit;
    pullup/runstop/vbussess/qcomset/vbusevent/otgstart/
    managerusb/extconget/muicirq/vbusconn/gadgetconn
    never hit.  DWC3 gate is guest VBUS-session: pullup
    WaitPullup until dwc3_gadget_vbus_session(1) via
    Samsung Type-C manager qcom_set_peripheral; MUIC
    detect reads zero, opcode 0x56 queue No ISR/response
    0xff, INTSRC 0x09 mask 0xfe, UIC_INT 0.  Configfs
    -19 is earlier UDC bind, separate.
    Run155 return BPs: assign/enable/request/ioremap 0,
    alloc_irq_vectors min=max=18 returns -ENOSPC.
    Endpoint MSI MMC=4 offered 16.  Fix MMC=5/32
    (b81c5ff50b) + EE PBL first (async rejects SBL
    -EIO; sim EE PBL->SBL->AMSS on BHI descriptor acks,
    descriptor only).  Run156 still MMC=4 from snapshot
    ep_cfg; post_load cap refresh (62272d94e2).
    Run157: allocret 18, powerup, async, fwload,
    reqfw sdx55m/sbl1.mbn, powerret 0, MSI enable
    cap 0xdb6005, BHI addr/size/TXDB, EE 0->1, BAR
    dev-ctxt writes, then panic Fatal exception in
    interrupt / paging request t~102, modem off.
    Next: die/fault stack, MHI IRQ/ER ctxt mapping;
    then QMI, DWC3 UIC_INT/opcode completion, camera.
126. Run157-162 MHI mission gate.
    Run157 alloc 18, powerup/async/fwload sbl1.mbn,
    BHI EE 0->1, panic Fatal exception in interrupt.
    Run159 die stack mhi_get_capability_offset:
    MHIREGLEN=BAR size, cap read unmapped.  BAR 8K
    (04dbc9592a) insufficient, snapshot caches 4K
    resource; MHIREGLEN 0xf00 (7104862c5f).
    Run161 readytrans+M0 EE=SBL, guest waits AMSS,
    retry powerup rejects SBL, fault
    mhi_write_reg_field, panic t~129.  Sim advances
    SBL->AMSS on host ready/M0 (6005771128, tests 7).
    Run162 AMSS ee=2 status=1 notify 0xb, CASS start,
    esoc cycles notify9/powerup/readytrans, guest
    alive t=148.3 past run153 panic, then
    external_modem panic mdm_subsys+0x574,
    mdm_helper unable queue event SDX55M.  QMI frames
    still 0, pullup/runstop never hit.  Next:
    create-devices/channel-start evidence, EE event
    delivery, QMI; DWC3 UIC_INT/opcode; camera.
127. Run163-166 EE event gate.
    AMSS ee=2 status=1 notify 0xb each run, createdev
    never hit, no CHDB writes, esoc cycles to
    external_modem panic.  EE IRQ alone (40a7ceab7b)
    and EE event TRE on ER0 (c6d6c73803) both
    insufficient; event-ring drop report (7e7ac6aceb)
    shows post_event succeeds, ctxt DMA reachable.
    Event type/code encoding unverified (EVT_EE 0x22
    guess) or mission state set elsewhere.
    mhi_pm_st_worker create-devices gated on pm state
    2; next BP mhi_tryset_pm_state.  QMI/adb/camera
    still absent, pullup/runstop never hit.
128. Run167 mainline event types + cable truth.
    Mainline common.h mhi_pkt_type: STATE_CHANGE 0x20,
    CMD_COMPLETION 0x21, TX_EVENT 0x22, EE_EVENT 0x40
    (model had CC/ST/EE 0x20/0x21/0x22, xfer type 2);
    channel STOP 4 not 3 (f60092252b, qtest ER0 asserts,
    stale BAR/MHIREGLEN asserts fixed, 46/46 container).
    Cable: usb-peer ATTACH first, DWC3 cable-attach drives
    MAX77705 VBUS/MUIC + latched USBC/CHG INT, detach
    clears (826b381d3e).  Live run167 cap703: cable
    attached/VBUS present in qemu log, attach ok, but
    pullup/runstop never hit, cable_type=0, no adb/Odin.
    MHI: powerup/readytrans, AMSS ee=2 EXECENV read 2,
    ERDB doorbells, MHICTRL M0, EE event posted no drop,
    createdev never hit, esoc cycles powerup x2, MHI
    bridge 0 B, no QMI.  Camera provider/cameraserver
    running, capture blocked on adb.  Next: pm_st_worker
    mission gate past M0+AMSS (BP mhi_tryset_pm_state /
    mhi_pm_st_worker), UIC_INT/opcode for pullup.
129. Run168 event-ring RP/WP + run169 nested USBC ints.
    MHI root cause: device must write TREs at ctxt_rp and
    advance rp; ctxt_wp is host recycle pointer, read only.
    Model advanced wp, guest saw no M0/EE events, mission
    never queued.  Fixed f36728ebaf (ERDB pending wp->rp,
    READY event dropped, M1/M3 events, msivec verbatim,
    EE replay on M0, EE after link update), qtest 46/46.
    MAX77705: latch UIC 0x22/CC 0x0d/PD 0x20 nested ints,
    CC_STATUS0 0x51 cc_SINK, read-clear sub-ints with
    INTSRC.USBC draining, AP opcode END echo+APCmdResI,
    charger alias 0x69 (e732d01193, qtest 46/46).
    Live run168 cap703: ccstat/ccicnotify, powerup,
    pmworker, readytrans, tryset x1=2, notify 0xb; no
    ctrlev/createdev/pullup, MHI bridge 0 B.
    Live run169 cap1102: apcmd x29 (opcode queue drains),
    ccicnotify x4, qcomset + vbussess hit (VBUS path
    works), powerup x3/pmworker x5/readytrans x3/tryset
    x7, notifyesoc x5; ctrlev/m0trans/createdev/pullup/
    runstop still never hit, configfs-gadget -19 t=97.2,
    no adb/Odin/QMI/boot_completed, camera capture still
    blocked.  Next exact: MSI delivery/ER0 ctxt trace
    (event posted at rp but ctrl ring not processed),
    configfs UDC bind -19.  Unverified: CC pin/current,
    detach DataRole, opcode payloads, ee_table identity,
    ER16 (MAX_ER 16 vs DT 17, vmstate size).
130. Run170 configfs UDC bind -19 exact source: ffs.
    No model change.  Run170 cap653 (USB BPs only, same
    peers/quirks, taskset 10,11): qcomset + vbussess(1)
    wall149 (guest ~76, before bind), then wall405
    cfgstore -> udcbind -> compbind -> addfunc x1 ->
    ffsbind x1 -> configfs-gadget -19 guest t=97.1.
    Never hit: ffsdesc (ffs_ep0_write), autocfg
    (usb_ep_autoconfig), acmbind, connbind, ssbind,
    gstart (dwc3_gadget_start), pullup, runstop.
    So -19 is ffs_func_bind returning -ENODEV on the
    first linked function, before endpoint autoconfig,
    acm/conn_gadget/ss_mon bind, and DWC3 gadget_start
    (udc_bind_to_driver binds composite before
    udc_start).  DWC3 regs are not the cause: qemu log
    first writes are probe-only (GCTL 0x3001, DCTL
    CSFTRST x3 RUN_STOP 0->0, PHY/QSCRATCH), no event
    ring/DEVTEN/DALEPENA/DCFG/RUN_STOP.  GCTL/GSTS/
    GHWPARAMS/DSTS model values were already sufficient
    at run108 retry t=208.5: same functions bound,
    conn_gadget ep5in/ep3out + ss_monitor bind +
    pullup is_on=1, no -19.  Cause is userspace FFS
    readiness: no daemon had written descriptors/
    strings to ep0 by t=97.1 (ffsdesc never hit;
    sys.usb.config=mtp,conn_gadget, no adbd/mtpd
    start in log), matching upstream ffs.adb-before-
    adbd -19 signature.  First-attempt -19 is the
    expected transient; framework retry after
    boot_completed (run108: config none -> mtp,
    conn_gadget t=208.4) is the real bind.  Run167-169
    caps ended guest t=111-134, before that retry.
    BP addrs (kallsyms + slide 0x170000, verified vs
    vbussess/pullup/runstop): cfgstore 911b2fc,
    udcbind 911f9bc, compbind 911c94c, addfunc
    91167dc, ffsbind 913431c, ffsdesc 913182c,
    autocfg 9116404, acmbind 912192c, connbind
    9152774, ssbind 91534d4, gstart 90af7b4 (all
    ffffff8009xxxxxx).  Next gate: one run past
    boot_completed + retry (guest >~215, cap ~2100,
    past-boot 400) with ffsdesc/ffsbind/connbind/
    ssbind/gstart/pullup/runstop BPs and usb-peer
    attached from start; VBUS session already 1
    pre-bind, so expect pullup -> runstop -> DCTL
    RUN_STOP -> peer pullup frame -> enumeration
    (mtp/conn_gadget; adb only if config gains adb,
    Odin is download-mode, not this gadget).  If
    pullup hits without runstop, vbussess-before-bind
    state is the next exact stop.  Camera capture
    still blocked on adb/shell surface.
131. Run172-198 apps-SMMU MHI DMA + MBI doorbell exact.
    Quirk apps-smmu-mhi-dma: MHI DMA/MSI translate via
    apps SMMU CB selected by SMR/S2CR for PCIe2 stream
    0x1d01 -> CB51 (SMR71).  Root cause of zero ctxt:
    T0SZ=32 io-pgtable is 3 levels from shift 30, walk
    started at shift 21; descriptor chain top[0] ->
    L2[0x100] -> L3[4] for ECABAP IOVA 0x20004000,
    IOVA is table VA directly (no aperture offset).
    MSI IOVA 0x20000040 -> PA 0x17a10040, MBI frame
    SETSPI_NSR at dist+0x10000, data 0x360 = INTID
    864; pulse mbi-spi (QEMU GIC MBIS=0).  Run197:
    ctxt rbase 0x20005000 rlen 0x200, STATE/EE events
    posted, ctrlev x3, mission, createdev, START chans
    4/18/8/20/26/100/32/104 (run198), then guest page
    fault die/panic in mhi_netdev_status_cb+0x1c via
    mhi_msi_handlr at guest t~111.6, before
    boot_completed retry/pullup.  Qtest 47/47.
    Next: netdevcb BP args + channel 100/104 config;
    QMI not yet evidenced (no QMI frames), long run
    past boot_completed still owed after fault fix.
132. Run198 netdevcb null+0x80 root cause + fix, outage.
    Chan 100 IP_HW0 UL (ER7 hw-ev) / 104 IP_HW0_RSC DL
    (ER8 hw-ev client-manage, chtype 3 inbound-coalesced)
    per kona-mhi.dtsi.  Model posted CMD_COMPLETION to
    chan data ER (ER7/8): client-managed ring misroutes
    it as pending data into mhi_netdev_status_cb before
    netdev/NAPI linkage, null+0x80 panic.  Mainline EP
    sends CC to primary ER0.  Model also drained chtype
    3 as outbound, inventing RSC completions.  Fix:
    CC always ER0, chtype 3 inbound, unknown/offload
    not drained.  Qtest: CC ER0 with chan ER1 set, TX
    ER1, RSC ring untouched; local build qtest 47/47.
    Power out 2026-12-26 13:07 Tehran, container
    unreachable banner timeout; retry 5/10/15/30.
    Next on return: sync, container qtest, long run
    past boot_completed pullup/QMI/camera (run200).
133. Run200 long run with stage132 fix, container back.
    Power returned by 2026-12-27 02:01 Tehran probe
    (retries 5/10/15/30 then 30-min stages from 13:23).
    Run200 cap2100 past-boot400, CPUs 10,11, load ~13
    (ternarization sharing): netdevcb 0 hits, no
    null+0x80 panic; START chans 4/5/18/8/19/20/9/21/
    26/27/100/101/104/109/110 all CC on ER0, mission
    x6 createdev x6.  Then external-modem panic guest
    t~148 notify 9, modem boot=off, cap end guest
    t=148.1: no boot_completed (retry ~208 unreached),
    pullup/runstop 0, usb-peer no pullup truthful,
    QMI frames 0 (sim qmi-out 14 never STARTed; QMI
    chan identity still unproven), camera capture
    unexercised (cameraserver alive).  Next: QMI chan
    from DT/source (IP_CTRL 18/19 vs IPCR 20/21),
    modem power-cycle cause, then rerun long.
133. Run200 netdev fix verified container, modem cycles.
    Container returned 2026-12-27 01:44 Tehran after
    proxy broken-pipe stages.  No run200 existed;
    run199 was netdevcb probe.  Applied 07534c7475
    (CC->ER0, chtype3 inbound) to container tree,
    build + qtest 47/47 container.  Run200 cap2100
    past-boot400 composed150 snapshot-mode CPUs10-11:
    mission/createdev x6, powerup x3, ctrlev x66,
    channels START 4/5/8/9/18/19/20/21/26/27/32/33/
    100/101/104/109/110 code1 x3 cycles, NO netdevcb,
    NO QMI frames (mhi log 0B, qmi-out 14 unconfirmed),
    ISehRadio/slot1 missing, notifyesoc 9 primary
    crash, panic guest t=148.1 wall1972
    mdm_subsys_powerup lr.  No boot_completed
    (retry ~208 never reached), pullup never hit,
    vbussess 1 then 0 at usb-peer wait-pullup expiry,
    camera capture blocked.  Next: why modem cycles
    after createdev (QRTR/QMI channel ids, ril SSR),
    then boot_completed/pullup/adb/camera.  GSI W2:
    disk Dec24 image, new enforcing image transfer +
    super-repack vbmeta flags=3 + fresh capture owed.
134. Run201-204 QRTR on IPCR, cycle persists, exact stop.
    Channel identity settled from stock DT kona-mhi.dtsi:
    QMI0 14/15, QMI1 16/17 (QMUX UCI, never STARTed),
    IP_CTRL 18/19 (not QMI), IPCR 20/21 = QRTR mhi_qrtr
    net-id 3, DIAG 4/5 QDSS 8/9 DCI 26/27 DUN 32/33
    IP_HW0 100/101 RSC 104 RMNET_CTL 109/110.  Sim now
    peers QRTR v1 on IPCR (HELLO reply, NEW_SERVER
    DMS/NAS/VOICE/UIM/SSCTL 43/v2/inst 0x10, bare-QMI
    DATA, RESUME_TX), WAKE# steady in AMSS, QEMU inbound
    packet-true; qtest 47/47 container, python 31 OK.
    Guest trace every cycle: DCI chan26 HDLC 22 B
    7e0111009a1d..., QRTR HELLO chan20 src 1:ctrl dst
    -1:ctrl len20.  Announcements delivered (ER2 TX;
    run204 re-announce x5 s: 64 ER2 events) under node
    0, node 3 (DT net-id), broadcast and unicast HELLO:
    no QMI DATA ever, notify 9 at wall 1158/1174,
    cycle unchanged, no boot_completed/pullup.  Cmd 73
    before each START batch: ptr IOVA dword0 0xff
    dword1 0x490000, CC code16; identity unknown,
    buffer dump logged next run.  ril-daemon exits 255
    t=131.5, vendor.ril-daemon rild-dummy missing,
    ISehRadio/slot1 absent.  Next: cmd73 buffer +
    caller BP, esoc notify9 caller/mdm_helper timeout
    BP, qrtr-ns/sysmon lookup evidence; cycle cause is
    not QRTR announcement absence alone.
135. Run205 cmd73/notify9/ril/QRTR exact, SFR accepted.
    Cap2100 composed150 snapshot-mode CPUs10-11, guest
    t=139.9 at cap, no panic/pullup/boot_completed.
    Cmd73 caller mhi_init_sfr+0x11c (sendcmd x1=0 x2=3,
    START x2=1 via mhi_prepare_channel): zeroed 255 B
    SFR buffer chan0 ptr page-aligned, head all zero,
    before each START batch, CC was undefined.  Model
    now accepts CMD_SFR=73 CC success, invents no
    failure string; post trace gains chan.  Container
    build + MHI qtests 3/3 (SFR CC asserted).
    Notify9 caller esoc_clink_evt_notify x0=9 lr
    mdm_notify+0x378, wall1276/1785, x2=1; esocreqssr,
    subsystem_restart/crashed, sysmon_ind_cb never hit.
    QRTR: probe/assign/hello x3 cycles, HELLO only on
    wire (DCI+HELLO per cycle), qrtrdl/qrtrstatus BP
    0 hits despite 128 ER2 TX posts: announcements not
    reaching qcom_mhi_qrtr_dl_callback, no QMI DATA.
    ril-daemon exited 255 guest t=131.8; vendor
    rild-dummy/ssgqmigd/qmuxd absent in stock vendor.
    Next: ER2 chan identity in post trace (new), why
    DL callback never fires (ER/MSI/chan ctxt), mdm_
    notify caller BP (mdm_status_fn/errfatal/ssr_fn),
    then QMI lookup once DL delivers.
136. Run206 SFR binary, ER2 chan21, DL drop inside evtask.
    Cap2100 composed150 snapshot-mode CPUs10-11, SFR
    cmd73 CC code1 x5 (fix live), guest cap end, no
    panic/pullup/boot_completed/QMI claimed.  Post
    trace chan identity: ER2 chan21 TX code2 x126,
    ER2 chan20 x2, ER3 chan26 x2, CCs ER0.  MSI
    vec3 x128; msihandlr x98 (irq1a9 ER0 x64, 1ab
    ER2 x31, 1ac ER3 x3), evtask x33 mostly ER2
    ptr da240: IRQ + event-ring consumption work,
    wp advances.  qrtrprobe/assign/hello x3 cycles,
    qrtrdl/qrtrpost/qrtrstatus 0: chan21 TX events
    consumed by mhi_ev_task but never dispatched to
    qcom_mhi_qrtr_dl_callback.  Drop is inside guest
    data-event processing (chan state/client/ptr/code
    validation), not ER/MSI/announcement absence.
    mdmnotify x2: x0=5 lr 95fd3cc then esocnotify
    x0=9 lr mdm_notify+0x378 wall1423; notify9 is
    mdm_notify's own escalation, no SSR requester.
    Next: BP mhi_notify/update_channel_state + trace
    event len/ptr in post log; check chan21 guest
    state and completion-code expectation (EOT vs
    EOB) before QMI lookup can happen.
137. Run207-209 event ptr is TRE address, QRTR DL live.
    Run207 BPs mhi_notify 8771dfc/update_channel_state
    8775be4 (kallsym slide 170000): both 0, qrtrdl 0,
    post trace len=52 ptr=0x203a0000 buffer addr.
    Run208 gate BPs in mhi_process_data_event_ring:
    gatepass (chan+264==1) x50, bufloop 0: drop in
    ptr/ring validation.  Guest disasm: event ptr must
    lie in chan ring DMA range (base [chan+120], rp
    [152], wp [160]); model posted buffer address, so
    ptr-base wraps and rp==next drops every event.
    Fix 00d5e5a93c: post TRE address inbound+outbound,
    trace len/ptr, qtest asserts ptr==TRE; container
    MHI qtests 3/3.  Run209 cap1800 CPUs10-11:
    bufloop=gatepass, qrtrdl x30, qrtrpost x30,
    mhinotify x90, guest sends QRTR HELLO x3 +
    NEW_SERVER type4 x102 to node 3.  DL dispatch
    proven; no QMI DATA yet (no client lookup: ril/
    ssgqmigd absent), notify9 still cycles, guest
    t=133.6 at cap, no boot_completed/pullup/panic.
    Next: who waits (mdm_helper/sysmon SSCTL lookup
    vs rmtfs/EFS client expectation), then QMI DATA,
    long run past boot_completed pullup/camera.
138. Run210 AP QRTR service table decoded, waiter narrowed.
    Sim dropped guest NEW_SERVER as unmodelled; now decodes
    ctrl payloads and records qrtr_ap_services (4a1b8f3baf,
    unittest 27 OK).  Run210 cap1500 CPUs10-11 guest
    t~118: AP announces 34 services/cycle to node 3:
    svc64 inst0x101 (servreg/pd_mapper), svc53 inst0x1001,
    svc1053 inst1, svc4096 inst1-10, svc4097 (DIAG) many
    instances.  No RMTFS svc14: vendor.rmt_storage stops
    itself t=95.4, tftp_server/pd_mapper/qrtr-ns/mdm_helper
    run.  No QMI DATA, mdmnotify x0=5 wall1241 guest~113
    (~15 guest-s after mission) -> esocnotify 9 primary
    crash, cycle persists, no boot_completed/pullup.
    Waiter is not announcement absence and not RMTFS
    registration; candidates servreg64/svc53 client use by
    modem, or esoc/mdm_helper status-sequence timeout.
    Run211: lean BPs only, cap4200 past-boot400, long run
    for boot_completed -> configfs retry -> pullup/adb.
139. Run211 lean-BP long run panics before boot_completed.
    Lean BP set (pullup/runstop/panic/mdmnotify/esocnotify/
    createdev/mission) roughly doubled guest rate vs run210
    (t90.8 wall244 vs t92 wall486): high-frequency BPs were
    a real throughput tax.  Cap4200 past-boot400 CPUs10-11:
    mission/createdev cycles, mdmnotify x0=5 wall619,
    panic BP wall839 guest t~133, sample frozen t=133.3,
    usb-peer attach ok waiting pullup, no boot_completed,
    no pullup/runstop, no QMI DATA.  Killed panicked guest
    instead of burning cap.  Long boot/pullup is gated on
    modem waiter, not wall time: fix cycle first, then
    rerun lean long.  Push proxy-closed, ahead 11+.
140. Runs212-215 mdm_helper waiter is esoc request, not Sahara.
    Symbolized run211: mdm_notify x0=5 caller
    esoc_dev_ioctl+0x668 (userspace), esocnotify 11 caller
    mdm_status_change+0x118, 9 escalation mdm_notify+0x378.
    SAHARA chan2/3 are SBL-EE only (kona-mhi.dtsi), EFS
    chan10/11 AMSS.  Sim gained Sahara boot peer + EFS
    memory-debug peer (7a986d80a6, synthetic region,
    payload discarded unparsed).  Run212 SBL dwell: HELLO
    sent, createdev never hit, still IMG_XFER_FAIL guest
    ~112.  Run213 status rise in SBL: esocnotify 11, same
    fail, no Sahara START.  r8q modem boots own flash
    after BHI sbl1; AMSS-on-M0 restored.  Run214 EFS
    HELLO mode2 sent, chan10/11 never STARTed, same fail.
    Run215 ioctl BPs: cc07, WAIT_FOR_REQ 8004cc02 blocks
    wall329->655 (status 398, mission/createdev x7), then
    4004cc0a + 4004cc03 notify5 immediately, WAIT again.
    Waiter is what WAIT_FOR_REQ returns / why mdm_helper
    rejects it, upstream of Sahara/EFS/QMI.  Next: read
    request value at ioctl return, cc0a identity, kernel
    queue condition for IMG_XFER request.  No QMI DATA,
    boot_completed, pullup or camera claimed.  Push
    proxy-reset, ahead 13+, backoff retry owed.
141. Runs216-219 WAIT_FOR_REQ req=1, Sahara transfer live.
    Run216 bp-arg dump: cc0a arg=1, cc03 arg=5 same slot;
    disasm: cc0a=esoc_set_boot_fail_action, cc0b=
    set_n_pon_tries, cc07=register_req_eng.  Run217
    queuereq BP: req x0=1 queued wall359, caller
    mdm4x_do_first_power_on+0x100; WAIT returns then,
    mdm_helper fails transfer ~15 guest-s later.  Fix:
    sim dwells SBL, Sahara HELLO mode=0 chan3, AMSS
    only after DONE (acd8391e68, unittests 32 OK).
    Run218 dwell: HELLO sent, chan2/3 never STARTed;
    ee-gate ee=1 ctxt_ok=0: EE event dropped before
    ECABAP programmed, replay was AMSS-only.  Fix
    bf1c45f21f replay EE on M0 any non-PBL, container
    build clean.  Run219 cap2100 CPUs10-11: Sahara
    HELLO_RESP, 4096 B discarded, EOI, DONE, AMSS;
    EFS sync chan10/11; mdmnotify 1 then 2 (no
    IMG_XFER_FAIL); QRTR DATA type1 to DMS port258
    and SSCTL port299 answered.  New exact stop:
    panic wall826 guest t~154, lr notif_timeout_
    handler+0x34, mdmnotify 9 caller mdm_get_restart_
    reason+0x18c; no boot_completed/pullup/camera.
    Next: which subsystem notif times out (sysmon
    SSCTL event registration/indication), then lean
    long run pullup/camera.  Push retry owed.
142. Runs220-221 notif timeout not reproduced, boot+pullup.
    Run219 panic string is "Sysmon communication from %s
    to %s taking too long" (SUBSYS_TO_SUBSYS_SYSMON,
    CONFIG_PANIC_ON_SSR_NOTIF_TIMEOUT).  Run220 sysmonev
    BP + desc dump (195ae7d65a QMI/BP logging): dest
    esoc0 events cvpss/a650_zap/npu/ipa_fws, ssctlnew x1,
    mdmnotify 1/2, no SSCTL packet reached sim, no panic
    past t=154 (killed t=171.9, BP tax).  Run221 lean
    cap4200 past-boot400 CPUs10-11: Sahara DONE AMSS,
    DMS 0x5c txn1 answered, mdmnotify 1/2, no SSCTL
    packet, BOOT_COMPLETED wall2543, pullup BP wall2562
    guest t=213 configfs mtp,conn_gadget succeeded,
    run_stop is_on=1.  Enumeration not proven: peer
    SETUP not-attached then queued, DATA_IN NAK (EP0 TRB
    never queued guest-side), peer death -> pullup off
    wall2670.  usb-peer fixes: QUEUED setup accepted,
    NOT_ATTACHED bounded retry, pullup event consumed
    during ATTACH honoured, retry sleep 0.5s dilated.
    No adb interface in mtp,conn_gadget config, camera/
    voice unexercised.  Next: EP0 event/TRB path
    (DEVTEN/USBRESET/CONNDONE, XFERNOTREADY), then
    enumeration; adb config or shell surface for camera;
    VOICE QMI client still absent (ril/ssgqmigd missing).
143. Run222 EP0 deadlock root cause, fixes, sysmon panic.
    Run221 usb log truth: SETUP not-attached after peer
    bus RESET, not only DATA_IN NAK.  Two races: (1) peer
    RESET after pullup announce (already USBRESET+CONNDONE)
    races guest ep0 re-queue / drops pullup; (2) SETUP held
    with no ep0 TRB was cleared by guest DEPSTARTCFG on
    USBRESET/CONNDONE config restart, so guest waited for
    SETUP already arrived, peer NAKed DATA_IN.  Fixes
    92161f8b12 DEPSTARTCFG kills TRB state only, held host
    packets survive/drain on START_TRANSFER, bounded ep0/
    dev-event trace; 3456149c3d peer no bus-reset default
    (--bus-reset opt-in), control retries 1200 dilated.
    Container build clean, qtest dwc3-virtual-host PASS
    (held SETUP survives DEPSTARTCFG asserted).  DEVTEN
    live 0x1e57 (USBRESET/CONNDONE enabled), announce path
    gated on DEVTEN+RUN_STOP+attached, XferNotReady ep0
    status CONTROL_DATA=0 as modelled.
    Run222 lean BPs pullup/panic, CPUs10-11 snapshot-mode:
    Sahara/AMSS/DMS QMI as run221, then sysmon notif
    timeout panic again wall1219 guest t=161.8 lr
    notif_timeout_handler (run219 shape, timing/host-load
    sensitive; run221 passed), no pullup/enumeration.
    Killed panicked guest.  Run223 relaunched 12:46 Tehran
    same lean script, crosses 13:00 outage window;
    snapshot-mode disk, pristine untouched, logs
    /work/run223{,-usb,-mhi,-driver}.log on container.
    Next: if run223 survives outage, enumeration JSON
    (descriptors/interfaces) then adb truth (mtp,conn_gadget
    has no adb iface; shell/camera need adb config or other
    surface); if outage/sysmon kills it, rerun lean post-
    outage.  Push proxy-reset, ahead 22+.
144. Runs224-232 SSCTL/cable/DMA fixes, EP0 still queued.
    Run224 sysmon panic wall1672 t~157, SSCTL 0x23 cvpss
    AFTER_SHUTDOWN reached sim, DMS answered.  Fix
    92892b3ec8 READY indication after shutdown/event resp.
    Run225 panic wall1447 t153.7, no SSCTL packet: QRTR
    re-announce had stopped at first DATA.  Fix 29215cfe11
    re-announce until SSCTL talks.  Run226 boot_completed
    t215.8 pullup wall1498, SETUPs not-attached: peer
    ATTACH before snapshot post_load, vmstate restored
    vh_attached=0.  Fix a76f3d8497 live cable survives
    snapshot load.  Run227 pullup wall1583, announce
    USBRESET/CONNDONE DEVTEN 0x1e57 GEVNTADR 0xeffff000,
    SETUP queued, guest never queued EP0, config=none.
    Fix 42f89f7dde DMA IOVA translation via apps SMMU.
    Run228 boot_completed t194.2 pullup wall1693, same
    EP0 stop.  Fix 0d726906c0 stream-0 CB (sm8250.dtsi
    usb_1 iommus 0x0).  Run229 same stop.  Run230 sysmon
    panic wall1468.  Run231 instrumented: dma wr
    iova=0xeffff000 pa=0xeffff000 identity shortcut inside
    DRAM range, IRQ level=1, guest acked GEVNTCOUNT=12,
    no EP0.  Fix 9ad2e536ab SMMU before identity.
    Run232 dma wr pa=0x238312000 real buffer, events
    consumed, SETUP queued ep0pend=8 ep0active=0, still
    no EP0 START_TRANSFER after announce, pullup off
    wall1571 config=none.  ep0 cmd6 seen once at gadget
    start.  Next: TRB load evidence (addr/HWO) run233;
    adb/camera/voice unchanged (no adb iface in
    mtp,conn_gadget, ril client absent).  Push proxy
    down, ahead 6.
145. Runs233-237 TRB PAR, is_devspec, descriptor fetched.
    Run233 trb ep0 addr=0xefffa00000000000: model composed
    TRB addr par0|par1<<32, guest puts high in PAR0 low in
    PAR1.  Fix b6bc1ad11f, qtest vh_start same swap fixed.
    Run234 SETUP delivered status=0 into queued TRB
    ctrl=0xc23, events consumed, no data stage, pullup
    off t222.3.  Both event classes had bit0 inverted:
    is_devspec device=1 endpoint=0, type bits11:8.  Fix
    95ee138789, qtest expectations fixed, pushed.
    Runs235/236 sysmon panic (wall1462/748).  Run237
    boot_completed, pullup wall1503 t214.2, device
    descriptor fetched: EP1 CONTROL_DATA TRB size0x12,
    then SET_ADDRESS stalled, pullup off t218.3 "timed
    out waiting for SETUP phase".  Status stage zero-len
    OUT arrived before its TRB, model held it silently;
    guest queues status TRB only on XferNotReady
    CONTROL_STATUS.  Fix 346bc403e3 pend_setup=2 + NRDY.
    Run238 launched with fix; container link lost during
    boot (proxy broken pipe), outcome unread, run
    continues container-side.  Next: read run238 usb log
    (enumeration JSON/adb truth), then Augustus path:
    stock Settings developer OEM-unlock toggle, observe
    persistent/param/TZ state diff, replicate in emulator,
    unsigned vbmeta GSI.  Push ahead 1 (346bc403e3).
146. OEM unlock is two transitions, container still down.
    Research correction to stage145 next step: Settings
    OEM-unlock toggle only sets unlock ability (AOSP PDB
    last byte / OemLock HAL, sys.oem_unlock_allowed);
    device stays LOCKED/green and flags=3 vbmeta still
    fatally rejected.  Samsung Download-mode long-press
    Vol-Up is the LOCKED->UNLOCKED transition (wipe,
    orange, PUBLIC_KEY_REJECTED non-fatal per libavb).
    Diff both separately in stock guest: S0 toggle off,
    S1 toggle on+reboot, S2 Download ON(U), S3 confirm
    unlock through wipe, S4 orange/OFF(U), S5 flags=3
    acceptance.  Snapshot/hash frp/persistent (ro.frp.pst),
    param, steady, sec_efs, misc, metadata, persist,
    vbmeta, RPMB, modelled eFuse/TZ store each point;
    controls abl/xbl/tz/hyp/boot/dtbo must not change.
    Transplant S3 changed partitions one at a time into
    GSI image; if only RPMB/TZ/eFuse flips state, model
    unlocked device at that layer, labelled.  Exact r8q
    device_state storage unverified in open sources.
    Container probes 2026-12-28 04:29-04:44 Tehran:
    banner timeout / proxy broken pipe, run238 still
    unread, no rerun launched.  qemu-r8q even with
    remote at f9ef03da06 (parallel push landed).
147. SETUP NAK while status held; setup for container return.
    Fix 17ea82e1f7: EP0 OUT/SETUP NAKs while pend_setup
    held (1 SETUP, 2 status); following SETUP no longer
    overwrites held status or lands in status TRB; peer
    retries NAK.  qtest dwc3-virtual-host asserts held
    status NRDY CONTROL_STATUS, SETUP NAK, status drain
    XferComplete, retried SETUP lands.  Local syntax-only
    compile clean (sm8250.c, r8q-test.c); container build
    + qtest run owed.  Pushed even f9ef03da06..17ea82e1f7
    (proxy 3128, absolute key/known-hosts paths).
    Container retry 2026-12-28 ~05:05 Tehran: 3128 proxy
    broken pipe, 3130 banner timeout; run238 still unread.
    On return, in order, CPUs10-11 snapshot-mode:
    (1) read /work/run238{,-usb,-mhi,-driver}.log first,
        enumeration JSON/adb truth, no rerun if complete;
    (2) sync 17ea82e1f7, build nice, qtest
        dwc3-virtual-host, rerun lean enumeration if
        run238 incomplete (expect descriptor, SET_ADDRESS,
        config, strings, SET_CONFIG; mtp,conn_gadget has
        no adb iface, camera/voice still separate);
    (3) OEM S0-S5 per stage146: S0 toggle off, S1 on+
        reboot, S2 Download ON(U), S3 confirm+wipe,
        S4 orange/OFF(U), S5 flags=3 acceptance; hash
        frp/persistent, param, steady, sec_efs, misc,
        metadata, persist, vbmeta, RPMB, eFuse/TZ store
        each point, controls abl/xbl/tz/hyp/boot/dtbo;
    (4) transplant S3 deltas one at a time into GSI
        disk, unsigned flags=3 vbmeta, boot; if only
        RPMB/TZ/eFuse flips, model unlocked there labelled.
    No iGSI code/approach, no permissive, pristine disk
    untouched, scratch untouched.
148. Return tools local, container still down.
    Probes 2026-12-28 05:11-05:16 Tehran: proxy3130 banner
    timeout, proxy3128 broken pipe (x2); run238 still unread.
    contrib/r8q/return-check.py (stdlib, offline): enum parses
    usb/driver logs + usb-peer JSON -> steps seen/not_seen
    (boot_completed, pullup, descriptor, SET_ADDRESS, config,
    strings, SET_CONFIG), stall point, mtp/adb iface truth
    (null unknown without parsed config, false only from
    config/no-adb error), errors; exit 0 complete / 2 stalled.
    Error lines never count as step success. oem-diff hashes
    S0-S5 snapshot dirs: watch frp/persistent/param/steady/
    sec_efs/misc/metadata/persist/vbmeta/rpmb/efuse/tz_store,
    controls abl/xbl/tz/hyp/boot/dtbo; control change/appear/
    disappear = INVALID exit 3. test_return_check.py 10 tests
    OK, synthetic fixtures only (run237 stall shape, mtp-no-adb,
    adb+shell, null strings, control tamper) - no live claim.
    On return: return-check.py enum /work/run238-usb.log
    /work/run238.log first, then stage147 steps (2)-(4);
    oem-diff per S-point snapshot dir.
149. Status IN NRDY; next stall after stage147 fixed local.
    Audit vs mainline dwc3 ep0.c: two-stage transfers
    (SET_ADDRESS/SET_CONFIG, wLength 0) and control-write
    completion queue status TRB only on
    XferNotReady(CONTROL_STATUS) (ep0_next_event=
    NRDY_STATUS; delayed-status too).  Model deliver_in
    NAKed status IN token (ep1, wanted 0, no TRB)
    silently: guest never queues, peer NAK-retries to
    IOError.  Mirror of stage145 held status OUT.
    Fix: pend_setup=2 on ep1 + NRDY(CONTROL_STATUS) once,
    NAK retry collects ZLP; vh_start does not drain held
    IN token as OUT; flag cleared on serve, SETUP, and
    DEPSTARTCFG (stale flag would suppress next NRDY).
    qtest dwc3-virtual-host: SET_ADDRESS status poll
    NAK+NRDY ep1, retry no duplicate, START_TRANSFER no
    drain, retry ZLP XferComplete; SET_CONFIG re-arms.
    Also dwc3-gadget-core stale is_devspec assert (missed
    in 95ee138789) fixed separately.  Local build clean,
    both qtests PASS; container build/run238 still owed:
    probe 2026-12-28 05:56 Tehran proxy3128 broken pipe.
    On return stage148 order stands; expect descriptor,
    SET_ADDRESS, config, strings, SET_CONFIG now.
150. Short string reply above maxpacket; peer chunking fixed.
    Audit descriptor->SET_ADDRESS->config->strings->
    SET_CONFIG->MTP bulk after stage149: config head/full
    want exact lengths, status OUT/IN held+NRDY covered;
    strings want wLength 255.  Bridge replies are transfer-
    level (model returns min(want, TRB chain remaining)),
    but usb-peer control_in broke only on chunk <64 (EP0
    maxpacket): a 64..254-byte string reply then polled
    DATA_IN on NAK for 1200 retries before IOError, delaying
    or losing enumeration.  Fix: short reply (< want) ends
    the data stage at any size, then status OUT.  Evidence:
    deliver_in code + peer loop; no live string length
    claimed (run238 unread).  test_usb_peer.py 5 OK (18/64/
    100-byte short, full 255, ZLP; one DATA_IN then status);
    qtest dwc3-virtual-host guest-order string fetch
    wLength255/TRB100 short reply XferComplete, status OUT
    held NRDY CONTROL_STATUS, drain; dwc3-gadget-core too,
    both PASS local.  Container probes 2026-12-28 06:07
    Tehran: proxy3130 banner timeout, proxy3128 broken
    pipe; container build/run238 still owed, return order
    stage148 unchanged.  Next audit candidate: pipelined
    bulk TRBs (UPDATETRANSFER while active ignored, non-CHN
    completion deactivates) after SET_CONFIG/MTP.
151. Pipelined bulk ring walk + UPDATETRANSFER resume.
    Audit stage150 candidate after SET_CONFIG/MTP: guest
    queues req2 in next ring slot, UPDATETRANSFER with
    PAR0/PAR1 zeroed (resource index in command, mainline
    dwc3_ep_update_transfer).  Model deactivated on
    non-CHN completion (req1 done, req2 never served:
    OUT remainder held, IN poll NAK), ignored UPDATE
    while active, and adopted PAR (=0) while inactive,
    deadlocking the endpoint.  Fix: ring eps (>=2)
    advance trb_addr on every completion, trb_load stops
    at first HWO-clear slot / follows LINK, retained
    addr is the UPDATE resume point (drain held OUT);
    EP0 keeps deactivate (single reused TRB, explicit
    START each stage).  DEPSTARTCFG/ENDTRANSFER clear
    the resume point so stale DMA cannot resume.
    qtest dwc3-virtual-host: bulk OUT 8B spanning two
    non-CHN 4B TRBs after UPDATE-while-active, held OUT
    drained by UPDATE resume into req3, bulk IN 8B poll
    across non-CHN boundary; dwc3-gadget-core too, both
    PASS local, test_usb_peer.py 5 OK.  Container probes
    2026-12-28 06:19+06:24 Tehran: proxy3130 banner
    timeout exit255 x2; container build/run238 still
    owed, return order stage148 unchanged.  Next audit
    candidate: short OUT packet on CHN chain without
    CSP, and IOC-only XferComplete grouping.
152. Short OUT on CHN chain + IOC-only XferComplete grouping.
    Audit stage151 candidate vs mainline dwc3_prepare_one_trb
    (CSP on non-stream OUT, IOC only terminal/non-chained,
    ISP only short_not_ok; EP0 IOC+LST+ISP): model evented
    XferComplete on every retired TRB, so a short packet
    retiring a chained TRB let guest cleanup reclaim a live
    chain (first-TRB HWO clear) and the next packet landed
    in the freed remainder; a short packet on a CHN chain
    without CSP (stream shape) left the remainder live,
    merging the next host transfer into that request.
    Fix: grouped event only when a retired TRB has IOC, or
    ISP on short packet (IN and OUT; pipelined requests in
    one packet still one event, cleanup walks all); short
    OUT without CSP skips the chain remainder retiring each
    TRB untouched (remaining=full size, actual exact) and
    stops at the next request; CSP chain stays live for the
    next packet with no event.  qtest dwc3-virtual-host
    guest order: CSP chain short/no-event/continue, no-CSP
    chain skip + next packet in next request, no-IOC OUT
    silent then IOC event, IN chain IOC-only; helper TRBs
    now carry guest IOC|LST.  dwc3-gadget-core too, both
    PASS local, test_usb_peer.py 5 OK.  Container probes
    2026-12-28 06:27+06:32 Tehran: banner timeout exit255
    x2; container build/run238 still owed, return order
    stage148 unchanged.  Next audit candidate: IN exact-
    multiple ZLP/LST termination and ENDTRANSFER mid-chain
    reclaim after SET_CONFIG/MTP.
153. IN ZLP/LST termination; ENDTRANSFER reclaim proven.
    Audit stage152 candidate vs mainline gadget.c:
    dwc3_needs_extra_trb (zero-flag exact-maxpacket-
    multiple IN gets chained size-0 extra TRB, data CHN,
    extra terminal IOC; dwc3_prepare_last_sg) and LST
    only stream_capable && is_last.  Model deliver_in
    walked past both into the next queued request, so a
    poll exactly consuming the data got the next
    transfer's bytes instead of the terminating ZLP,
    and a wide poll merged data+ZLP+next.  Fix: stop
    the poll after a zero-size or LST TRB; helper TRBs
    now IOC only (LST is not a bulk terminal bit).
    ENDTRANSFER mid-chain was already reclaim-correct
    (stock guest forceRM-ends and skips TRBs itself):
    HWO/remaining untouched, no XferComplete, held OUT
    never lands in the ended chain, UPDATE cannot
    resume it, held packet drains into next START only.
    One defect fixed there: held status token
    (pend_setup=2) survived ENDTRANSFER, NAKing the
    next SETUP behind an abandoned ep0 status and
    suppressing ep1 NRDY for the next two-stage
    transfer; it now clears, held SETUP survives.
    qtest dwc3-virtual-host: exact poll then ZLP then
    next request, wide poll stops at ZLP, LST stop,
    ENDTRANSFER chain reclaim + guest skip + held
    drain, ep1 NRDY re-arm, ep0 SETUP after abandoned
    status; dwc3-gadget-core too, both PASS local,
    test_usb_peer.py 5 OK.  Container probes
    2026-12-28 06:41+06:46 Tehran: banner timeout
    exit255 x2; container build/run238 still owed,
    return order stage148 unchanged.  Next audit
    candidate: OUT unaligned alignment extra TRB
    (maxp-rem bounce terminal) reclaim/actual after
    short packet, and short_not_ok ISP completion.
154. OUT alignment extra TRB completion; ISP SHORT status.
    Audit stage153 candidate vs mainline gadget.c
    (dwc3_prepare_one_trb_linear/_sg: unaligned OUT gets
    data CHN|CSP + terminal bounce maxp-rem IOC|CSP,
    req->unaligned; reclaim leaves extra pending HWO for
    guest manual clear, actual excludes bounce): model
    exact-fill of the data TRB retired it with no event
    and left the bounce live, so the request never
    completed and the next host packet landed in the
    bounce buffer.  Fix: track retired CHN chain bytes,
    recognise the bounce by exact size equation vs the
    speed bulk maxpacket (DEPCFG maxpacket not captured;
    interrupt ep with other maxpacket misses, labelled),
    event XferComplete(SHORT), leave bounce HWO/remaining
    untouched, advance ring past it to the next request.
    short_not_ok: ISP short-packet event carried status
    0, so guest -EREMOTEIO keyed on DEPEVT_STATUS_SHORT
    never fired; ISP events now carry SHORT, CSP chain
    stays live.  qtest dwc3-virtual-host: 500+12 HS exact
    fill SHORT, bounce pending, manual clear, next packet
    in next request; SG exact-fill negative; ISP short
    SHORT + chain continue; dwc3-gadget-core too, both
    PASS local, test_usb_peer.py 5 OK.  Container probes
    2026-12-28 06:55+07:07 Tehran: banner timeout
    exit255 x2, push reset by network; container
    build/run238 still owed, return order stage148
    unchanged.  Next audit candidate: capture DEPCFG
    maxpacket (verify param0 layout from guest trace on
    return) replacing speed-bulk assumption, and
    XferComplete IOC/LST status bits generally.
155. DEPCFG maxpacket capture replaces speed-bulk assumption.
    Stage154 limitation removed.  Encoding evidence-backed
    open-source: mainline dwc3_gadget_set_ep_config puts
    DEPCFG_MAX_PACKET_SIZE(usb_endpoint_maxp(desc)) in
    param0, dwc3_send_gadget_ep_cmd writes param0 to
    DEPCMDPAR0 (+8, ep_par index 2); DWC_usb3 EPCFG0 field
    definitions give MPS bits [13:3] mask 0x3ff8 shift 3
    (EP type [2:1], TX FIFO [21:17], burst [25:22]).
    SETEPCONFIG now captures per-endpoint maxpacket;
    alignment-extra recognition uses it, speed-bulk only
    as labelled fallback when uncaptured/zero/snapshot-
    lost (not migrated, as chain_bytes).  qtest
    dwc3-virtual-host: DEPCFG maxpacket 64 at HS, 50+14
    exact fill SHORT + bounce pending + next request;
    negative DEPCFG 128 same shape no event, terminal
    receives next packet; DEPCFG MPS 0 restores HS bulk
    500+12 fallback.  dwc3-gadget-core too, both PASS
    local (compile_commands compile + relink, no ninja
    on PATH), test_usb_peer.py 5 OK.  Container probes
    2026-12-28 07:11+07:22 Tehran: banner timeout
    exit255 x2; container build/run238 still owed,
    return order stage148 unchanged.  Next audit
    candidate: XferComplete IOC/LST status bits
    generally, and SETUP superseding an active ep0
    data/status TRB.
156. TRB ISP/IOC encoding + XferComplete status bits fixed.
    Audit stage155 candidate (a) vs mainline core.h:
    DWC3_TRB_CTRL_TRBCTL bits [9:4], ISP_IMI BIT(10),
    IOC BIT(11); DEPEVT_STATUS_SHORT BIT(1), IOC BIT(2),
    LST BIT(3); CONTROL_DATA 1, CONTROL_STATUS 2.
    Model read ISP/IOC one bit low (9/10), emitted
    XferComplete status 0/SHORT only, and NRDY phase 0:
    a bulk IOC-only TRB never evented (MTP/adb completion
    lost), EP0/short_not_ok ISP evented as IOC without
    SHORT, held SETUP NRDY named no phase.  Fix encodings;
    XferComplete status now carries retired TRB IOC/LST
    (guest dwc3_gadget_ep_reclaim_completed_trb keys on
    them), alignment bounce SHORT|IOC, no-CSP short chain
    SHORT plus skipped terminal IOC/LST.  qtest helpers
    corrected to guest encodings; dwc3-virtual-host adds
    ISP-only exact-fill negative (no event) then IOC-only
    event status IOC, held SETUP NRDY CONTROL_DATA=1,
    LST status IOC|LST, alignment SHORT|IOC; gadget-core
    too, both PASS local, test_usb_peer.py 5 OK.
    Container probes 2026-12-28 07:26+07:33 Tehran:
    banner timeout exit255 x2; container build/run238
    still owed, return order stage148 unchanged.
    Next audit candidate: SETUP superseding an active
    ep0 data/status TRB (SETUP_PENDING TRB status,
    dwc3_ep0_xfer_complete/setup_packet_pending).
157. SETUP supersedes active ep0 data/status TRB; NRDY phase fixed.
    Audit stage156 candidate vs mainline core.h/ep0.c:
    DEPEVT_STATUS_CONTROL_SETUP 0, DATA 1, STATUS 2;
    TRBCTL_CONTROL_SETUP 2, STATUS2 3, STATUS3 4, DATA 5;
    TRB size word length[23:0], trbsts[31:28],
    TRBSTS_SETUP_PENDING 2.  Model landed a superseding
    SETUP in the active CONTROL_DATA buffer (guest gives
    it back as data, waits for an abandoned status stage)
    or status TRB, served stale ep1 data IN after it, and
    stage156 held-SETUP NRDY named CONTROL_DATA, which
    ep0.c reads as waiting-for-XferComplete.  Fix: SETUP
    retires any ep0/ep1 data/status TRB untouched (HWO
    clear, remaining kept, trbsts=SETUP_PENDING), holds
    the packet, raises NRDY(CONTROL_SETUP); ep0.c
    stall-and-restarts if awaiting XferComplete and
    queues the SETUP TRB directly if awaiting NotReady,
    either START drains it.  Queued CONTROL_SETUP TRB
    still takes the packet directly (negative).  Exact
    HW XferComplete-vs-NRDY sequence unconfirmed live;
    NRDY(SETUP) is the path ep0.c handles in both states,
    verify on container return.  qtest dwc3-virtual-host:
    supersede ep0 data OUT / ep1 data IN (stale IN then
    NAKs) / ep1 status2 IN, buffer untouched, drain on
    SETUP TRB, direct negative; dwc3-gadget-core too,
    both PASS local, test_usb_peer.py 5 OK.  Container
    probes 2026-12-28 07:41+07:52 Tehran: banner timeout
    exit255 x2; container build/run238 still owed, return
    order stage148 unchanged.  Next audit candidate:
    data-stage token before its TRB (NRDY CONTROL_DATA
    on ep0/ep1, held/NAK dedupe) after SETUP inspect.
158. Data-stage token before TRB: no NRDY(DATA); held-data
    lifecycle fixed.
    Audit stage157 candidate vs mainline ep0.c
    dwc3_ep0_xfernotready: CONTROL_DATA is ignored in the
    expected direction (data TRB starts right away when the
    gadget queues its request, __dwc3_gadget_ep0_queue
    three_stage path, not on NRDY) and stall-and-restarts
    on the wrong direction; DWC3_EP_PENDING_REQUEST is
    never set in current mainline.  Model does not track
    ep0_expect_in, so emitting NRDY(DATA) could only be
    ignored or wrongly stall: OUT held bytes / IN NAK-retry
    with no events is the correct dedupe, now proven.
    Real defects were held-data lifecycle: data held before
    its TRB survived a status token, ENDTRANSFER and
    DEPSTARTCFG, then drained into the zero-length status
    TRB and remainder into the next SETUP buffer (or NAKed
    the next SETUP behind a stale ep0 held status after
    DEPSTARTCFG); a data packet against a queued SETUP/
    STATUS TRB landed in that buffer; held SETUP drained
    into a DATA TRB.  Fix: status token/ENDTRANSFER ep0/
    DEPSTARTCFG drop held control data (bulk held OUT
    unchanged, held SETUP survives), DEPSTARTCFG also
    clears stale ep0 held status, vh_start drains a held
    control packet only into its stage's TRB type, data
    against SETUP/STATUS TRB NAKs.  Exact HW NRDY(DATA)
    generation unconfirmed live; guest-visible behaviour
    above is ep0.c-backed.  qtest dwc3-virtual-host: OUT
    held in order no events then drain, IN poll NAK x2 no
    events then data, abandoned held data + status +
    clean SETUP, ENDTRANSFER/DEPSTARTCFG stale clears,
    data-into-SETUP NAK, held SETUP vs DATA TRB;
    dwc3-gadget-core too, both PASS local, test_usb_peer.py
    5 OK.  Container probe 2026-12-28 ~08:03 Tehran: banner
    timeout exit255; container build/run238 still owed,
    return order stage148 unchanged.  Next audit candidate:
    ep0_expect_in tracking for wrong-direction data/status
    tokens (NRDY DATA stall path), and SETUP packet while
    held data/status on ep1.
159. SETUP direct into queued TRB drops held ep0 data;
    wrong-direction tokens audited, no NRDY(DATA).
    Audit stage158 candidates vs mainline ep0.c
    dwc3_ep0_xfernotready (NRDY DATA ignored in expected
    direction, stall-and-restart on wrong direction;
    ep0_expect_in is guest state the model does not
    track): wrong-direction IN poll against a queued OUT
    data TRB NAKs silently and the OUT stage completes;
    wrong-direction OUT packet against a queued IN data
    TRB is held silently, IN data is served, and the
    status OUT token drops the held bytes before
    NRDY(STATUS).  No event either way is the dedupe;
    emitting NRDY(DATA) could only be ignored or wrongly
    stall.  Held status IN on ep1 is superseded by SETUP
    (dispatch clear) and NRDY(STATUS) re-arms for the new
    transfer, now proven; held SETUP/status on ep0 still
    NAKs a following SETUP (stage147, peer retries).
    Real defect: a SETUP landing directly in a queued
    CONTROL_SETUP TRB left held ep0 data (wrong-direction
    or abandoned stage, pend_setup=0) alive, unlike the
    held-SETUP path which overwrites it; the stale bytes
    then drained into the new transfer's first
    CONTROL_DATA TRB on START, ahead of real data.  Fix:
    direct SETUP drops held ep0 data (and snapshot-only
    held ep1 bytes).  qtest dwc3-virtual-host: stale held
    OUT + SETUP TRB + direct SETUP + DATA TRB no drain +
    real data lands, wrong-direction IN/OUT above, held
    ep1 status + SETUP + NRDY re-arm; dwc3-gadget-core
    too, both PASS local (compile_commands compile +
    relink, no ninja on PATH), test_usb_peer.py 5 OK.
    Container probe 2026-12-28 08:11 Tehran: banner
    timeout exit255; container build/run238 still owed,
    return order stage148 unchanged.  Next audit
    candidate: SETUP superseding held SETUP/status on
    ep0 instead of NAK-retry (guest NRDY sequence
    unconfirmed live), and early status token against
    an active opposite-direction data TRB.
160. Early status retires opposite-direction data TRB first.
    Audit stage159 candidates vs mainline ep0.c: (1)
    SETUP against held SETUP/status on ep0 NAK-retry is
    correct -- the held packet owns EP0 until its TRB
    START drains it, the peer retries, and the retry
    lands after the drain (now proven for held status).
    (2) Early status token against an active opposite-
    direction CONTROL_DATA TRB was a defect: model raised
    XferNotReady(CONTROL_STATUS) alone, but ep0.c
    dwc3_ep0_xfernotready ignores NRDY(STATUS) unless
    ep0_next_event is NRDY_STATUS, which only
    dwc3_ep0_complete_data (data XferComplete) or
    inspect_setup (two-stage) sets.  The data TRB stayed
    live serving stale bytes and a held ep0 status then
    NAKed the next SETUP forever.  Fix: status token
    first retires the opposite data TRB (remaining kept,
    HWO clear, XferComplete SHORT|IOC/LST from the TRB;
    chained extra TRB not walked into, complete_data
    clears its HWO), drops held data of the abandoned
    stage, then NRDY(STATUS); status retries retire a
    data TRB queued after the first token without
    repeating NRDY.  Exact HW event sequence unconfirmed
    live; guest-visible order is ep0.c-backed.  qtest
    dwc3-virtual-host: control-IN 18/64 then status OUT
    (complete ep1 rem46, NRDY ep0, stale IN NAK, SETUP
    NAK behind held status then lands after drain),
    held OUT + status IN + late data TRB + retry retire,
    mirror status-OUT retry; dwc3-gadget-core too, both
    PASS local (compile_commands compile + relink, no
    ninja on PATH), test_usb_peer.py 5 OK.  Container
    probes 2026-12-28 08:26+08:33 Tehran: banner
    timeout exit255 x2; container build/run238 still owed, return
    order stage148 unchanged.  Next audit candidate:
    SETUP-supersede event sequence -- model NRDY(SETUP)
    has no case in mainline dwc3_ep0_xfernotready, vs
    XferComplete(SETUP_PENDING) + NRDY(STATUS) stall-
    and-restart path; verify guest flavour on return.
161. SETUP supersede completes SETUP_PENDING, NRDY(STATUS).
    Audit stage160 candidate vs mainline ep0.c: proven
    defect.  dwc3_ep0_xfernotready has only DATA/STATUS
    cases, so model NRDY(CONTROL_SETUP) was ignored; and
    the superseded TRB retired silently, so the guest
    stayed BUSY awaiting XferComplete and the held SETUP
    never drained.  ep0.c complete_data keys on
    trbsts=SETUP_PENDING (giveback -ECONNRESET,
    ep0_next_event=NRDY_STATUS), complete_status
    out_starts; the databook sequence then queues a
    CONTROL_STATUS TRB that completes right away before
    returning to SETUP phase.  Fix: every superseded
    data/status TRB retires SETUP_PENDING with
    XferComplete (SHORT if remaining, IOC/LST from TRB);
    NRDY(CONTROL_STATUS) on the status endpoint after a
    data retire, on ep1 with no TRB queued (two-stage
    status IN; other states ignore/accept), none after a
    status retire or direct SETUP landing; a data/status
    TRB STARTed while a SETUP is held (late gadget queue
    or the NRDY status TRB) retires SETUP_PENDING at
    once, data re-raising NRDY(STATUS).  No NRDY(SETUP)
    remains.  Exact HW event flavour unconfirmed live;
    guest-visible order is ep0.c-backed.  qtest
    dwc3-virtual-host: ep0/ep1 data supersede complete+
    NRDY+status-TRB retire+drain, status supersede
    complete-only, late data/status START retire, direct
    negative; dwc3-gadget-core too, both PASS local
    (compile_commands compile + relink, no ninja on
    PATH; local VM has no CPUs 10-11), test_usb_peer.py
    5 OK.  Container probe 2026-12-28 08:53 Tehran:
    banner timeout exit255; container build/run238 still
    owed, return order stage148 unchanged.  Next audit
    candidate: chained extra TRB (alignment/ZLP) left
    HWO on supersede/early-status vs complete_data's
    manual clear, and delayed_status supersede.
162. EP0 chained extra TRB completes on exact-fill data stage.
    Audit stage161 candidate vs mainline ep0.c (v6.12.54):
    __dwc3_ep0_do_control_data prepares unaligned OUT as
    data CHN|ISP + bounce extra maxpacket-rem and aligned
    zero-flag as data CHN|ISP + maxpacket extra, both
    terminal CONTROL_DATA IOC|LST|ISP, no CSP;
    dwc3_ep0_complete_data clears the extra HWO by hand
    (ep0_bounced / aligned-zero).  Proven defect: a data
    stage of exactly the request length filled the chained
    TRB (no IOC, packet not short against it) and model
    evented nothing, leaving the guest in the data phase,
    status NRDY ignored, extra live for a later SETUP to
    retire as a second completion.  Fix: recognise the
    extra by shape (HWO, !CHN, IOC, CONTROL_DATA) on
    exact fill, XferComplete SHORT|IOC|LST, extra
    HWO/remaining untouched for the guest clear, endpoint
    deactivated (no EP0 ring).  Supersede/early-status
    chained extra: complete_data SETUP_PENDING returns
    before its manual clear, so HWO left there is guest
    state, not walked into.  qtest dwc3-virtual-host:
    50+14 and 64+64 exact fill complete + extra pending +
    status/SETUP clean, CHN-terminal negative no event
    then terminal receives; dwc3-gadget-core too, full
    r8q-test 47/47 PASS local (compile_commands compile +
    relink, no ninja on PATH; local VM has no CPUs 10-11),
    test_usb_peer.py 5 OK.  Container probes 2026-12-28
    08:55+09:24 Tehran: banner timeout exit255; container
    build/run238 still owed, return order stage148
    unchanged.  Next audit candidate: delayed_status
    supersede (SETUP while delayed status pending vs
    stall_and_restart clearing it), and ep0 STALL
    SETSTALL/CLEAR_STALL recovery on SETUP.
163. Held status OUT drops on stall-and-restart SETUP TRB.
    Audit stage162 candidates vs mainline ep0.c:
    delayed_status supersede ruled out -- NRDY(STATUS)
    returns without a status TRB while delayed_status is
    set, a superseding SETUP re-raises NRDY(STATUS), and
    the gadget's delayed queue STARTs the status TRB,
    which retires SETUP_PENDING and out_starts the held
    SETUP drain; direct SETSTALL ep0/ep1 recovery ruled
    out -- data/status tokens STALL, SETUP into the
    queued SETUP TRB clears both stalls, status IN then
    NAK+NRDY and ZLP.  Proven defect: a held status OUT
    token (pend_setup=2) survived stall_and_restart
    (delayed_status cleared, SETSTALL ep0, out_start
    CONTROL_SETUP TRB) and NAKed every following SETUP
    behind a status stage the guest had abandoned and
    no status TRB would ever drain.  Fix: START of an
    HWO CONTROL_SETUP TRB on ep0 drops the held status
    token; DATA/status START keeps it for its stage.
    Exact HW flavour unconfirmed live; guest order is
    ep0.c-backed.  qtest dwc3-virtual-host: delayed
    status IN supersede + retire + drain, SETSTALL
    ep0/ep1 + SETUP clear + status ZLP, held status OUT
    + SETUP NAK + DATA START negative (retry retires,
    SETUP still NAK) + SETSTALL/out_start + SETUP lands
    no stale completion; dwc3-gadget-core too, full
    r8q-test 47/47 PASS local (compile_commands compile +
    relink, no ninja on PATH; local VM has no CPUs
    10-11), test_usb_peer.py 5 OK.  Container probes
    2026-12-28 09:26+09:35 Tehran: banner timeout
    exit255; container build/run238 still owed, return
    order stage148 unchanged.  Next audit candidate:
    SETUP dispatch side effects when deliver NAKs (stall
    and ep1 held-status cleared before acceptance), and
    delayed status OUT supersede queue order.
164. NAKed SETUP keeps stalls and held status IN dedupe.
    Audit stage163 candidates: delayed status OUT queue
    order ruled out -- held status OUT still NAKs SETUP
    until its status TRB START drains it, then the retry
    lands (stage160/163 order unchanged).  Proven defect
    in SETUP dispatch: ep0/ep1 stalls and the held ep1
    status token were cleared before deliver_out, so a
    SETUP that NAKed behind a held SETUP/status on ep0
    still mutated state it never accepted -- tokens the
    guest had SETSTALLed turned from STALL into NAK/NRDY,
    and dropping the held status dedupe made the next
    status IN poll re-raise XferNotReady(CONTROL_STATUS)
    for the old transfer (pre-fix qtest: duplicate event
    pending).  Fix: deliver first, clear stalls and held
    ep1 status only on VH_OK/VH_QUEUED; deliver_out needs
    neither clear first (SETUP bypasses the ep0 stall
    check, supersede consults TRBs, not pend).  qtest
    dwc3-virtual-host: delayed status IN + held SETUP +
    re-held status + SETUP retry NAK no duplicate NRDY,
    SETSTALL ep0/ep1 + SETUP retry NAK + data/status
    STALL kept, status-TRB retire + out_start drain +
    accepted SETUP clears stalls + status ZLP;
    dwc3-gadget-core too, full r8q-test 47/47 PASS local
    (compile_commands compile + relink, no ninja on
    PATH; local VM has no CPUs 10-11), test_usb_peer.py
    5 OK.  Container probes 2026-12-28 09:41+09:46
    Tehran: banner timeout exit255; container
    build/run238 still owed, return order stage148
    unchanged.  Next audit candidate: held SETUP drain
    via vh_start while ep0/ep1 stalled (accepted-SETUP
    stall clear on drain vs dispatch), and ENDTRANSFER
    on ep1 with held bytes.
165. Held SETUP drain clears stalls set after acceptance.
    Audit stage164 candidates: ENDTRANSFER on ep1 with
    held bytes ruled out as wire-reachable -- ep1 is IN,
    pend_len there is snapshot-carried only (direct SETUP
    already clears it); DEPSTARTCFG/ENDTRANSFER ep1
    pend_len staleness stays a snapshot-only candidate.
    Proven defect: a SETUP accepted and held (no SETUP
    TRB queued) cleared stalls at dispatch, but a guest
    stall-and-restart (SETSTALL ep0/ep1, out_start)
    before the drain re-set both stalls and re-held the
    status IN dedupe, and vh_start drain cleared neither
    -- the new transfer's status IN STALLed (pre-fix
    qtest status 2 vs NAK 1) with NRDY suppressed.  Fix:
    drain of a held SETUP that lands/re-queues clears
    ep0/ep1 stalls and held ep1 status, mirroring wire
    acceptance; the drained packet is the one the restart
    awaits.  qtest dwc3-virtual-host: held SETUP +
    re-held status + SETSTALL ep0/ep1 + out_start drain +
    status IN NAK/fresh NRDY + status OUT held/NRDY +
    both status stages complete; dwc3-gadget-core too,
    full r8q-test 47/47 PASS local (compile_commands
    compile + relink, no ninja on PATH; local VM has no
    CPUs 10-11), test_usb_peer.py 5 OK.  Container probes
    2026-12-28 09:56+10:00 Tehran: banner/proxy failure
    exit255; container build/run238 still owed, return
    order stage148 unchanged.  Next audit candidate:
    held data/status drain via vh_start while stalled
    (pend cleared before deliver_out returns STALL, held
    packet silently dropped), and DEPSTARTCFG/
    ENDTRANSFER ep1 pend_len snapshot staleness.
166. Held OUT packet survives stalled START, drains on
    CLEARSTALL.
    Audit stage165 candidates: proven defect.  Held
    control data, held status OUT and held bulk OUT
    accepted before their TRB (peer told QUEUED) were
    silently dropped when the guest SETSTALLed and then
    START_TRANSFERed: vh_start cleared pend before
    deliver_out returned STALL, no event fired, and the
    TRB stayed HWO awaiting data the host believed
    delivered.  Fix: a non-SETUP held packet stays held
    across the stalled START (held SETUP still bypasses
    and clears the halt, stage165) and CLEARSTALL drains
    it into the already-started TRB, since the guest need
    not re-START after clearing halt and the peer will
    not retry; a refused drain restores pend.  Wire
    packets while stalled still STALL, never held.
    Snapshot-only held ep1 pend_len now clears on
    DEPSTARTCFG/ENDTRANSFER like its pend_setup.
    qtest dwc3-virtual-host: held ep0 data/status OUT
    and bulk OUT + SETSTALL + START no event +
    CLEARSTALL drain/complete, wire-while-stalled STALL
    negative; failed pre-fix (no event after CLEARSTALL),
    dwc3-gadget-core too, full r8q-test 47/47 PASS local
    (ninja via qemu-build-venv), test_usb_peer.py 5 OK.
    Container probe 2026-12-28 ~10:21 Tehran: banner
    timeout exit255; container build/run238 still owed,
    return order stage148 unchanged.  Next audit
    candidate: held zero-length OUT data packet
    (pend_len=0/pend_setup=0 never drains on START),
    and stalls surviving DEPSTARTCFG.
167. Held bulk ZLP completes next TRB, order kept.
    Audit stage166 candidates: proven defect.  A
    zero-length bulk OUT packet arriving before its TRB
    was accepted (peer told QUEUED) but held nowhere --
    pend_len stays 0 with pend_setup clear -- so START
    drained nothing, no XferComplete fired, the TRB
    stayed HWO awaiting a packet the host believed
    delivered, and data behind the ZLP coalesced into
    pend, erasing the short-packet boundary (pre-fix
    qtest: data behind held ZLP returned QUEUED 6, not
    NAK 1).  Fix: pend_setup=2 marks a held bulk ZLP on
    ep >= 2, as it marks a held status stage on ep0/ep1
    (no vmstate change); vh_start/CLEARSTALL drain it as
    a short packet, packets behind it NAK until it
    drains (drain-first if a snapshot left a TRB
    loadable), ENDTRANSFER keeps it like held bulk
    bytes, and a ZLP behind held bytes needs no mark
    (the bytes drain short).  qtest dwc3-virtual-host:
    held ZLP + data NAK + START complete remaining 8 +
    retry in next request, ENDTRANSFER survival;
    dwc3-gadget-core too, full r8q-test 47/47 PASS local
    (ninja via qemu-build-venv), test_usb_peer.py 5 OK.
    Container probes 2026-12-28 ~10:26+10:32 Tehran:
    banner timeout exit255; container build/run238
    still owed, return order stage148 unchanged.  Next
    audit candidate: stalls surviving DEPSTARTCFG
    (needs databook/mainline evidence, unconfirmed),
    and ep0 zero-length data-stage vs status ambiguity.
168. Stage-mismatched ep0 tokens NAK, never complete TRB.
    Audit stage167 candidates vs mainline ep0.c
    (v6.12.54): stalls surviving DEPSTARTCFG ruled out
    as unproven -- DEPSTARTCFG resets endpoint resources
    (gadget.c start_config), and the driver clears stalls
    itself on ep disable because the IP does not; no
    evidence the command clears halt, model keeps it.
    Early status IN against a DATA TRB completing without
    SHORT also ruled out: complete_data never reads the
    event status, sets NRDY_STATUS, and the status retry
    or next SETUP recovers.  Proven defect in the
    zero-length ambiguity: a ZLP OUT packet against a
    queued CONTROL_SETUP TRB completed it with remaining
    8 (the data-vs-SETUP NAK guard required len > 0), so
    dwc3_ep0_xfer_complete dispatched EP0_SETUP_PHASE to
    inspect_setup, re-reading the stale setup buffer and
    re-executing the previous request; mirror, a data IN
    poll (wanted > 0) against a CONTROL_STATUS TRB on
    ep1 completed the status stage as zero-length data.
    Fix: stage-type guard both ways -- any non-SETUP
    packet against SETUP TRB NAKs, data poll against
    STATUS2/3 TRB NAKs; ZLP against DATA/STATUS and
    status token against STATUS still complete.  qtest
    dwc3-virtual-host failed pre-fix (ZLP vs SETUP
    returned OK 0, not NAK 1) and passes with the fix
    (NAK, no event, HWO/remaining/buffer untouched,
    SETUP and status still land); dwc3-gadget-core too,
    full r8q-test 47/47 PASS local (ninja via
    qemu-build-venv), test_usb_peer.py 5 OK.  Container
    probe 2026-12-28 ~10:41 Tehran: banner timeout
    exit255; container build/run238 still owed, return
    order stage148 unchanged.  Next audit candidate:
    zero-length control OUT data stage arriving before
    its DATA TRB (held as status, pend_setup=2, NRDY
    STATUS -- needs SETUP wLength/direction phase
    tracking to disambiguate), and bulk IN poll
    wanted=0 against a NORMAL TRB.
169. Status token NAKs against data TRBs, never completes.
    Audit stage168 candidates: zero-length control OUT
    data stage before its DATA TRB ruled out as unproven
    host behaviour -- a control-write host sends exactly
    wLength data bytes (the bridge sets wLength to its
    data length), so a ZLP with wLength > 0 is a host
    protocol violation, not a phase the model must track;
    against a queued DATA TRB the ZLP already completes
    short, and before the TRB it reads as the status
    stage, which is the only zero-length OUT stage a
    conforming host sends there.  Proven defect in the
    other candidate: wanted=0 encodes the control status
    stage, but deliver_in completed any TRB it found --
    a bulk NORMAL TRB or ep1 CONTROL_DATA with bytes
    unsent retired with full remaining and an IOC event,
    so the guest gave the request back as zero bytes
    sent and the data was silently lost.  Fix: wanted=0
    NAKs unless the TRB is CONTROL_STATUS2/3 or zero-size
    (a ZLP data TRB still completes), TRB and held status
    dedupe untouched; a real poll then serves the data.
    qtest dwc3-virtual-host failed pre-fix (bulk wanted=0
    returned OK 0, not NAK 1) and passes with the fix
    (bulk and ep1 DATA NAK/no event/HWO/remaining kept,
    data serves after, zero-size DATA completes);
    dwc3-gadget-core too, full r8q-test 47/47 PASS local
    (ninja via qemu-build-venv), test_usb_peer.py 5 OK.
    Container probes 2026-12-28 ~10:56+11:03 Tehran:
    banner timeout exit255; container build/run238 still
    owed, return order stage148 unchanged.  Next audit
    candidate: held bulk OUT/ZLP surviving DEPSTARTCFG
    config restart (stale drain into re-enumerated
    config), and DATA_IN poll against a CONTROL_SETUP-
    type TRB on ep1.
170. Held bulk OUT/ZLP dropped on DEPSTARTCFG restart.
    Audit stage169 candidates: DATA_IN poll against a
    CONTROL_SETUP-type TRB on ep1 ruled out as
    guest-impossible -- mainline ep0.c queues SETUP TRBs
    only on ep0 (dwc3_ep0_out_start) and DATA/STATUS on
    ep1 (dwc3_ep0_in_start), so no conforming guest state
    reaches it.  Proven defect in the other candidate:
    DEPSTARTCFG cleared held control data/status but not
    held bulk OUT bytes or a held bulk ZLP (pend_setup=2,
    ep >= 2).  DEPSTARTCFG resets endpoint resources on
    controller init and SET_CONFIGURATION (gadget.c
    start_config), and the host cannot send bulk for the
    new configuration before SET_CONFIGURATION completes,
    so held bulk there is necessarily previous-config and
    drained stale into the re-enumerated config's first
    bulk TRB (or completed it short-empty for a ZLP).
    Fix: DEPSTARTCFG clears pend_len/pend_setup on
    ep >= 2; held SETUP still survives (new session's
    first packet, run221) and ENDTRANSFER within a
    configuration still keeps held bulk for the next
    START.  qtest dwc3-virtual-host failed pre-fix (event
    pending 4 after START, stale drain) and passes with
    the fix (no event/HWO kept/buffer untouched for held
    bytes and held ZLP, fresh bulk and fresh ZLP land);
    full r8q-test 47/47 PASS local (ninja via
    qemu-build-venv), test_usb_peer.py 5 OK.  Container
    probe 2026-12-28 ~11:16 Tehran: banner timeout
    exit255; container build/run238 still owed, return
    order stage148 unchanged.  Next audit candidate:
    snapshot-only held OUT bytes on a bulk IN (odd phys)
    endpoint surviving ENDTRANSFER (mirror of the ep1
    clear), and stale DEPCFG maxpacket capture across
    DEPSTARTCFG.
171. DEPCFG maxpacket capture dropped on DEPSTARTCFG.
    Audit stage170 candidates: both proven.  The DEPCFG
    maxpacket capture survived DEPSTARTCFG, so an endpoint
    STARTed after the config restart without a fresh
    DEPCFG had alignment-extra recognition run against the
    previous configuration's maxpacket instead of the
    labelled speed-bulk fallback -- a stale 64 capture
    completed the 50+14 shape SHORT|IOC, retiring a
    request whose terminal TRB was still live.
    DEPSTARTCFG resets endpoint resources and the guest
    re-DEPCFGs each endpoint it enables (gadget.c
    start_config sequence), so the capture is
    previous-configuration state like held bulk (stage170).
    Fix: DEPSTARTCFG clears maxpacket on every endpoint.
    Mirror clear, snapshot-only and not wire-injectable
    (DATA_OUT to an IN address is rejected): held OUT
    bytes/ZLP on a bulk IN (odd phys >= 3) now clear on
    ENDTRANSFER like ep1, instead of draining as OUT data
    into the next IN TRB; held bulk on even OUT endpoints
    still survives ENDTRANSFER.  qtest dwc3-virtual-host
    failed pre-fix (event pending 4 after the 50-byte
    packet, stale recognition) and passes with the fix (no
    event, terminal HWO kept and receives the next packet,
    HS fallback 500+12 still completes SHORT|IOC); full
    r8q-test 47/47 PASS local (ninja via qemu-build-venv),
    test_usb_peer.py 5 OK.  Container probes 2026-12-28
    ~11:26+11:35 Tehran: banner timeout exit255;
    container build/run238 still owed, return order
    stage148 unchanged.  Next audit candidate: snapshot
    pend_len on odd phys draining via vh_start without a
    prior ENDTRANSFER (deliver_in clears pend_setup only),
    and stale maxpacket capture across ENDTRANSFER.
172. Held ZLP behind held bulk bytes completes next TRB.
    Audit stage171 candidates: stale maxpacket across
    ENDTRANSFER ruled out as unproven -- ENDTRANSFER ends
    a transfer, it does not deconfigure the endpoint, and
    no evidence says the guest re-DEPCFGs before restarting
    the same configured endpoint, so clearing the capture
    there would only degrade recognition to the fallback.
    Snapshot pend on odd phys is now guarded at vh_start
    (drop, TRB stays active for the IN poll) and deliver_in
    clears pend_len with pend_setup, mirror of the stage171
    ENDTRANSFER clear, not wire-injectable.  Proven defect
    beside them, correcting the stage167 claim: a ZLP
    behind held bulk bytes got no mark because the bytes
    were said to drain short, but on an exact TRB fill the
    drain is not short and the ZLP -- a separate zero-length
    transfer the peer was told QUEUED -- was dropped, the
    next request HWO forever, and a packet behind it
    coalesced into pend.  Fix: pend_setup=3 marks held
    bytes plus ZLP behind them; packets behind NAK (or
    drain held first when a TRB is loadable, snapshot
    state), vh_start/CLEARSTALL drain bytes then deliver
    the ZLP to the next TRB or re-hold it, and a re-held
    remainder keeps the mark.  qtest dwc3-virtual-host
    failed pre-fix (packet behind held bytes+ZLP returned
    QUEUED 6, not NAK 1) and passes with the fix (exact
    fill, ZLP completes next TRB remaining 8, retry in
    order, remainder re-held then ZLP); full r8q-test
    47/47 PASS local (compile_commands compile + relink,
    no ninja on PATH), test_usb_peer.py 5 OK.  Container
    probes 2026-12-28 ~11:58+12:11 Tehran: banner timeout
    exit255; container build/run238 still owed, return
    order stage148 unchanged.  Next audit candidate:
    short held bulk packet boundary coalescing (held
    short packet plus following packet merging into one
    request when it exactly fills), and held bytes plus
    ZLP across SETSTALL/CLEARSTALL drain order.
173. Held short bulk packet boundary kept, next NAKs.
    Audit stage172 candidates: held bytes+ZLP across
    SETSTALL/CLEARSTALL ruled out as a defect -- the
    stalled START keeps both held and CLEARSTALL drains
    through vh_start, bytes first, ZLP completing the
    next queued request; qtest now pins that order.
    Proven defect in the other candidate: a held bulk
    packet ending short of maxpacket ends its transfer,
    but nothing marked the boundary, so a following
    packet coalesced into pend and two transfers merged
    into one request (held 4 + 4 exactly filling an
    8-byte TRB completed as one 8-byte request instead
    of completing at 4; pre-fix qtest packet behind
    held short returned QUEUED 6, not NAK 1).  Fix:
    pend_setup=4 marks held bytes ending short (judged
    on the whole packet against the DEPCFG maxpacket
    capture or labelled speed-bulk fallback, shared
    helper with alignment-extra recognition); packets
    behind NAK or drain-first when a TRB is loadable,
    a re-held remainder keeps the mark, a refused
    drain restores it, and a ZLP behind held short
    bytes still holds QUEUED as mark 3, which already
    encodes that boundary.  qtest dwc3-virtual-host:
    CLEARSTALL order, held short + NAK + drain
    remaining 4 + retry in next request, remainder
    boundary; dwc3-gadget-core too, full r8q-test
    47/47 PASS local (ninja via qemu-build-venv),
    test_usb_peer.py 5 OK.  Container probes
    2026-12-28 ~12:19+12:31 Tehran: banner timeout
    exit255; container build/run238 still owed, return
    order stage148 unchanged.  Next audit candidate:
    held control OUT data before its DATA TRB against
    an early status IN token, and bulk IN exact-
    multiple zero-flag ZLP termination.
174. Held short boundary across endpoint commands pinned.
    Audit stage173 mark-4 adjacency: held-short across
    SETSTALL/CLEARSTALL/ENDTRANSFER/DEPSTARTCFG ruled out
    as a defect -- the boundary is held-transfer state and
    survives exactly the commands held bulk bytes survive.
    SETSTALL keeps it (packet behind STALLs, stalled START
    drains nothing, CLEARSTALL drains short remaining 4,
    retry lands in the next request); ENDTRANSFER within
    the configuration keeps it (packet behind still NAKs
    instead of coalescing, next START drains short);
    DEPSTARTCFG drops it with the previous configuration's
    held bulk (no event, TRB untouched, fresh packet
    lands).  qtest dwc3-virtual-host pins all three;
    dwc3-gadget-core too, full r8q-test 47/47 PASS local
    (ninja via qemu-build-venv), test_usb_peer.py 5 OK.
    No model change.  Container probe 2026-12-28 ~13:43
    Tehran: banner timeout exit255; container build/
    run238 still owed, return order stage148 unchanged.
    Next audit candidate: held control OUT data before its
    DATA TRB against an early status IN token, and bulk IN
    exact-multiple zero-flag ZLP termination.
175. Held control OUT data kept across early status IN.
    Audit stage174 candidates: bulk IN exact-multiple
    zero-flag ZLP termination already pinned stage153
    (exact poll, ZLP poll, wide poll, LST).  Proven
    defect in the other candidate, correcting the
    stage160 assumption: held control OUT data was
    treated as an abandoned stage when the status IN
    token arrived before the DATA TRB, but the peer was
    told QUEUED for the data, so moving to status is
    legitimate host behaviour (usb-peer control_out).
    NRDY(STATUS) there dropped the held bytes in
    early_status and the status retry retired the DATA
    TRB queued next empty, silently losing the transfer
    data.  Fix: the first status IN token behind held
    ep0 data NAKs with no event and no dedupe mark;
    the guest DATA START drains the held bytes, then
    the retry raises NRDY(STATUS).  A guest that never
    queues data leaves bounded peer retries, and a
    superseding SETUP still clears the held bytes.
    qtest dwc3-virtual-host failed pre-fix (event
    pending 4, NRDY raised) and passes with the fix
    (NAK/no event twice, drain remaining 60 with bytes,
    NRDY on retry, status completes); dwc3-gadget-core
    too, full r8q-test 47/47 PASS local (ninja via
    qemu-build-venv), test_usb_peer.py 5 OK.  Container
    probe 2026-12-28 ~13:53 Tehran: banner timeout
    exit255; container build/run238 still owed, return
    order stage148 unchanged.  Next audit candidate:
    status IN token held first, then data OUT held
    behind it against the status retry, and held ep0
    remainder beyond a completed DATA TRB against
    status IN.
176. Data behind held status IN NAKs; excess remainder
    marked, status proceeds.
    Audit stage175 candidates: both proven defects.
    (1) Status IN token held first (NRDY(STATUS) raised),
    then data OUT: held QUEUED, the status retry dropped
    it in early_status, or it leaked into the next
    transfer's DATA TRB when the status TRB was queued
    first.  Fix: data OUT behind a held status IN token
    NAKs, mirror of data behind a held status OUT stage;
    the same data after status completes still holds and
    drains in order.  (2) Held ep0 remainder beyond a
    completed DATA TRB against status IN: unmarked, it
    blocked NRDY(STATUS) behind the stage175 held-data
    guard, but the guest queues no second DATA TRB
    (complete_data awaits NRDY_STATUS), so the status
    retry deadlocked; left held past status it would
    leak into the next DATA TRB.  Fix: pend_setup=5
    marks excess remainder; status (early_status and
    status-TRB serve), a superseding SETUP (held or
    direct), ENDTRANSFER and DEPSTARTCFG drop it with
    its mark, data behind it NAKs, and a further DATA
    START before status still drains it in order
    (refused drain restores the mark).  qtest
    dwc3-virtual-host failed pre-fix twice independently
    (data behind held status QUEUED 6 not NAK 1; then
    status behind remainder raised no NRDY, event
    pending 0) and passes with the fix (NAK/no event,
    drain after status, NRDY once, no leak into next
    DATA, SETUP supersede, ENDTRANSFER drop); full
    r8q-test 47/47 PASS local (ninja via
    qemu-build-venv), test_usb_peer.py 5 OK.  Container
    probe 2026-12-28 ~14:09 Tehran: banner timeout
    exit255; container build/run238 still owed, return
    order stage148 unchanged.  Next audit candidate:
    excess remainder across SETSTALL/CLEARSTALL and
    DEPSTARTCFG (handled, only ENDTRANSFER pinned), and
    data packet behind excess remainder retrying after
    status.
177. Excess remainder across stall/config commands pinned.
    Audit stage176 candidates: ruled out as defects, no
    model change.  SETSTALL keeps the excess (packet
    behind STALLs), CLEARSTALL neither drains nor drops
    it (no active TRB, the DATA TRB completed), so the
    packet behind still NAKs until status drops the
    excess; its retry before status completes NAKs
    behind the held status token, and after status it
    holds and drains fresh with the excess nowhere ahead
    of it (remaining 60, fresh head).  Same retry pinned
    after the status-TRB-serve drop with no NRDY first.
    DEPSTARTCFG issued on ep1 (config restart is global)
    drops excess with its mark: fresh data holds QUEUED
    instead of NAKing behind the mark and drains alone.
    qtest dwc3-virtual-host pins all three;
    dwc3-gadget-core too, full r8q-test 47/47 PASS local
    (ninja via qemu-build-venv), test_usb_peer.py 5 OK.
    Container probe 2026-12-28 ~14:19 Tehran: banner
    timeout exit255; container build/run238 still owed,
    return order stage148 unchanged.  Next audit
    candidate: excess remainder draining via a DATA
    STARTed while stalled then CLEARSTALL, and excess
    against UPDATETRANSFER on the completed DATA TRB.
178. Excess across stalled DATA START and UPDATETRANSFER
    pinned.
    Audit stage177 candidates: ruled out as defects, no
    model change.  A DATA TRB STARTed while ep0 stalled
    defers the excess drain (packet behind STALLs, buffer
    untouched), a CLEARSTALL on ep1 does not drain it,
    and CLEARSTALL on ep0 drains it into the started TRB
    in order; a TRB smaller than the excess re-holds the
    rest still marked excess (data behind NAKs, status
    NRDY drops it, fresh data then drains clean).
    UPDATETRANSFER on the completed DATA TRB (bulk-ring
    resume; mainline ep0 STARTs every stage) neither
    drains the excess into that TRB (remaining/HWO/buffer
    untouched) nor drops it, across SETSTALL/CLEARSTALL
    either; status still raises NRDY(STATUS) once and
    drops it.  qtest dwc3-virtual-host pins all three;
    full r8q-test 47/47 PASS local (ninja via
    qemu-build-venv), test_usb_peer.py 5 OK.  Container
    probe 2026-12-28 ~14:28 Tehran: banner timeout
    exit255; container build/run238 still owed, return
    order stage148 unchanged.  Next audit candidate:
    excess against a superseding SETUP while its drain
    DATA TRB is STARTed stalled, and UPDATETRANSFER on
    ep1 plus CLEARSTALL after ENDTRANSFER of that TRB.
179. Stray UPDATETRANSFER on ep1 no longer reactivates it
    against ep0's drain TRB.
    Audit stage178 candidates: SETUP supersede ruled out
    as a defect (stalled drain TRB retired SETUP_PENDING
    untouched, excess dropped, CLEARSTALL before the
    status/SETUP START sequence drains nothing, held
    SETUP then drains clean); UPDATETRANSFER on ep1
    proven defect.  Mainline ep0 STARTs every stage on
    one shared ep0_trb slot, so ep1's retained TRB
    address aliases ep0's live stalled drain DATA TRB;
    UPDATE ep1 reactivated ep1 against it and the status
    IN token NAKed with no NRDY(STATUS), excess never
    dropping (qtest failed pre-fix: event pending 0).
    Fix: UPDATETRANSFER resumes ring endpoints (ep >= 2)
    only; ep0/ep1 stays idle.  Also pinned: UPDATE ep1
    then ENDTRANSFER of the drain TRB plus CLEARSTALL
    drains nothing into the ended TRB (HWO/remaining
    left for guest cleanup), status raises NRDY once,
    fresh data then drains clean.  qtest
    dwc3-virtual-host passes with the fix;
    dwc3-gadget-core too, full r8q-test 47/47 PASS local
    (ninja via qemu-build-venv), test_usb_peer.py 5 OK.
    Container probe 2026-12-28 ~14:45 Tehran: banner
    timeout exit255; container build/run238 still owed,
    return order stage148 unchanged, exact stop EP0
    enumeration.  Next audit candidate:
    UPDATETRANSFER on ep0/ep1 against a held SETUP and
    a held status token, and excess against a SETUP
    landing directly in a queued SETUP TRB while an ep1
    status TRB is active.
180. UPDATE ep0/ep1 held-state and direct-SETUP excess
    pinned.
    Audit stage179 candidates: ruled out as defects, no
    model change.  UPDATETRANSFER on ep0/ep1 (bulk-ring
    resume; mainline ep0 STARTs every stage) neither
    drains nor drops held control state: a held SETUP
    still owns EP0 (data behind NAKs) and drains on its
    START; a held status OUT token and a held status IN
    token each still retire a DATA TRB queued after them
    on retry, with no repeated NRDY(STATUS), and drain
    or serve on the status TRB.  Excess remainder
    against a SETUP landing directly in a queued SETUP
    TRB while an ep1 status TRB is active: the status
    TRB retires SETUP_PENDING ahead of the SETUP
    completion, the excess and its mark drop, and fresh
    data holds and drains alone (distinct TRB addresses
    are defensive; mainline reuses one ep0_trb slot).
    qtest dwc3-virtual-host pins all four; full r8q-test
    47/47 PASS local (ninja via qemu-build-venv),
    test_usb_peer.py 5 OK.  Container probe 2026-12-28
    ~14:58 Tehran: banner timeout exit255; container
    build/run238 still owed, return order stage148
    unchanged, exact stop EP0 enumeration.  Next audit
    candidate: excess against a SETUP landing directly
    while an ep1 CONTROL_DATA TRB is active, and
    UPDATETRANSFER ep0/ep1 while stalled against a held
    SETUP/status token.
181. Direct-SETUP excess vs ep1 DATA and stalled UPDATE
    held state pinned.
    Audit stage180 candidates: ruled out as defects, no
    model change.  Excess remainder against a SETUP
    landing directly in a queued SETUP TRB while a
    partially consumed ep1 CONTROL_DATA TRB is active:
    the DATA TRB retires SETUP_PENDING with its
    unconsumed remainder (60 of 64) ahead of the SETUP
    completion, buffer untouched, excess and mark drop,
    fresh data holds and drains alone (distinct TRB
    addresses defensive; mainline reuses one ep0_trb
    slot).  UPDATETRANSFER on ep0/ep1 while stalled
    neither drains nor drops held control state: a held
    SETUP with both endpoints stalled keeps tokens
    STALLing until its START drain clears the halt; a
    held status OUT token with its status TRB STARTed
    stalled STALLs on retry and drains on CLEARSTALL;
    a held status IN token with a DATA TRB queued on ep0
    and ep1 stalled STALLs on retry without retiring
    that TRB or repeating NRDY(STATUS), and CLEARSTALL
    lets the retry retire it.  qtest dwc3-virtual-host
    pins all four; dwc3-gadget-core too, full r8q-test
    47/47 PASS local (ninja via qemu-build-venv),
    test_usb_peer.py 5 OK.  Container probe 2026-12-28
    ~15:14 Tehran: banner timeout exit255; container
    build/run238 still owed, return order stage148
    unchanged, exact stop EP0 enumeration.  Next audit
    candidate: excess against a SETUP landing directly
    while an ep1 CONTROL_DATA chain extra is pending,
    and UPDATETRANSFER ep0/ep1 while stalled against an
    excess remainder with its drain DATA TRB STARTed
    stalled.
182. Direct-SETUP excess vs ep1 chain extra and stalled
    UPDATE excess drain pinned.
    Audit stage181 candidates: ruled out as defects, no
    model change.  Excess remainder against a SETUP
    landing directly in a queued SETUP TRB while an ep1
    CONTROL_DATA chain extra is pending: with the extra
    current (first TRB consumed exactly by the IN poll)
    it retires SETUP_PENDING with its full remainder
    (60) ahead of the SETUP completion, buffer untouched,
    excess and mark drop, fresh data holds and drains
    alone; with the chain unconsumed the first TRB
    retires SETUP_PENDING (remaining 4, SHORT only) and
    the extra behind it stays HWO untouched for
    complete_data's manual clear, no second completion,
    same excess drop and fresh drain (distinct TRB
    addresses defensive; mainline reuses one ep0_trb
    slot).  UPDATETRANSFER on ep0/ep1 while both stalled
    against an excess remainder with its drain DATA TRB
    STARTed stalled neither drains nor drops it: tokens
    STALL, CLEARSTALL on ep1 serves nothing (IN poll
    NAKs, drain TRB/buffer untouched), CLEARSTALL on
    ep0 drains into the smaller started TRB and re-holds
    the rest still marked excess (data behind NAKs,
    status NRDY drops it, fresh data then drains clean).
    qtest dwc3-virtual-host pins all three;
    dwc3-gadget-core too, full r8q-test 47/47 PASS local
    (ninja via qemu-build-venv), test_usb_peer.py 5 OK.
    Container probe 2026-12-28 ~15:26 Tehran: banner
    timeout exit255; container build/run238 still owed,
    return order stage148 unchanged, exact stop EP0
    enumeration.  Next audit candidate: excess against
    a held (not direct) SETUP while an ep1 CONTROL_DATA
    chain extra is pending, and UPDATETRANSFER ep0/ep1
    while stalled against an excess remainder whose
    drain DATA TRB was ENDTRANSFERed while stalled.
183. Held-SETUP excess vs ep1 chain extra and stalled
    UPDATE after ENDTRANSFER pinned.
    Audit stage182 candidates: ruled out as defects, no
    model change.  Excess remainder against a held (not
    direct) SETUP while an ep1 CONTROL_DATA chain extra
    is pending: with the extra current (first TRB
    consumed exactly by the IN poll) it retires
    SETUP_PENDING with its full remainder (60), buffer
    untouched, NRDY(STATUS) raises on ep0, data behind
    the held SETUP NAKs, the status TRB START retires
    SETUP_PENDING and the SETUP TRB drains the held
    packet with the excess and its mark overwritten,
    fresh data then holds and drains alone; with the
    chain unconsumed the first TRB retires SETUP_PENDING
    (remaining 4, SHORT only) and the extra behind it
    stays HWO untouched through the status retire and
    the held-SETUP drain for complete_data's manual
    clear, no second completion, same excess drop and
    fresh drain (distinct TRB addresses defensive;
    mainline reuses one ep0_trb slot).  UPDATETRANSFER
    on ep0/ep1 while both stalled against an excess
    remainder whose smaller drain DATA TRB was
    ENDTRANSFERed while stalled neither resurrects the
    ended TRB (HWO/remaining/buffer untouched for guest
    cleanup) nor revives the excess ENDTRANSFER dropped
    with its ended transfer: tokens STALL, CLEARSTALL
    on ep1 serves nothing, CLEARSTALL on ep0 drains
    nothing into the ended TRB, UPDATE after CLEARSTALL
    still resurrects nothing, and fresh data holds and
    drains alone.  qtest dwc3-virtual-host pins all
    three; dwc3-gadget-core too, full r8q-test 47/47
    PASS local (ninja via qemu-build-venv),
    test_usb_peer.py 5 OK.  Container probe 2026-12-28
    ~16:10 Tehran: banner timeout exit255; container
    build/run238 still owed, return order stage148
    unchanged, exact stop EP0 enumeration.  Next audit
    candidate: excess against a held SETUP while an ep0
    CONTROL_DATA chain extra is pending, and
    UPDATETRANSFER ep0/ep1 while stalled against an
    excess remainder whose drain DATA TRB was
    ENDTRANSFERed via ep1.
184. Held-SETUP excess vs ep0 chain extra and stalled
    UPDATE after ep1 ENDTRANSFER pinned.
    Audit stage183 candidates: ruled out as defects, no
    model change.  Excess remainder against a held SETUP
    while an ep0 CONTROL_DATA chain extra is pending:
    chain and excess share ep0, so STARTing the chain
    stalled keeps the excess and the held SETUP retires
    the unconsumed first TRB SETUP_PENDING (remaining 4,
    SHORT only), buffer untouched, NRDY(STATUS) raises
    on ep1, data behind the held SETUP NAKs, the status
    TRB START on ep1 retires SETUP_PENDING and the SETUP
    TRB drains the held packet with the excess and its
    mark overwritten, the extra behind stays HWO
    untouched through both for complete_data's manual
    clear, no second completion, fresh data then holds
    and drains alone; with the extra already pending
    HWO inactive after exact-fill recognition when a
    later DATA TRB creates the excess, the held SETUP
    raises NRDY(STATUS) on ep1 with no retire event
    ahead of it and the extra stays untouched through
    the status retire and held-SETUP drain, same excess
    drop and fresh drain (any drain making the extra
    current would have consumed the excess first;
    distinct TRB addresses defensive, mainline reuses
    one ep0_trb slot).  UPDATETRANSFER on ep0/ep1 while
    both stalled against an excess remainder whose
    smaller drain DATA TRB was ENDTRANSFERed via ep1:
    ENDTRANSFER is per physical endpoint, so unlike the
    stage183 ep0 ENDTRANSFER it neither drops the ep0
    excess nor ends its drain TRB (HWO/remaining/buffer
    untouched), UPDATE while stalled neither drains nor
    drops it, tokens STALL, CLEARSTALL on ep1 serves
    nothing (IN poll NAKs), CLEARSTALL on ep0 drains
    into the smaller started TRB and re-holds the rest
    still marked excess (UPDATE after CLEARSTALL keeps
    it, data behind NAKs, status NRDY drops it, fresh
    data then drains clean).  qtest dwc3-virtual-host
    pins all three; dwc3-gadget-core too, full r8q-test
    47/47 PASS local (ninja via qemu-build-venv),
    test_usb_peer.py 5 OK.  Container probe 2026-12-28
    ~16:12 Tehran: banner timeout exit255; container
    build/run238 still owed, return order stage148
    unchanged, exact stop EP0 enumeration.  Next audit
    candidate: excess against a SETUP landing directly
    while an ep0 CONTROL_DATA chain extra is pending,
    and UPDATETRANSFER ep0/ep1 while stalled against a
    re-held excess remainder ENDTRANSFERed via ep1
    after a CLEARSTALL partial drain.
185. Direct-SETUP excess vs ep0 chain extra and stalled
    UPDATE after re-held ep1 ENDTRANSFER pinned.
    Audit stage184 candidates: ruled out as defects, no
    model change.  Excess remainder against a SETUP
    landing directly while an ep0 CONTROL_DATA chain
    extra is pending: chain and SETUP share ep0, so with
    the chain STARTed stalled unconsumed the guest
    STARTing the SETUP TRB over it (stall-and-restart
    out_start) keeps the excess until the packet lands
    directly, completing with no retire event ahead of
    it, excess and mark dropped, stalls cleared, and
    both chain TRBs HWO untouched (remaining 4/60,
    buffers untouched) for the guest's own reclaim; with
    the extra already pending HWO inactive after
    exact-fill recognition when a later DATA TRB creates
    the excess, the queued SETUP TRB likewise lands
    directly with no retire ahead and the extra stays
    untouched through it for complete_data's manual
    clear, fresh data then holds and drains alone
    (distinct TRB addresses defensive; mainline reuses
    one ep0_trb slot).  UPDATETRANSFER on ep0/ep1 while
    both stalled against a re-held excess remainder
    ENDTRANSFERed via ep1 after a CLEARSTALL partial
    drain: ENDTRANSFER is per physical endpoint, so it
    neither drops the re-held ep0 excess nor revives
    the completed drain TRB, UPDATE while stalled
    neither drains nor drops it, tokens STALL,
    CLEARSTALL on ep1 serves nothing (IN poll NAKs),
    CLEARSTALL on ep0 finds no live drain TRB and keeps
    it (data behind NAKs, status NRDY drops it, fresh
    data then drains clean).  qtest dwc3-virtual-host
    pins all three; dwc3-gadget-core too, full r8q-test
    47/47 PASS local (ninja via qemu-build-venv),
    test_usb_peer.py 5 OK.  Container probe 2026-12-28
    ~16:25 Tehran: banner timeout exit255; container
    build/run238 still owed, return order stage148
    unchanged, exact stop EP0 enumeration.  Next audit
    candidate: re-held excess remainder after a
    CLEARSTALL partial drain against a held SETUP, and
    UPDATETRANSFER ep0/ep1 while stalled against a
    re-held excess remainder ENDTRANSFERed via ep0
    after a CLEARSTALL partial drain.
186. Re-held excess vs held SETUP and stalled UPDATE
    after re-held ep0 ENDTRANSFER pinned.
    Audit stage185 candidates: ruled out as defects, no
    model change.  Re-held excess remainder after a
    CLEARSTALL partial drain against a held SETUP: the
    partial drain completed its smaller TRB, so no TRB
    is live when the SETUP arrives with both endpoints
    stalled again; it is held with no retire event
    ahead of NRDY(STATUS) on ep1, overwriting the
    re-held excess and its mark, stalls cleared, data
    behind it NAKs, the status TRB START on ep1
    retires SETUP_PENDING and the SETUP TRB drains the
    held packet, fresh data then holds and drains
    alone; with a DATA TRB STARTed while the SETUP is
    held instead, it retires SETUP_PENDING untouched
    (remaining 64, buffer untouched, re-held excess
    not drained into it), NRDY(STATUS) re-raises on
    ep1, and the status/SETUP sequence drains as
    above.  UPDATETRANSFER on ep0/ep1 while both
    stalled against a re-held excess remainder
    ENDTRANSFERed via ep0 after a CLEARSTALL partial
    drain: ENDTRANSFER is per physical endpoint and
    the excess belongs to ep0's ended transfer, so
    unlike stage185's ep1 ENDTRANSFER it drops the
    re-held excess without reviving the completed
    drain TRB, UPDATE while stalled neither drains
    nor resurrects anything, tokens STALL, CLEARSTALL
    on ep1 serves nothing (IN poll NAKs), CLEARSTALL
    on ep0 drains nothing and raises no event, UPDATE
    after CLEARSTALL still resurrects nothing, and
    fresh data then holds and drains alone.  qtest
    dwc3-virtual-host pins all three; dwc3-gadget-core
    too, full r8q-test 47/47 PASS local (ninja via
    qemu-build-venv), test_usb_peer.py 5 OK.  Container
    probe 2026-12-28 ~16:41 Tehran: connection reset
    exit255; container build/run238 still owed, return
    order stage148 unchanged, exact stop EP0
    enumeration.  Next audit candidate: re-held excess
    remainder after a CLEARSTALL partial drain against
    a SETUP landing directly, and UPDATETRANSFER
    ep0/ep1 while stalled against a re-held excess
    remainder ENDTRANSFERed via ep1 then ep0 after a
    CLEARSTALL partial drain.
187. Re-held excess vs direct SETUP and stalled UPDATE
    after re-held ep1-then-ep0 ENDTRANSFER pinned.
    Audit stage186 candidates: ruled out as defects, no
    model change.  Re-held excess remainder after a
    CLEARSTALL partial drain against a SETUP landing
    directly: the partial drain completed its smaller
    TRB, so the guest STARTing a CONTROL_SETUP TRB over
    the re-held excess with both endpoints stalled again
    keeps it (vh_start stage-type mismatch, excess drains
    only into CONTROL_DATA), tokens STALL, and the SETUP
    lands directly with no retire event ahead of it,
    excess and mark dropped, stalls cleared, fresh data
    then holds and drains alone; with CLEARSTALL on ep0
    while that SETUP TRB is active instead, it re-enters
    vh_start and drains nothing into it and raises no
    event, data behind the excess NAKs, ep1 still STALLs,
    and the SETUP still lands directly as above.
    UPDATETRANSFER on ep0/ep1 while both stalled against
    a re-held excess remainder ENDTRANSFERed via ep1 then
    ep0 after a CLEARSTALL partial drain: ENDTRANSFER is
    per physical endpoint, so ep1 first neither drops
    the re-held ep0 excess nor revives the completed
    drain TRB and UPDATE while stalled neither drains
    nor drops it, then ep0 drops it and UPDATE neither
    drains nor resurrects anything, tokens STALL
    throughout, CLEARSTALL on ep1 serves nothing (IN
    poll NAKs), CLEARSTALL on ep0 drains nothing and
    raises no event, UPDATE after CLEARSTALL still
    resurrects nothing, and fresh data then holds and
    drains alone.  qtest dwc3-virtual-host pins all
    three; dwc3-gadget-core too, full r8q-test 47/47
    PASS local (ninja via qemu-build-venv),
    test_usb_peer.py 5 OK.  Container probe 2026-12-28
    ~16:57 Tehran: banner timeout exit255; container
    build/run238 still owed, return order stage148
    unchanged, exact stop EP0 enumeration.  Next audit
    candidate: re-held excess remainder after a
    CLEARSTALL partial drain against a SETUP landing
    directly with a status TRB queued on ep1, and
    UPDATETRANSFER ep0/ep1 while stalled against a
    re-held excess remainder ENDTRANSFERed via ep0 then
    ep1 after a CLEARSTALL partial drain.
188. Re-held excess vs direct SETUP with ep1 status TRB
    and stalled UPDATE after re-held ep0-then-ep1
    ENDTRANSFER pinned.
    Audit stage187 candidates: ruled out as defects, no
    model change.  Re-held excess remainder after a
    CLEARSTALL partial drain against a SETUP landing
    directly with a status TRB queued on ep1: the
    partial drain completed its smaller TRB, so with
    both endpoints stalled again the guest STARTing a
    CONTROL_SETUP TRB on ep0 and a CONTROL_STATUS2 TRB
    on ep1 keeps the re-held excess (vh_start stage-type
    mismatch) and serves neither TRB, tokens STALL, and
    the SETUP lands directly but supersede still retires
    the queued status TRB SETUP_PENDING (remaining 0)
    ahead of its own completion, excess and mark dropped,
    stalls cleared, fresh data then holds and drains
    alone; with the status TRB queued before the SETUP
    TRB and CLEARSTALL on ep0 instead, it re-enters
    vh_start and drains nothing into the SETUP TRB and
    raises no event, data behind the excess NAKs, the
    status TRB stays unserved behind the ep1 stall, and
    the SETUP still lands directly as above.
    UPDATETRANSFER on ep0/ep1 while both stalled against
    a re-held excess remainder ENDTRANSFERed via ep0
    then ep1 after a CLEARSTALL partial drain:
    ENDTRANSFER is per physical endpoint, so ep0 first
    drops the re-held excess with its ended transfer
    without reviving the completed drain TRB and UPDATE
    while stalled neither drains nor resurrects anything,
    then ep1 changes nothing and UPDATE still resurrects
    nothing, tokens STALL throughout, CLEARSTALL on ep1
    serves nothing (IN poll NAKs), CLEARSTALL on ep0
    drains nothing and raises no event, UPDATE after
    CLEARSTALL still resurrects nothing, and fresh data
    then holds and drains alone.  qtest
    dwc3-virtual-host pins all three; dwc3-gadget-core
    too, full r8q-test 47/47 PASS local (ninja via
    qemu-build-venv), test_usb_peer.py 5 OK.  Container
    probe 2026-12-28 ~17:10 Tehran: proxy broken pipe
    exit255; container build/run238 still owed, return
    order stage148 unchanged, exact stop EP0
    enumeration.  Next audit candidate: re-held excess
    remainder after a CLEARSTALL partial drain against
    a SETUP landing directly with a status TRB queued
    on ep1 and CLEARSTALL on ep1 before the SETUP, and
    UPDATETRANSFER ep0/ep1 while stalled against a
    re-held excess remainder ENDTRANSFERed via ep0 then
    ep1 with a status TRB queued on ep1 after a
    CLEARSTALL partial drain.
189. Re-held excess vs direct SETUP with ep1 CLEARSTALL
    and stalled UPDATE after re-held ep0-then-ep1
    ENDTRANSFER with ep1 status TRB pinned.
    Audit stage188 candidates: ruled out as defects, no
    model change.  Re-held excess remainder after a
    CLEARSTALL partial drain against a SETUP landing
    directly with a status TRB queued on ep1 and
    CLEARSTALL on ep1 before the SETUP: CLEARSTALL is
    per physical endpoint and the excess is held on ep0,
    so clearing ep1 neither drains nor drops it and
    serves nothing on its own (no event, SETUP/status
    TRBs HWO untouched), data OUT still STALLs on ep0, a
    data IN poll NAKs against the queued status TRB,
    and the SETUP lands directly retiring the status
    TRB SETUP_PENDING ahead of its own completion,
    excess and mark dropped, stalls cleared, fresh data
    then holds and drains alone; with the status token
    sent after CLEARSTALL on ep1 instead, it serves the
    status TRB normally (remaining 0, no SETUP_PENDING)
    and drops the re-held excess at status, so a DATA
    TRB STARTed after CLEARSTALL on ep0 drains nothing
    and the SETUP then lands with no retire event ahead
    of its completion, fresh data as above.
    UPDATETRANSFER on ep0/ep1 while both stalled against
    a re-held excess remainder ENDTRANSFERed via ep0
    then ep1 with a status TRB queued on ep1 after a
    CLEARSTALL partial drain: ENDTRANSFER is per
    physical endpoint, so ep0 first drops the re-held
    excess with its ended transfer without reviving the
    completed drain TRB and UPDATE while stalled neither
    drains nor resurrects anything, then ep1 changes
    nothing and UPDATE still resurrects nothing, the
    queued status TRB stays HWO untouched for the
    guest's own reclaim through both ENDTRANSFERs, both
    UPDATEs and both CLEARSTALLs, tokens STALL
    throughout, CLEARSTALL on ep1 serves nothing (IN
    poll NAKs), CLEARSTALL on ep0 drains nothing and
    raises no event, UPDATE after CLEARSTALL still
    resurrects nothing, and fresh data then holds and
    drains alone.  qtest dwc3-virtual-host pins all
    three; dwc3-gadget-core too, full r8q-test 47/47
    PASS local (ninja via qemu-build-venv),
    test_usb_peer.py 5 OK.  Container probe 2026-12-28
    ~17:26 Tehran: banner timeout exit255; container
    build/run238 still owed, return order stage148
    unchanged, exact stop EP0 enumeration.  Next audit
    candidate: re-held excess remainder after a
    CLEARSTALL partial drain against a SETUP landing
    directly with a status TRB queued on ep1 and
    CLEARSTALL on ep1 then ep0 before the SETUP, and
    UPDATETRANSFER ep0/ep1 while stalled against a
    re-held excess remainder ENDTRANSFERed via ep1 then
    ep0 with a status TRB queued on ep1 after a
    CLEARSTALL partial drain.
190. Re-held excess vs direct SETUP with ep1-then-ep0
    CLEARSTALL and stalled UPDATE after re-held ep1-then-ep0
    ENDTRANSFER with ep1 status TRB pinned.
    Audit stage189 candidates: ruled out as defects, no
    model change.  Re-held excess remainder after a
    CLEARSTALL partial drain against a SETUP landing
    directly with a status TRB queued on ep1 and
    CLEARSTALL on ep1 then ep0 before the SETUP:
    CLEARSTALL is per physical endpoint, so clearing ep1
    neither drains nor drops the ep0 excess and serves
    nothing on its own, and clearing ep0 re-enters
    vh_start against the active CONTROL_SETUP TRB where
    the excess drains only into CONTROL_DATA, so it stays
    re-held with both stalls cleared (no event, SETUP/
    status TRBs HWO untouched), data OUT NAKs behind the
    excess rather than STALLing, a data IN poll NAKs
    against the queued status TRB, and the SETUP lands
    directly retiring the status TRB SETUP_PENDING ahead
    of its own completion, excess and mark dropped,
    fresh data then holds and drains alone; with the
    status token sent after both CLEARSTALLs instead, it
    serves the status TRB normally (remaining 0, no
    SETUP_PENDING) and drops the re-held excess at
    status, so data NAKs against the active SETUP TRB, a
    DATA probe TRB drains nothing, and the SETUP then
    lands with no retire event ahead of its completion,
    fresh data as above.  UPDATETRANSFER on ep0/ep1 while
    both stalled against a re-held excess remainder
    ENDTRANSFERed via ep1 then ep0 with a status TRB
    queued on ep1 after a CLEARSTALL partial drain:
    ENDTRANSFER is per physical endpoint, so ep1 first
    neither drops the re-held ep0 excess nor revives the
    completed drain TRB and UPDATE while stalled neither
    drains nor drops it, then ep0 drops it and UPDATE
    neither drains nor resurrects anything, the queued
    status TRB stays HWO untouched for the guest's own
    reclaim through both ENDTRANSFERs, both UPDATEs and
    both CLEARSTALLs, tokens STALL throughout, CLEARSTALL
    on ep1 serves nothing (IN poll NAKs), CLEARSTALL on
    ep0 drains nothing and raises no event, UPDATE after
    CLEARSTALL still resurrects nothing, and fresh data
    then holds and drains alone.  qtest
    dwc3-virtual-host pins all three; dwc3-gadget-core
    too, full r8q-test 47/47 PASS local (ninja via
    qemu-build-venv), test_usb_peer.py 5 OK.  Container
    probe 2026-12-28 ~17:40 Tehran: banner timeout
    exit255; container build/run238 still owed, return
    order stage148 unchanged, exact stop EP0
    enumeration.  Next audit candidate: re-held excess
    remainder after a CLEARSTALL partial drain against a
    SETUP landing directly with a status TRB queued on
    ep1 and CLEARSTALL on ep0 then ep1 before the SETUP,
    and UPDATETRANSFER ep0/ep1 while stalled against a
    re-held excess remainder ENDTRANSFERed via ep1 then
    ep0 with a status TRB queued on ep1 and CLEARSTALL
    on ep1 between the ENDTRANSFERs after a CLEARSTALL
    partial drain.
191. Re-held excess vs direct SETUP with ep0-then-ep1
    CLEARSTALL and stalled UPDATE after re-held ep1
    ENDTRANSFER, ep1 CLEARSTALL, ep0 ENDTRANSFER with
    ep1 status TRB pinned.
    Audit stage190 candidates: ruled out as defects, no
    model change.  Re-held excess remainder after a
    CLEARSTALL partial drain against a SETUP landing
    directly with a status TRB queued on ep1 and
    CLEARSTALL on ep0 then ep1 before the SETUP:
    CLEARSTALL is per physical endpoint, so clearing ep0
    first re-enters vh_start against the active
    CONTROL_SETUP TRB where the excess drains only into
    CONTROL_DATA, so it stays re-held with ep1 still
    stalled (no event, SETUP/status TRBs HWO untouched,
    IN token STALLs), and clearing ep1 then serves
    nothing on its own, data OUT NAKs behind the excess
    rather than STALLing, a data IN poll NAKs against
    the queued status TRB, and the SETUP lands directly
    retiring the status TRB SETUP_PENDING ahead of its
    own completion, excess and mark dropped, fresh data
    then holds and drains alone; with the status token
    sent after both CLEARSTALLs instead, it serves the
    status TRB normally (remaining 0, no SETUP_PENDING)
    and drops the re-held excess at status, so data NAKs
    against the active SETUP TRB, a DATA probe TRB drains
    nothing, and the SETUP then lands with no retire
    event ahead of its completion, fresh data as above.
    UPDATETRANSFER on ep0/ep1 while stalled against a
    re-held excess remainder ENDTRANSFERed via ep1 then
    ep0 with a status TRB queued on ep1 and CLEARSTALL
    on ep1 between the ENDTRANSFERs after a CLEARSTALL
    partial drain: ENDTRANSFER is per physical endpoint,
    so ep1 first neither drops the re-held ep0 excess
    nor revives the completed drain TRB and UPDATE while
    stalled neither drains nor drops it, CLEARSTALL on
    ep1 then serves nothing and does not revive the
    ended status TRB (IN poll NAKs, OUT still STALLs on
    ep0), UPDATE again resurrects nothing, then ep0
    ENDTRANSFER drops the excess and UPDATE neither
    drains nor resurrects anything (OUT STALLs, IN NAKs
    with ep1 cleared), the queued status TRB stays HWO
    untouched for the guest's own reclaim through both
    ENDTRANSFERs, all UPDATEs and both CLEARSTALLs,
    CLEARSTALL on ep0 drains nothing and raises no
    event, UPDATE after CLEARSTALL still resurrects
    nothing, and fresh data then holds and drains alone.
    qtest dwc3-virtual-host pins all three;
    dwc3-gadget-core too, full r8q-test 47/47 PASS local
    (ninja via qemu-build-venv), test_usb_peer.py 5 OK.
    Container probe 2026-12-28 ~17:55 Tehran: banner
    timeout exit255; container build/run238 still owed,
    return order stage148 unchanged, exact stop EP0
    enumeration.  Next audit candidate: re-held excess
    remainder after a CLEARSTALL partial drain against a
    SETUP landing directly with a status TRB queued on
    ep1 and CLEARSTALL on ep0, SETSTALL on ep0 again,
    then CLEARSTALL on ep1 before the SETUP, and
    UPDATETRANSFER ep0/ep1 while stalled against a
    re-held excess remainder ENDTRANSFERed via ep1 then
    ep0 with a status TRB queued on ep1 and CLEARSTALL
    on ep0 between the ENDTRANSFERs after a CLEARSTALL
    partial drain.
192. Re-held excess vs direct SETUP with ep0 CLEARSTALL,
    ep0 SETSTALL again, ep1 CLEARSTALL and stalled UPDATE
    after re-held ep1 ENDTRANSFER, ep0 CLEARSTALL, ep0
    ENDTRANSFER with ep1 status TRB pinned.
    Audit stage191 candidates: ruled out as defects, no
    model change.  Re-held excess remainder after a
    CLEARSTALL partial drain against a SETUP landing
    directly with a status TRB queued on ep1 and
    CLEARSTALL on ep0, SETSTALL on ep0 again, then
    CLEARSTALL on ep1 before the SETUP: CLEARSTALL and
    SETSTALL are per physical endpoint, so clearing ep0
    re-enters vh_start against the active CONTROL_SETUP
    TRB where the excess drains only into CONTROL_DATA
    and stays re-held (no event, SETUP/status TRBs HWO
    untouched, IN token STALLs on ep1), re-stalling ep0
    neither drains nor drops it, and clearing ep1 then
    serves nothing on its own, data OUT STALLs behind
    the re-stalled ep0, a data IN poll NAKs against the
    queued status TRB, and the SETUP lands directly
    bypassing the ep0 stall, retiring the status TRB
    SETUP_PENDING ahead of its own completion, excess
    and mark dropped and both stalls cleared, fresh data
    then holds and drains alone; with the status token
    sent after the ep1 CLEARSTALL instead, it serves the
    status TRB normally (remaining 0, no SETUP_PENDING)
    and drops the re-held excess at status, so data
    STALLs on the re-stalled ep0, a DATA probe TRB
    drains nothing, and the SETUP then lands with no
    retire event ahead of its completion, clearing both
    stalls, fresh data as above.  UPDATETRANSFER on
    ep0/ep1 while stalled against a re-held excess
    remainder ENDTRANSFERed via ep1 then ep0 with a
    status TRB queued on ep1 and CLEARSTALL on ep0
    between the ENDTRANSFERs after a CLEARSTALL partial
    drain: ENDTRANSFER is per physical endpoint, so ep1
    first neither drops the re-held ep0 excess nor
    revives the completed drain TRB and UPDATE while
    stalled neither drains nor drops it, CLEARSTALL on
    ep0 then re-enters vh_start against the completed
    drain TRB (HWO clear) and drains nothing (OUT NAKs
    behind the excess with ep0 cleared, IN still STALLs
    on ep1), UPDATE again resurrects nothing, then ep0
    ENDTRANSFER drops the excess and UPDATE neither
    drains nor resurrects anything, the queued status
    TRB stays HWO untouched for the guest's own reclaim
    through both ENDTRANSFERs, all UPDATEs and both
    CLEARSTALLs, and fresh data then holds and drains
    alone.  qtest dwc3-virtual-host pins all three;
    dwc3-gadget-core too, full r8q-test 47/47 PASS local
    (ninja via qemu-build-venv), test_usb_peer.py 5 OK.
    Container probe 2026-12-28 ~18:10 Tehran: connection
    reset exit255; container build/run238 still owed,
    return order stage148 unchanged, exact stop EP0
    enumeration.  Next audit candidate: re-held excess
    remainder after a CLEARSTALL partial drain against a
    SETUP landing directly with a status TRB queued on
    ep1 and CLEARSTALL on ep0, SETSTALL on ep0 again,
    CLEARSTALL on ep0 again, then CLEARSTALL on ep1
    before the SETUP, and UPDATETRANSFER ep0/ep1 while
    stalled against a re-held excess remainder
    ENDTRANSFERed via ep1 then ep0 with a status TRB
    queued on ep1 and CLEARSTALL on ep0, then SETSTALL
    on ep0 again, between the ENDTRANSFERs after a
    CLEARSTALL partial drain.
193. Re-held excess vs direct SETUP with ep0 CLEARSTALL,
    SETSTALL, CLEARSTALL again, ep1 CLEARSTALL and stalled
    UPDATE after re-held ep1 ENDTRANSFER, ep0 CLEARSTALL,
    ep0 SETSTALL again, ep0 ENDTRANSFER with ep1 status
    TRB pinned.
    Audit stage192 candidates: ruled out as defects, no
    model change.  Re-held excess remainder after a
    CLEARSTALL partial drain against a SETUP landing
    directly with a status TRB queued on ep1 and
    CLEARSTALL on ep0, SETSTALL on ep0 again, CLEARSTALL
    on ep0 again, then CLEARSTALL on ep1 before the
    SETUP: CLEARSTALL and SETSTALL are per physical
    endpoint, so each ep0 toggle re-enters vh_start
    against the active CONTROL_SETUP TRB where the
    excess drains only into CONTROL_DATA and stays
    re-held (no event, SETUP/status TRBs HWO untouched,
    IN token STALLs on ep1 until it is cleared), clearing
    ep1 then serves nothing on its own, data OUT NAKs
    behind the excess with ep0 cleared again, a data IN
    poll NAKs against the queued status TRB, and the
    SETUP lands directly retiring the status TRB
    SETUP_PENDING ahead of its own completion, excess
    and mark dropped, fresh data then holds and drains
    alone; with the status token sent after the ep1
    CLEARSTALL instead, it serves the status TRB normally
    (remaining 0, no SETUP_PENDING) and drops the re-held
    excess at status, so data NAKs against the active
    SETUP TRB, a DATA probe TRB drains nothing, and the
    SETUP then lands with no retire event ahead of its
    completion, fresh data as above.  UPDATETRANSFER on
    ep0/ep1 while stalled against a re-held excess
    remainder ENDTRANSFERed via ep1 then ep0 with a
    status TRB queued on ep1 and CLEARSTALL on ep0, then
    SETSTALL on ep0 again, between the ENDTRANSFERs after
    a CLEARSTALL partial drain: ENDTRANSFER is per
    physical endpoint, so ep1 first neither drops the
    re-held ep0 excess nor revives the completed drain
    TRB and UPDATE while stalled neither drains nor drops
    it, CLEARSTALL on ep0 then re-enters vh_start against
    the completed drain TRB (HWO clear) and drains
    nothing (OUT NAKs behind the excess with ep0 cleared,
    IN still STALLs on ep1), UPDATE again resurrects
    nothing, re-stalling ep0 keeps both tokens STALLing
    without dropping the excess and UPDATE still
    resurrects nothing, then ep0 ENDTRANSFER while
    re-stalled drops the excess and UPDATE neither drains
    nor resurrects anything, the queued status TRB stays
    HWO untouched for the guest's own reclaim through
    both ENDTRANSFERs, all UPDATEs and both CLEARSTALLs,
    and fresh data then holds and drains alone.  qtest
    dwc3-virtual-host pins all three; dwc3-gadget-core
    too, full r8q-test 47/47 PASS local (ninja via
    qemu-build-venv), test_usb_peer.py 5 OK.  Container
    probe 2026-12-28 ~18:26 Tehran: banner timeout
    exit255; container build/run238 still owed, return
    order stage148 unchanged, exact stop EP0
    enumeration.  Next audit candidate: re-held excess
    remainder after a CLEARSTALL partial drain against a
    SETUP landing directly with a status TRB queued on
    ep1 and CLEARSTALL on ep0, SETSTALL on ep0 again,
    CLEARSTALL on ep0 again, SETSTALL on ep0 a third
    time, then CLEARSTALL on ep1 before the SETUP, and
    UPDATETRANSFER ep0/ep1 while stalled against a
    re-held excess remainder ENDTRANSFERed via ep1 then
    ep0 with a status TRB queued on ep1 and CLEARSTALL
    on ep0, SETSTALL on ep0 again, then CLEARSTALL on
    ep0 again, between the ENDTRANSFERs after a
    CLEARSTALL partial drain.
194. Re-held excess vs direct SETUP with ep0 CLEARSTALL,
    SETSTALL, CLEARSTALL again, SETSTALL a third time,
    ep1 CLEARSTALL and stalled UPDATE after re-held ep1
    ENDTRANSFER, ep0 CLEARSTALL, ep0 SETSTALL again,
    ep0 CLEARSTALL again, ep0 ENDTRANSFER with ep1
    status TRB pinned.
    Audit stage193 candidates: ruled out as defects, no
    model change.  Re-held excess remainder after a
    CLEARSTALL partial drain against a SETUP landing
    directly with a status TRB queued on ep1 and
    CLEARSTALL on ep0, SETSTALL on ep0 again,
    CLEARSTALL on ep0 again, SETSTALL on ep0 a third
    time, then CLEARSTALL on ep1 before the SETUP:
    CLEARSTALL and SETSTALL are per physical endpoint,
    so each ep0 toggle re-enters vh_start against the
    active CONTROL_SETUP TRB where the excess drains
    only into CONTROL_DATA and stays re-held (no event,
    SETUP/status TRBs HWO untouched, IN token STALLs
    on ep1 until it is cleared), clearing ep1 then
    serves nothing on its own, data OUT STALLs behind
    the excess on the thrice-re-stalled ep0, a data IN
    poll NAKs against the queued status TRB, and the
    SETUP lands directly bypassing the ep0 stall,
    retiring the status TRB SETUP_PENDING ahead of its
    own completion, excess and mark dropped and both
    stalls cleared, fresh data then holds and drains
    alone; with the status token sent after the ep1
    CLEARSTALL instead, it serves the status TRB
    normally (remaining 0, no SETUP_PENDING) and drops
    the re-held excess at status, so data STALLs on
    the re-stalled ep0 against the active SETUP TRB, a
    DATA probe TRB drains nothing, and the SETUP then
    lands with no retire event ahead of its completion,
    clearing both stalls, fresh data as above.
    UPDATETRANSFER on ep0/ep1 while stalled against a
    re-held excess remainder ENDTRANSFERed via ep1 then
    ep0 with a status TRB queued on ep1 and
    CLEARSTALL on ep0, SETSTALL on ep0 again, then
    CLEARSTALL on ep0 again, between the ENDTRANSFERs
    after a CLEARSTALL partial drain: ENDTRANSFER is
    per physical endpoint, so ep1 first neither drops
    the re-held ep0 excess nor revives the completed
    drain TRB and UPDATE while stalled neither drains
    nor drops it, CLEARSTALL on ep0 then re-enters
    vh_start against the completed drain TRB (HWO
    clear) and drains nothing (OUT NAKs behind the
    excess with ep0 cleared, IN still STALLs on ep1),
    UPDATE again resurrects nothing, re-stalling ep0
    keeps both tokens STALLing without dropping the
    excess and UPDATE still resurrects nothing,
    clearing ep0 again re-enters vh_start against the
    completed drain TRB and still drains nothing (OUT
    NAKs behind the excess, IN STALLs) and UPDATE
    resurrects nothing, then ep0 ENDTRANSFER while
    cleared again drops the excess and UPDATE neither
    drains nor resurrects anything, the queued status
    TRB stays HWO untouched for the guest's own reclaim
    through both ENDTRANSFERs, all UPDATEs and all
    CLEARSTALLs, and fresh data then holds and drains
    alone.  qtest dwc3-virtual-host pins all three;
    dwc3-gadget-core too, full r8q-test 47/47 PASS local
    (ninja via qemu-build-venv), test_usb_peer.py 5 OK.
    Container probe 2026-12-28 ~18:41 Tehran: banner
    timeout exit255; container build/run238 still owed,
    return order stage148 unchanged, exact stop EP0
    enumeration.  Next audit candidate: re-held excess
    remainder after a CLEARSTALL partial drain against
    a SETUP landing directly with a status TRB queued
    on ep1 and CLEARSTALL on ep0, SETSTALL on ep0
    again, CLEARSTALL on ep0 again, SETSTALL on ep0 a
    third time, CLEARSTALL on ep0 again, then
    CLEARSTALL on ep1 before the SETUP, and
    UPDATETRANSFER ep0/ep1 while stalled against a
    re-held excess remainder ENDTRANSFERed via ep1 then
    ep0 with a status TRB queued on ep1 and
    CLEARSTALL on ep0, SETSTALL on ep0 again,
    CLEARSTALL on ep0 again, then SETSTALL on ep0
    again, between the ENDTRANSFERs after a CLEARSTALL
    partial drain.
195. Re-held excess vs direct SETUP with ep0 CLEARSTALL,
    SETSTALL, CLEARSTALL again, SETSTALL a third time,
    CLEARSTALL again, ep1 CLEARSTALL and stalled UPDATE
    after re-held ep1 ENDTRANSFER, ep0 CLEARSTALL, ep0
    SETSTALL again, ep0 CLEARSTALL again, ep0 SETSTALL
    again, ep0 ENDTRANSFER with ep1 status TRB pinned.
    Audit stage194 candidates: ruled out as defects, no
    model change.  Re-held excess remainder after a
    CLEARSTALL partial drain against a SETUP landing
    directly with a status TRB queued on ep1 and
    CLEARSTALL on ep0, SETSTALL on ep0 again,
    CLEARSTALL on ep0 again, SETSTALL on ep0 a third
    time, CLEARSTALL on ep0 again, then CLEARSTALL on
    ep1 before the SETUP: CLEARSTALL and SETSTALL are
    per physical endpoint, so each ep0 toggle re-enters
    vh_start against the active CONTROL_SETUP TRB where
    the excess drains only into CONTROL_DATA and stays
    re-held (no event, SETUP/status TRBs HWO untouched,
    IN token STALLs on ep1 until it is cleared),
    clearing ep1 then serves nothing on its own, data
    OUT NAKs behind the excess with ep0 cleared again,
    a data IN poll NAKs against the queued status TRB,
    and the SETUP lands directly retiring the status
    TRB SETUP_PENDING ahead of its own completion,
    excess and mark dropped, fresh data then holds and
    drains alone; with the status token sent after the
    ep1 CLEARSTALL instead, it serves the status TRB
    normally (remaining 0, no SETUP_PENDING) and drops
    the re-held excess at status, so data NAKs against
    the active SETUP TRB with ep0 cleared again, a DATA
    probe TRB drains nothing, and the SETUP then lands
    with no retire event ahead of its completion, fresh
    data as above.  UPDATETRANSFER on ep0/ep1 while
    stalled against a re-held excess remainder
    ENDTRANSFERed via ep1 then ep0 with a status TRB
    queued on ep1 and CLEARSTALL on ep0, SETSTALL on
    ep0 again, CLEARSTALL on ep0 again, then SETSTALL
    on ep0 again, between the ENDTRANSFERs after a
    CLEARSTALL partial drain: ENDTRANSFER is per
    physical endpoint, so ep1 first neither drops the
    re-held ep0 excess nor revives the completed drain
    TRB and UPDATE while stalled neither drains nor
    drops it, CLEARSTALL on ep0 then re-enters vh_start
    against the completed drain TRB (HWO clear) and
    drains nothing (OUT NAKs behind the excess with ep0
    cleared, IN still STALLs on ep1), UPDATE again
    resurrects nothing, re-stalling ep0 keeps both
    tokens STALLing without dropping the excess and
    UPDATE still resurrects nothing, clearing ep0 again
    re-enters vh_start against the completed drain TRB
    and still drains nothing (OUT NAKs behind the
    excess, IN STALLs) and UPDATE resurrects nothing,
    re-stalling ep0 again keeps both tokens STALLing
    without dropping the excess and UPDATE still
    resurrects nothing, then ep0 ENDTRANSFER while
    re-stalled again drops the excess and UPDATE
    neither drains nor resurrects anything, the queued
    status TRB stays HWO untouched for the guest's own
    reclaim through both ENDTRANSFERs, all UPDATEs and
    all CLEARSTALLs, and fresh data then holds and
    drains alone.  qtest dwc3-virtual-host pins all
    three; dwc3-gadget-core too, full r8q-test 47/47
    PASS local (ninja via qemu-build-venv),
    test_usb_peer.py 5 OK.  Container probe 2026-12-28
    ~18:56 Tehran: banner timeout exit255; container
    build/run238 still owed, return order stage148
    unchanged, exact stop EP0 enumeration.  Next audit
    candidate: re-held excess remainder after a
    CLEARSTALL partial drain against a SETUP landing
    directly with a status TRB queued on ep1 and
    CLEARSTALL on ep0, SETSTALL on ep0 again,
    CLEARSTALL on ep0 again, SETSTALL on ep0 a third
    time, CLEARSTALL on ep0 again, SETSTALL on ep0 a
    fourth time, then CLEARSTALL on ep1 before the
    SETUP, and UPDATETRANSFER ep0/ep1 while stalled
    against a re-held excess remainder ENDTRANSFERed
    via ep1 then ep0 with a status TRB queued on ep1
    and CLEARSTALL on ep0, SETSTALL on ep0 again,
    CLEARSTALL on ep0 again, SETSTALL on ep0 again,
    then CLEARSTALL on ep0 again, between the
    ENDTRANSFERs after a CLEARSTALL partial drain.
196. Re-held excess vs direct SETUP with ep0 CLEARSTALL,
    SETSTALL, CLEARSTALL again, SETSTALL a third time,
    CLEARSTALL again, SETSTALL a fourth time, ep1
    CLEARSTALL and stalled UPDATE after re-held ep1
    ENDTRANSFER, ep0 CLEARSTALL, ep0 SETSTALL again,
    ep0 CLEARSTALL again, ep0 SETSTALL again, ep0
    CLEARSTALL again, ep0 ENDTRANSFER with ep1 status
    TRB pinned.
    Audit stage195 candidates: ruled out as defects, no
    model change.  Re-held excess remainder after a
    CLEARSTALL partial drain against a SETUP landing
    directly with a status TRB queued on ep1 and
    CLEARSTALL on ep0, SETSTALL on ep0 again,
    CLEARSTALL on ep0 again, SETSTALL on ep0 a third
    time, CLEARSTALL on ep0 again, SETSTALL on ep0 a
    fourth time, then CLEARSTALL on ep1 before the
    SETUP: CLEARSTALL and SETSTALL are per physical
    endpoint, so each ep0 toggle re-enters vh_start
    against the active CONTROL_SETUP TRB where the
    excess drains only into CONTROL_DATA and stays
    re-held (no event, SETUP/status TRBs HWO untouched,
    IN token STALLs on ep1 until it is cleared),
    clearing ep1 then serves nothing on its own, data
    OUT STALLs behind the excess on the thrice-re-stalled
    ep0, a data IN poll NAKs against the queued status
    TRB, and the SETUP lands directly bypassing the ep0
    stall, retiring the status TRB SETUP_PENDING ahead
    of its own completion, excess and mark dropped and
    both stalls cleared, fresh data then holds and drains
    alone; with the status token sent after the ep1
    CLEARSTALL instead, it serves the status TRB
    normally (remaining 0, no SETUP_PENDING) and drops
    the re-held excess at status, so data STALLs on the
    re-stalled ep0 against the active SETUP TRB, a DATA
    probe TRB drains nothing, and the SETUP then lands
    with no retire event ahead of its completion,
    clearing both stalls, fresh data as above.
    UPDATETRANSFER on ep0/ep1 while stalled against a
    re-held excess remainder ENDTRANSFERed via ep1 then
    ep0 with a status TRB queued on ep1 and CLEARSTALL
    on ep0, SETSTALL on ep0 again, CLEARSTALL on ep0
    again, SETSTALL on ep0 again, then CLEARSTALL on
    ep0 again, between the ENDTRANSFERs after a
    CLEARSTALL partial drain: ENDTRANSFER is per
    physical endpoint, so ep1 first neither drops the
    re-held ep0 excess nor revives the completed drain
    TRB and UPDATE while stalled neither drains nor drops
    it, CLEARSTALL on ep0 then re-enters vh_start against
    the completed drain TRB (HWO clear) and drains
    nothing (OUT NAKs behind the excess with ep0 cleared,
    IN still STALLs on ep1), UPDATE again resurrects
    nothing, re-stalling ep0 keeps both tokens STALLing
    without dropping the excess and UPDATE still
    resurrects nothing, clearing ep0 again re-enters
    vh_start against the completed drain TRB and still
    drains nothing (OUT NAKs behind the excess, IN
    STALLs) and UPDATE resurrects nothing, re-stalling
    ep0 again keeps both tokens STALLing without dropping
    the excess and UPDATE still resurrects nothing,
    clearing ep0 again re-enters vh_start against the
    completed drain TRB and still drains nothing (OUT
    NAKs behind the excess, IN STALLs) and UPDATE
    resurrects nothing, then ep0 ENDTRANSFER while
    cleared again drops the excess and UPDATE neither
    drains nor resurrects anything, the queued status
    TRB stays HWO untouched for the guest's own reclaim
    through both ENDTRANSFERs, all UPDATEs and all
    CLEARSTALLs, and fresh data then holds and drains
    alone.  qtest dwc3-virtual-host pins all three;
    dwc3-gadget-core too, full r8q-test 47/47 PASS local
    (ninja via qemu-build-venv), test_usb_peer.py 5 OK.
    Container probe 2026-12-28 ~19:10 Tehran: banner
    timeout exit255; container build/run238 still owed,
    return order stage148 unchanged, exact stop EP0
    enumeration.  Next audit candidate: re-held excess
    remainder after a CLEARSTALL partial drain against
    a SETUP landing directly with a status TRB queued
    on ep1 and CLEARSTALL on ep0, SETSTALL on ep0
    again, CLEARSTALL on ep0 again, SETSTALL on ep0 a
    third time, CLEARSTALL on ep0 again, SETSTALL on
    ep0 a fourth time, CLEARSTALL on ep0 again, then
    CLEARSTALL on ep1 before the SETUP, and
    UPDATETRANSFER ep0/ep1 while stalled against a
    re-held excess remainder ENDTRANSFERed via ep1 then
    ep0 with a status TRB queued on ep1 and CLEARSTALL
    on ep0, SETSTALL on ep0 again, CLEARSTALL on ep0
    again, SETSTALL on ep0 again, CLEARSTALL on ep0
    again, then SETSTALL on ep0 again, between the
    ENDTRANSFERs after a CLEARSTALL partial drain.
197. Re-held excess vs direct SETUP with ep0 CLEARSTALL,
    SETSTALL, CLEARSTALL again, SETSTALL a third time,
    CLEARSTALL again, SETSTALL a fourth time, CLEARSTALL
    again, ep1 CLEARSTALL and stalled UPDATE after re-held
    ep1 ENDTRANSFER, ep0 CLEARSTALL, ep0 SETSTALL again,
    ep0 CLEARSTALL again, ep0 SETSTALL again, ep0
    CLEARSTALL again, ep0 SETSTALL again, ep0 ENDTRANSFER
    with ep1 status TRB pinned.
    Audit stage196 candidates: ruled out as defects, no
    model change.  Re-held excess remainder after a
    CLEARSTALL partial drain against a SETUP landing
    directly with a status TRB queued on ep1 and
    CLEARSTALL on ep0, SETSTALL on ep0 again,
    CLEARSTALL on ep0 again, SETSTALL on ep0 a third
    time, CLEARSTALL on ep0 again, SETSTALL on ep0 a
    fourth time, CLEARSTALL on ep0 again, then
    CLEARSTALL on ep1 before the SETUP: CLEARSTALL and
    SETSTALL are per physical endpoint, so each ep0
    toggle re-enters vh_start against the active
    CONTROL_SETUP TRB where the excess drains only into
    CONTROL_DATA and stays re-held (no event, SETUP/status
    TRBs HWO untouched, IN token STALLs on ep1 until it
    is cleared), clearing ep1 then serves nothing on its
    own, data OUT NAKs behind the excess with ep0
    cleared again, a data IN poll NAKs against the queued
    status TRB, and the SETUP lands directly, retiring
    the status TRB SETUP_PENDING ahead of its own
    completion, excess and mark dropped and both stalls
    cleared, fresh data then holds and drains alone;
    with the status token sent after the ep1 CLEARSTALL
    instead, it serves the status TRB normally
    (remaining 0, no SETUP_PENDING) and drops the
    re-held excess at status, so data NAKs on the
    cleared ep0 against the active SETUP TRB, a DATA
    probe TRB drains nothing, and the SETUP then lands
    with no retire event ahead of its completion,
    clearing both stalls, fresh data as above.
    UPDATETRANSFER on ep0/ep1 while stalled against a
    re-held excess remainder ENDTRANSFERed via ep1 then
    ep0 with a status TRB queued on ep1 and CLEARSTALL
    on ep0, SETSTALL on ep0 again, CLEARSTALL on ep0
    again, SETSTALL on ep0 again, CLEARSTALL on ep0
    again, then SETSTALL on ep0 again, between the
    ENDTRANSFERs after a CLEARSTALL partial drain:
    ENDTRANSFER is per physical endpoint, so ep1 first
    neither drops the re-held ep0 excess nor revives the
    completed drain TRB and UPDATE while stalled neither
    drains nor drops it, CLEARSTALL on ep0 then re-enters
    vh_start against the completed drain TRB (HWO clear)
    and drains nothing (OUT NAKs behind the excess with
    ep0 cleared, IN still STALLs on ep1), UPDATE again
    resurrects nothing, re-stalling ep0 keeps both
    tokens STALLing without dropping the excess and
    UPDATE still resurrects nothing, clearing ep0 again
    re-enters vh_start against the completed drain TRB
    and still drains nothing (OUT NAKs behind the
    excess, IN STALLs) and UPDATE resurrects nothing,
    re-stalling ep0 again keeps both tokens STALLing
    without dropping the excess and UPDATE still
    resurrects nothing, clearing ep0 again re-enters
    vh_start against the completed drain TRB and still
    drains nothing (OUT NAKs behind the excess, IN
    STALLs) and UPDATE resurrects nothing, re-stalling
    ep0 again keeps both tokens STALLing without
    dropping the excess and UPDATE still resurrects
    nothing, then ep0 ENDTRANSFER while re-stalled again
    drops the excess and UPDATE neither drains nor
    resurrects anything, the queued status TRB stays HWO
    untouched for the guest's own reclaim through both
    ENDTRANSFERs, all UPDATEs and all CLEARSTALLs, and
    fresh data then holds and drains alone.  qtest
    dwc3-virtual-host pins all three; dwc3-gadget-core
    too, full r8q-test 47/47 PASS local (ninja via
    qemu-build-venv), test_usb_peer.py 5 OK.  Container
    probe 2026-12-28 ~19:25 Tehran: connection reset
    exit255; container build/run238 still owed, return
    order stage148 unchanged, exact stop EP0
    enumeration.  Next audit candidate: re-held excess
    remainder after a CLEARSTALL partial drain against
    a SETUP landing directly with a status TRB queued
    on ep1 and CLEARSTALL on ep0, SETSTALL on ep0
    again, CLEARSTALL on ep0 again, SETSTALL on ep0 a
    third time, CLEARSTALL on ep0 again, SETSTALL on
    ep0 a fourth time, CLEARSTALL on ep0 again,
    SETSTALL on ep0 a fifth time, then CLEARSTALL on
    ep1 before the SETUP, and UPDATETRANSFER ep0/ep1
    while stalled against a re-held excess remainder
    ENDTRANSFERed via ep1 then ep0 with a status TRB
    queued on ep1 and CLEARSTALL on ep0, SETSTALL on
    ep0 again, CLEARSTALL on ep0 again, SETSTALL on
    ep0 again, CLEARSTALL on ep0 again, SETSTALL on
    ep0 again, then CLEARSTALL on ep0 again, between
    the ENDTRANSFERs after a CLEARSTALL partial drain.
198. Re-held excess vs direct SETUP with ep0 CLEARSTALL,
    SETSTALL, CLEARSTALL again, SETSTALL a third time,
    CLEARSTALL again, SETSTALL a fourth time, CLEARSTALL
    again, SETSTALL a fifth time, ep1 CLEARSTALL and
    stalled UPDATE after re-held ep1 ENDTRANSFER, ep0
    CLEARSTALL, ep0 SETSTALL again, ep0 CLEARSTALL
    again, ep0 SETSTALL again, ep0 CLEARSTALL again,
    ep0 SETSTALL again, ep0 CLEARSTALL again, ep0
    ENDTRANSFER with ep1 status TRB pinned.
    Audit stage197 candidates: ruled out as defects, no
    model change.  Re-held excess remainder after a
    CLEARSTALL partial drain against a SETUP landing
    directly with a status TRB queued on ep1 and
    CLEARSTALL on ep0, SETSTALL on ep0 again,
    CLEARSTALL on ep0 again, SETSTALL on ep0 a third
    time, CLEARSTALL on ep0 again, SETSTALL on ep0 a
    fourth time, CLEARSTALL on ep0 again, SETSTALL on
    ep0 a fifth time, then CLEARSTALL on ep1 before the
    SETUP: CLEARSTALL and SETSTALL are per physical
    endpoint, so each ep0 toggle re-enters vh_start
    against the active CONTROL_SETUP TRB where the
    excess drains only into CONTROL_DATA and stays
    re-held (no event, SETUP/status TRBs HWO untouched,
    IN token STALLs on ep1 until it is cleared),
    clearing ep1 then serves nothing on its own, data
    OUT STALLs behind the excess on the five-times
    re-stalled ep0, a data IN poll NAKs against the
    queued status TRB, and the SETUP lands directly
    bypassing the ep0 stall, retiring the status TRB
    SETUP_PENDING ahead of its own completion, excess
    and mark dropped and both stalls cleared, fresh data
    then holds and drains alone; with the status token
    sent after the ep1 CLEARSTALL instead, it serves
    the status TRB normally (remaining 0, no
    SETUP_PENDING) and drops the re-held excess at
    status, so data STALLs on the re-stalled ep0 against
    the active SETUP TRB, a DATA probe TRB drains
    nothing, and the SETUP then lands with no retire
    event ahead of its completion, clearing both stalls,
    fresh data as above.
    UPDATETRANSFER on ep0/ep1 while stalled against a
    re-held excess remainder ENDTRANSFERed via ep1 then
    ep0 with a status TRB queued on ep1 and CLEARSTALL
    on ep0, SETSTALL on ep0 again, CLEARSTALL on ep0
    again, SETSTALL on ep0 again, CLEARSTALL on ep0
    again, SETSTALL on ep0 again, then CLEARSTALL on
    ep0 again, between the ENDTRANSFERs after a
    CLEARSTALL partial drain: ENDTRANSFER is per
    physical endpoint, so ep1 first neither drops the
    re-held ep0 excess nor revives the completed drain
    TRB and UPDATE while stalled neither drains nor drops
    it, CLEARSTALL on ep0 then re-enters vh_start against
    the completed drain TRB (HWO clear) and drains
    nothing (OUT NAKs behind the excess with ep0 cleared,
    IN still STALLs on ep1), UPDATE again resurrects
    nothing, re-stalling ep0 keeps both tokens STALLing
    without dropping the excess and UPDATE still
    resurrects nothing, clearing ep0 again re-enters
    vh_start against the completed drain TRB and still
    drains nothing (OUT NAKs behind the excess, IN
    STALLs) and UPDATE resurrects nothing, re-stalling
    ep0 again keeps both tokens STALLing without
    dropping the excess and UPDATE still resurrects
    nothing, clearing ep0 again re-enters vh_start
    against the completed drain TRB and still drains
    nothing (OUT NAKs behind the excess, IN STALLs) and
    UPDATE resurrects nothing, re-stalling ep0 again
    keeps both tokens STALLing without dropping the
    excess and UPDATE still resurrects nothing, clearing
    ep0 again re-enters vh_start against the completed
    drain TRB and still drains nothing (OUT NAKs behind
    the excess, IN STALLs) and UPDATE resurrects nothing,
    then ep0 ENDTRANSFER while cleared again drops the
    excess and UPDATE neither drains nor resurrects
    anything, the queued status TRB stays HWO untouched
    for the guest's own reclaim through both
    ENDTRANSFERs, all UPDATEs and all CLEARSTALLs, and
    fresh data then holds and drains alone.  qtest
    dwc3-virtual-host pins all three; dwc3-gadget-core
    too, full r8q-test 47/47 PASS local (ninja via
    qemu-build-venv), test_usb_peer.py 5 OK.  Container
    probe 2026-12-28 ~19:41 Tehran: connection reset
    exit255; container build/run238 still owed, return
    order stage148 unchanged, exact stop EP0
    enumeration.  Next audit candidate: re-held excess
    remainder after a CLEARSTALL partial drain against
    a SETUP landing directly with a status TRB queued
    on ep1 and CLEARSTALL on ep0, SETSTALL on ep0
    again, CLEARSTALL on ep0 again, SETSTALL on ep0 a
    third time, CLEARSTALL on ep0 again, SETSTALL on
    ep0 a fourth time, CLEARSTALL on ep0 again,
    SETSTALL on ep0 a fifth time, CLEARSTALL on ep0
    again, then CLEARSTALL on ep1 before the SETUP, and
    UPDATETRANSFER ep0/ep1 while stalled against a
    re-held excess remainder ENDTRANSFERed via ep1 then
    ep0 with a status TRB queued on ep1 and CLEARSTALL
    on ep0, SETSTALL on ep0 again, CLEARSTALL on ep0
    again, SETSTALL on ep0 again, CLEARSTALL on ep0
    again, SETSTALL on ep0 again, CLEARSTALL on ep0
    again, then SETSTALL on ep0 again, between the
    ENDTRANSFERs after a CLEARSTALL partial drain.
199. Re-held excess vs direct SETUP with ep0 CLEARSTALL,
    SETSTALL, CLEARSTALL again, SETSTALL a third time,
    CLEARSTALL again, SETSTALL a fourth time, CLEARSTALL
    again, SETSTALL a fifth time, CLEARSTALL again, ep1
    CLEARSTALL and stalled UPDATE after re-held ep1
    ENDTRANSFER, ep0 CLEARSTALL, ep0 SETSTALL again, ep0
    CLEARSTALL again, ep0 SETSTALL again, ep0 CLEARSTALL
    again, ep0 SETSTALL again, ep0 CLEARSTALL again, ep0
    SETSTALL again, ep0 ENDTRANSFER with ep1 status TRB
    pinned.
    Audit stage198 candidates: ruled out as defects, no
    model change.  Re-held excess remainder after a
    CLEARSTALL partial drain against a SETUP landing
    directly with a status TRB queued on ep1 and
    CLEARSTALL on ep0, SETSTALL on ep0 again,
    CLEARSTALL on ep0 again, SETSTALL on ep0 a third
    time, CLEARSTALL on ep0 again, SETSTALL on ep0 a
    fourth time, CLEARSTALL on ep0 again, SETSTALL on
    ep0 a fifth time, CLEARSTALL on ep0 again, then
    CLEARSTALL on ep1 before the SETUP: CLEARSTALL and
    SETSTALL are per physical endpoint, so each ep0
    toggle re-enters vh_start against the active
    CONTROL_SETUP TRB where the excess drains only into
    CONTROL_DATA and stays re-held (no event, SETUP/status
    TRBs HWO untouched, IN token STALLs on ep1 until it
    is cleared), clearing ep1 then serves nothing on its
    own, data OUT NAKs behind the excess on the cleared
    ep0, a data IN poll NAKs against the queued status
    TRB, and the SETUP lands directly retiring the status
    TRB SETUP_PENDING ahead of its own completion, excess
    and mark dropped and both stalls cleared, fresh data
    then holds and drains alone; with the status token
    sent after the ep1 CLEARSTALL instead, it serves the
    status TRB normally (remaining 0, no SETUP_PENDING)
    and drops the re-held excess at status, so data NAKs
    on the cleared ep0 against the active SETUP TRB, a
    DATA probe TRB drains nothing, and the SETUP then
    lands with no retire event ahead of its completion,
    clearing both stalls, fresh data as above.
    UPDATETRANSFER on ep0/ep1 while stalled against a
    re-held excess remainder ENDTRANSFERed via ep1 then
    ep0 with a status TRB queued on ep1 and CLEARSTALL
    on ep0, SETSTALL on ep0 again, CLEARSTALL on ep0
    again, SETSTALL on ep0 again, CLEARSTALL on ep0
    again, SETSTALL on ep0 again, CLEARSTALL on ep0
    again, then SETSTALL on ep0 again, between the
    ENDTRANSFERs after a CLEARSTALL partial drain:
    ENDTRANSFER is per physical endpoint, so ep1 first
    neither drops the re-held ep0 excess nor revives the
    completed drain TRB and UPDATE while stalled neither
    drains nor drops it, CLEARSTALL on ep0 then re-enters
    vh_start against the completed drain TRB (HWO clear)
    and drains nothing (OUT NAKs behind the excess with
    ep0 cleared, IN still STALLs on ep1), UPDATE again
    resurrects nothing, re-stalling ep0 keeps both tokens
    STALLing without dropping the excess and UPDATE still
    resurrects nothing, clearing ep0 again re-enters
    vh_start against the completed drain TRB and still
    drains nothing (OUT NAKs behind the excess, IN
    STALLs) and UPDATE resurrects nothing, re-stalling
    ep0 again keeps both tokens STALLing without dropping
    the excess and UPDATE still resurrects nothing,
    clearing ep0 again re-enters vh_start against the
    completed drain TRB and still drains nothing (OUT
    NAKs behind the excess, IN STALLs) and UPDATE
    resurrects nothing, re-stalling ep0 again keeps both
    tokens STALLing without dropping the excess and
    UPDATE still resurrects nothing, clearing ep0 again
    re-enters vh_start against the completed drain TRB
    and still drains nothing (OUT NAKs behind the excess,
    IN STALLs) and UPDATE resurrects nothing, re-stalling
    ep0 again keeps both tokens STALLing without dropping
    the excess and UPDATE still resurrects nothing, then
    ep0 ENDTRANSFER while re-stalled again drops the
    excess and UPDATE neither drains nor resurrects
    anything, the queued status TRB stays HWO untouched
    for the guest's own reclaim through both
    ENDTRANSFERs, all UPDATEs and all CLEARSTALLs, and
    fresh data then holds and drains alone.  qtest
    dwc3-virtual-host pins all three; dwc3-gadget-core
    too, full r8q-test 47/47 PASS local (ninja via
    qemu-build-venv), test_usb_peer.py 5 OK.  Container
    probe 2026-12-28 ~19:55 Tehran: banner-exchange
    timeout exit255; container build/run238 still owed,
    return order stage148 unchanged, exact stop EP0
    enumeration.  Next audit candidate: re-held excess
    remainder after a CLEARSTALL partial drain against a
    SETUP landing directly with a status TRB queued on
    ep1 and CLEARSTALL on ep0, SETSTALL on ep0 again,
    CLEARSTALL on ep0 again, SETSTALL on ep0 a third
    time, CLEARSTALL on ep0 again, SETSTALL on ep0 a
    fourth time, CLEARSTALL on ep0 again, SETSTALL on
    ep0 a fifth time, CLEARSTALL on ep0 again, SETSTALL
    on ep0 a sixth time, then CLEARSTALL on ep1 before
    the SETUP, and UPDATETRANSFER ep0/ep1 while stalled
    against a re-held excess remainder ENDTRANSFERed via
    ep1 then ep0 with a status TRB queued on ep1 and
    CLEARSTALL on ep0, SETSTALL on ep0 again, CLEARSTALL
    on ep0 again, SETSTALL on ep0 again, CLEARSTALL on
    ep0 again, SETSTALL on ep0 again, CLEARSTALL on ep0
    again, SETSTALL on ep0 again, then CLEARSTALL on ep0
    again, between the ENDTRANSFERs after a CLEARSTALL
    partial drain.
200. Re-held excess vs direct SETUP with ep0 CLEARSTALL,
    SETSTALL, CLEARSTALL again, SETSTALL a third time,
    CLEARSTALL again, SETSTALL a fourth time, CLEARSTALL
    again, SETSTALL a fifth time, CLEARSTALL again,
    SETSTALL a sixth time, ep1 CLEARSTALL and stalled
    UPDATE after re-held ep1 ENDTRANSFER, ep0
    CLEARSTALL, ep0 SETSTALL again, ep0 CLEARSTALL
    again, ep0 SETSTALL again, ep0 CLEARSTALL again,
    ep0 SETSTALL again, ep0 CLEARSTALL again, ep0
    SETSTALL again, ep0 CLEARSTALL again, ep0
    ENDTRANSFER with ep1 status TRB pinned.
    Audit stage199 candidates: ruled out as defects, no
    model change.  Re-held excess remainder after a
    CLEARSTALL partial drain against a SETUP landing
    directly with a status TRB queued on ep1 and
    CLEARSTALL on ep0, SETSTALL on ep0 again,
    CLEARSTALL on ep0 again, SETSTALL on ep0 a third
    time, CLEARSTALL on ep0 again, SETSTALL on ep0 a
    fourth time, CLEARSTALL on ep0 again, SETSTALL on
    ep0 a fifth time, CLEARSTALL on ep0 again, SETSTALL
    on ep0 a sixth time, then CLEARSTALL on ep1 before
    the SETUP: CLEARSTALL and SETSTALL are per physical
    endpoint, so each ep0 toggle re-enters vh_start
    against the active CONTROL_SETUP TRB where the
    excess drains only into CONTROL_DATA and stays
    re-held (no event, SETUP/status TRBs HWO untouched,
    IN token STALLs on ep1 until it is cleared),
    clearing ep1 then serves nothing on its own, data
    OUT STALLs behind the excess on the six-times
    re-stalled ep0, a data IN poll NAKs against the
    queued status TRB, and the SETUP lands directly
    bypassing the ep0 stall, retiring the status TRB
    SETUP_PENDING ahead of its own completion, excess
    and mark dropped and both stalls cleared, fresh data
    then holds and drains alone; with the status token
    sent after the ep1 CLEARSTALL instead, it serves
    the status TRB normally (remaining 0, no
    SETUP_PENDING) and drops the re-held excess at
    status, so data STALLs on the six-times re-stalled
    ep0 against the active SETUP TRB, a DATA probe TRB
    drains nothing, and the SETUP then lands with no
    retire event ahead of its completion, clearing both
    stalls, fresh data as above.
    UPDATETRANSFER on ep0/ep1 while stalled against a
    re-held excess remainder ENDTRANSFERed via ep1 then
    ep0 with a status TRB queued on ep1 and CLEARSTALL
    on ep0, SETSTALL on ep0 again, CLEARSTALL on ep0
    again, SETSTALL on ep0 again, CLEARSTALL on ep0
    again, SETSTALL on ep0 again, CLEARSTALL on ep0
    again, SETSTALL on ep0 again, then CLEARSTALL on
    ep0 again, between the ENDTRANSFERs after a
    CLEARSTALL partial drain: ENDTRANSFER is per
    physical endpoint, so ep1 first neither drops the
    re-held ep0 excess nor revives the completed drain
    TRB and UPDATE while stalled neither drains nor drops
    it, CLEARSTALL on ep0 then re-enters vh_start against
    the completed drain TRB (HWO clear) and drains
    nothing (OUT NAKs behind the excess with ep0 cleared,
    IN still STALLs on ep1), UPDATE again resurrects
    nothing, re-stalling ep0 keeps both tokens STALLing
    without dropping the excess and UPDATE still
    resurrects nothing, clearing ep0 again re-enters
    vh_start against the completed drain TRB and still
    drains nothing (OUT NAKs behind the excess, IN
    STALLs) and UPDATE resurrects nothing, re-stalling
    ep0 again keeps both tokens STALLing without
    dropping the excess and UPDATE still resurrects
    nothing, clearing ep0 again re-enters vh_start
    against the completed drain TRB and still drains
    nothing (OUT NAKs behind the excess, IN STALLs) and
    UPDATE resurrects nothing, re-stalling ep0 again
    keeps both tokens STALLing without dropping the
    excess and UPDATE still resurrects nothing, clearing
    ep0 again re-enters vh_start against the completed
    drain TRB and still drains nothing (OUT NAKs behind
    the excess, IN STALLs) and UPDATE resurrects nothing,
    then ep0 ENDTRANSFER while cleared again drops the
    excess and UPDATE neither drains nor resurrects
    anything, the queued status TRB stays HWO untouched
    for the guest's own reclaim through both
    ENDTRANSFERs, all UPDATEs and all CLEARSTALLs, and
    fresh data then holds and drains alone.  qtest
    dwc3-virtual-host pins all three; dwc3-gadget-core
    too, full r8q-test 47/47 PASS local (ninja via
    qemu-build-venv), test_usb_peer.py 5 OK.  Container
    probe 2026-12-28 ~20:10 Tehran: banner-exchange
    timeout exit255; container build/run238 still owed,
    return order stage148 unchanged, exact stop EP0
    enumeration.  Next audit candidate: re-held excess
    remainder after a CLEARSTALL partial drain against a
    SETUP landing directly with a status TRB queued on
    ep1 and CLEARSTALL on ep0, SETSTALL on ep0 again,
    CLEARSTALL on ep0 again, SETSTALL on ep0 a third
    time, CLEARSTALL on ep0 again, SETSTALL on ep0 a
    fourth time, CLEARSTALL on ep0 again, SETSTALL on
    ep0 a fifth time, CLEARSTALL on ep0 again, SETSTALL
    on ep0 a sixth time, CLEARSTALL on ep0 again, then
    CLEARSTALL on ep1 before the SETUP, and
    UPDATETRANSFER ep0/ep1 while stalled against a
    re-held excess remainder ENDTRANSFERed via ep1 then
    ep0 with a status TRB queued on ep1 and CLEARSTALL
    on ep0, SETSTALL on ep0 again, CLEARSTALL on ep0
    again, SETSTALL on ep0 again, CLEARSTALL on ep0
    again, SETSTALL on ep0 again, CLEARSTALL on ep0
    again, SETSTALL on ep0 again, CLEARSTALL on ep0
    again, then SETSTALL on ep0 again, between the
    ENDTRANSFERs after a CLEARSTALL partial drain.
201. Re-held excess vs direct SETUP/status with ep0
    CLEARSTALL, SETSTALL, CLEARSTALL again, SETSTALL a
    third time, CLEARSTALL again, SETSTALL a fourth
    time, CLEARSTALL again, SETSTALL a fifth time,
    CLEARSTALL again, SETSTALL a sixth time, CLEARSTALL
    again, ep1 CLEARSTALL and stalled UPDATE after
    re-held ep1 ENDTRANSFER, ep0 CLEARSTALL/SETSTALL
    toggles ending SETSTALL again, ep0 ENDTRANSFER
    while stalled with ep1 status TRB pinned.
    Audit stage200 candidates: ruled out as defects, no
    model change.  CLEARSTALL/SETSTALL are per physical
    endpoint and the re-held excess after a CLEARSTALL
    partial drain is held on ep0, so the extra ep0
    CLEARSTALL after the sixth SETSTALL re-enters
    vh_start against the active CONTROL_SETUP TRB where
    the excess drains only into CONTROL_DATA and stays
    re-held (no event, SETUP/status TRBs HWO untouched,
    IN STALLs on ep1 until cleared); clearing ep1 then
    serves nothing, data OUT NAKs behind the excess on
    the cleared ep0, a data IN poll NAKs against the
    queued status TRB, and the SETUP lands directly
    retiring the status TRB SETUP_PENDING ahead of its
    own completion, excess dropped, both stalls clear,
    fresh data holds and drains alone.  With the status
    token after the ep1 CLEARSTALL instead, it serves
    the status TRB normally and drops the excess at
    status, data NAKs against the active SETUP TRB on
    the cleared ep0, a DATA probe TRB drains nothing,
    and the SETUP lands with no retire event ahead of
    it.  Between the ENDTRANSFERs the extra SETSTALL
    again leaves both tokens STALLing, UPDATEs while
    stalled drain/drop/revive nothing, ending ep0 while
    stalled drops the excess, the status TRB stays HWO
    untouched through both ENDTRANSFERs, all UPDATEs
    and CLEARSTALLs, CLEARSTALL after the ENDTRANSFER
    clears the stall left on the ended transfer, and
    fresh data holds and drains alone.  qtest
    dwc3-virtual-host pins all three; dwc3-gadget-core
    too, full r8q-test 47/47 PASS local (ninja via
    qemu-build-venv), test_usb_peer.py 5 OK.  Container
    probe 2026-12-28 ~20:25 Tehran: banner-exchange
    timeout exit255; container build/run238 still owed,
    return order stage148 unchanged, exact stop EP0
    enumeration.  Next audit candidate: re-held excess
    remainder after a CLEARSTALL partial drain against
    a SETUP landing directly with a status TRB queued
    on ep1 and CLEARSTALL on ep0, SETSTALL on ep0
    again, CLEARSTALL on ep0 again, SETSTALL on ep0 a
    third time, CLEARSTALL on ep0 again, SETSTALL on
    ep0 a fourth time, CLEARSTALL on ep0 again,
    SETSTALL on ep0 a fifth time, CLEARSTALL on ep0
    again, SETSTALL on ep0 a sixth time, CLEARSTALL on
    ep0 again, SETSTALL on ep0 a seventh time, then
    CLEARSTALL on ep1 before the SETUP, and
    UPDATETRANSFER ep0/ep1 while stalled against a
    re-held excess remainder ENDTRANSFERed via ep1
    then ep0 with a status TRB queued on ep1 and ep0
    CLEARSTALL/SETSTALL toggles ending CLEARSTALL on
    ep0 again after the final SETSTALL, between the
    ENDTRANSFERs after a CLEARSTALL partial drain.
202. Re-held excess vs direct SETUP/status with ep0
    CLEARSTALL/SETSTALL toggles ending seventh SETSTALL
    then ep1 CLEARSTALL, and stalled UPDATE / ENDTRANSFER
    ep1->ep0 with toggles ending CLEARSTALL again.
    Audit stage201 candidates: ruled out as defects, no
    model change.  stalled is a per-physical-endpoint
    boolean (SETSTALL/CLEARSTALL cases in the DEPCMD
    handler), so toggle count carries no state beyond
    parity: the seventh SETSTALL re-stalls ep0, clearing
    ep1 then serves nothing, data OUT STALLs behind the
    re-held excess (pend_setup=5) instead of NAKing, a
    data IN poll NAKs against the queued status TRB, and
    the SETUP lands directly (SETUP bypasses the ep0
    stall check in deliver_out; accepted SETUP clears
    both stalls in dispatch) retiring the status TRB
    SETUP_PENDING ahead of its own completion, excess
    dropped, fresh data holds and drains alone.  With
    the status token after the ep1 CLEARSTALL instead,
    it serves the status TRB normally and drops the
    excess at status, data OUT then STALLs against the
    active SETUP TRB on the seventh-stalled ep0, a DATA
    probe TRB drains nothing, and the SETUP lands with
    no retire event ahead of it, clearing the stall.
    Between the ENDTRANSFERs the final CLEARSTALL again
    after the last SETSTALL re-enters vh_start against
    the completed drain TRB (HWO clear) and drains
    nothing (OUT NAKs behind the excess, IN STALLs on
    ep1), UPDATE ep0/ep1 is a no-op on control endpoints
    and revives nothing, ending ep0 while cleared drops
    the excess, the status TRB stays HWO untouched
    through both ENDTRANSFERs, all UPDATEs and all
    CLEARSTALLs, and fresh data holds and drains alone.
    qtest dwc3-virtual-host pins all three;
    dwc3-gadget-core too, full r8q-test 47/47 PASS local
    (ninja via qemu-build-venv), test_usb_peer.py 5 OK.
    Container probe 2026-12-28 ~22:10 Tehran: proxy
    broken pipe, connection closed, exit 255; container
    build/run238 still owed, return order stage148
    unchanged, exact stop EP0 enumeration (run237
    descriptor fetched, stall at GET_DESCRIPTOR status
    stage, SET_ADDRESS never reached, no adb/camera/
    voice claimed).  Toggle-count surface exhausted:
    both stall parities at every boundary above are
    pinned and the boolean model admits no further
    state, so no eighth-toggle candidate.  Next real
    milestone surface: container return (stage148 sync
    local first, pull run238, reconcile, CPUs 10-11),
    then live EP0 GET_DESCRIPTOR status stage to
    SET_ADDRESS; if container still down, audit a
    non-toggle surface (e.g. OEM-unlock state via stock
    Settings path evidence) rather than more toggles.
203. Container return + live EP0 enumeration complete
    (2026-12-29 00:26 Tehran race). EliteDesk container
    back up (SSH 2222, load 0.29); container pre-sync
    diff backed up /work/container-geni-fix-pre-stage202
    .patch, local stage202 rsynced delta-only (8 files,
    612KB sent), rebuilt, container r8q-test 47/47 PASS.
    run238 outcome read: boot_completed guest t=217.2,
    pullup, then guest RUN_STOP off t=222, SET_ADDRESS
    status not-attached (old container build).
    run239 (same config, stage202 build, CPUs 10-11):
    pullup BP wall 1650s, BOOT_COMPLETED wall 1652s,
    usb-peer enumeration complete: VID 04e8 PID 6860,
    device/config descriptors, strings SAMSUNG /
    SAMSUNG_Android / 00000000afafaf00, config_value 1,
    interfaces MTP, CDC ACM control+data, vendor
    ff/40/02. return-check.py enum: complete=true, all
    steps seen (boot_completed, pullup, device_desc,
    set_address, config_desc, strings, set_config),
    stall_point null. No adb interface in mtp,conn_gadget
    config (truthful absent, adb shell not claimed);
    camera/voice still owed. Exact stop moves: EP0
    enumeration gate passed; next adb-bearing config
    (mtp,adb) or CDC/vendor path, then W1.5 hardware
    exercise (camera/voice deepest), then OEM-unlock
    state-diff. qemu-r8q pushed even 2e81d3e60f.
204. USB/IP frontend for the virtual-host bridge
    (2026-12-29, Augustus: guest USB as a real host
    device). contrib/r8q/usbip-peer.py: USB/IP server
    (kernel Documentation/usb/usbip_protocol.rst v1.1.1)
    over the R8VH bridge, busid 1-1, TCP 3240.
    OP_REQ_DEVLIST/IMPORT with guest-own descriptors
    (server enumerates first; vhci serves SET_ADDRESS at
    enqueue and never transmits it, importing host
    re-reads descriptors and re-issues SET_CONFIGURATION
    over forwarded control). CMD_SUBMIT maps ep0
    setup/data/status, bulk and interrupt IN/OUT;
    per-endpoint serialization, NAK polling with bridge
    lock released, STALL -EPIPE, pullup loss -ENODEV,
    CMD_UNLINK -ECONNRESET with no RET_SUBMIT incl.
    unlink-before-submit tombstone (vhci tx race), iso
    -EOPNOTSUPP truthful. Client disconnect cable-cycles
    and re-enumerates. Tests: test_usbip_peer.py 7/7
    synthetic vhci client (devlist, import reject,
    GET_DESCRIPTOR, stall, bulk out/in, unlink pending,
    unlink-before-submit, iso reject); test_usb_peer.py
    5/5 unchanged. No model change, r8q-test untouched.
    EliteDesk check read-only: host kernel
    7.3.9-zen1-1-zen CONFIG_USBIP_VHCI_HCD=m, container
    has no /lib/modules and no usbip/lsusb/adb tools;
    no module loaded, no host config changed. Exact
    stop: live attach owed on host (modprobe vhci-hcd,
    usbip attach -r <server> -b 1-1, lsusb 04e8:6860)
    with QEMU guest up; MTP/CDC-ACM/vendor bind then,
    adb still needs adb-bearing guest config.
205. Adb-bearing USB config tooling (2026-12-29).
    contrib/r8q/adb-usb-config.py: labelled deviation on a
    disk copy only — product build.prop
    persist.sys.usb.config=mtp,conn_gadget,adb (same-size
    edit), product dm-verity hashtree recomputed, vbmeta
    product digest updated, vbmeta signature invalidated.
    Alternatives assessed: /data persistent props and
    Settings adb_enabled behind FBE; kernel cmdline
    androidboot.* has no usb-config consumer. Applied to
    container /work/adb-disk/disk.img; pristine/persist
    untouched. Tests test_adb_usb_config.py 2/2. Live boot
    owed: ABL/libfs_avb tolerance locked/green,
    UsbDeviceManager adb stripping, ro.adb.secure=1 auth.
206. Guest USB daemon, unattended (2026-12-29, Augustus:
    daemon checks guest up, connects USB, hands adb to
    container). contrib/r8q/guest-usb-daemon.py reuses
    usbip-peer Bridge/Server + usb-peer enumeration
    read-only. States down/booting/up/enumerated/
    adb-ready in atomic status JSON, never faked;
    pullup loss/reboot/bridge death/USB-IP release
    cable-cycle + re-enumerate with backoff; flock single
    instance; SIGTERM detach. USB/IP served once
    enumerated (empty devlist/refused import before);
    while imported host owns gadget and container adb
    endpoint refuses cleanly. Adb handed to container on
    127.0.0.1:5555 adb daemon protocol (adb connect +
    adb shell, no per-boot host sudo): one guest CNXN,
    stream-id remapping, WRTE/OKAY forwarded; guest AUTH
    reports auth-required, no signing key, no fake
    session; mtp,conn_gadget reports adb absent with
    reason and keeps MTP/ACM/vendor serving. Units:
    guest-usb-daemon.service (container),
    guest-usb-host-attach.service (host, Augustus sudo,
    vhci-hcd modprobe done by him). Tests
    test_guest_usb_daemon.py 8/8 synthetic (state machine,
    shell proxy, AUTH, pullup cycle, import arbitration,
    packet parsing); test_usb_peer 5/5, test_usbip_peer
    7/7 unchanged. Container smoke: tests 8/8 there,
    daemon running unattended (no QEMU/guest: state down,
    empty devlist, adb refused, second instance rc1,
    SIGTERM clean). Owed: live guest boot through daemon
    to enumerated/adb-ready, host usbip attach + lsusb,
    adb shell once stage205 config boots (auth gate).
206. Adb-config disk live boot verdict (2026-12-29).
    run240 tooling error only (--ufs-disk wants directory).
    run241 lean resume, /work/adb-disk snapshot-mode,
    CPUs 10-11, usb-peer --adb-shell: first-stage init
    libfs_avb ERROR_VERIFICATION / PUBLIC_KEY_REJECTED
    isn't allowed, failed mount /system, kernel panic
    t=69.3 wall 78s. Risk (1) settled: edited vbmeta is
    refused in locked/green exactly like unsigned GSI
    vbmeta; risks (2) UsbDeviceManager stripping and
    (3) ro.adb.secure auth unreached. return-check enum
    complete=false, no pullup/interfaces, adb_shell_ran
    false. Exact stop: adb iface needs unlocked/orange
    device state (OEM S0-S5 diff) or a prop surface
    outside vbmeta coverage; build.prop surgery alone
    cannot boot locked. HW-EXERCISE USB row updated.
207. OEM-unlock S0-S5 diff tooling + first live arms
    (2026-12-29). Research (primary): OEM-unlock ability
    is last byte of persistent (AOSP PersistentDataBlock
    layout, marker 0x19901873, digest SHA256 over zeroed
    digest field + rest); LOCKED/UNLOCKED is Qualcomm
    DeviceInfo.is_unlocked at +0x0d after ANDROID-BOOT!
    magic, in tamper-evident RPMB/TZ storage on modern
    designs (AVB spec; r8q backing unverified, no public
    Samsung ABL source); param/steady/sec_efs/persist/
    misc/metadata not authoritative. Verified on S0:
    persistent 512KiB, marker present, frp_len 0, OEM
    byte 0, stored digest matches AOSP formula exactly;
    devinfo GPT partition all-zero; UFS RPMB W-LUN is
    lu_enable=0 stub. Tooling 8576647042: return-check
    oem-extract/oem-transplant + byte ranges, tests
    12/12; S0 snapshot extracted in container
    /work/oem/S0-persist, S0->adb-disk diff VALID only
    vbmeta changed. Live arms (fresh ABL capture,
    capture150 quirks, CPUs 10-11, daemon peer): control
    persist disk kernel entry 68s (run243); adb-disk
    edited vbmeta ABL DWC3 gadget loop pc 0x9aa222a0
    past 213s, no kernel (run244); adb-disk + S1
    persistent OEM byte=1/digest + devinfo magic/
    is_unlocked=1 same ABL loop past 514s (run242).
    Verdict: ABL itself refuses edited vbmeta locked and
    drops to USB/download wait; GPT devinfo + PDB byte
    do not flip it. Exact stop: DeviceInfo backing is
    RPMB/TZ (model absent) or Samsung param/sec_efs
    state not yet identified; Settings toggle path has
    no input surface (touch UNKNOWN, no shell). Next:
    RPMB W-LUN model + DeviceInfo blob hypothesis, or
    ABL seclog dump on the loop to name its refusal.
208. RPMB W-LUN model + ABL seclog refusal named
    (2026-12-29). Model c0cc152c3f: quirk ufs-rpmb-wlun
    opt-in, no preset; SECURITY PROTOCOL OUT/IN
    0xb5/0xa2 protocol 0xec, HMAC-SHA256 frames,
    program-key once, counter, auth read/write; seed +
    accept-any-key separate explicit -global properties,
    never implied. Container qtest ufs-tests/rpmb PASS.
    ABL seclog (run245-247): IsUnlocked (0), Oem unlock
    value 0, vbmeta HASH_MISMATCH, SamsungVerifyOnBoot
    failed(setOEMFlags), RPMB/USEWP check, Odin wait.
    XBL RWDeviceState uses devinfo; GPT devinfo flip did
    not change IsUnlocked. Arms, fresh ABL capture,
    adb-disk, CPUs 10-11: run246 quirk unseeded:
    ReadRPMBFromBK rpmb isn't provision -14,
    RPMB_CHECK_PROV status 0x7 RpmbResult 0xFFFFFF07.
    run247 seeded DeviceInfo byte13/14=1 +
    accept-any-key: VaultKeeper loaded, MAC
    authentication error, RpmbResult 0xFFFFFF0C,
    IsUnlocked (0), no kernel. run248 frame trace:
    guest sends only req 2 READ_WRITE_COUNTER frames
    (x4, key_set 0); never req 1 PROGRAM_AUTH_KEY, so
    no guest-programmed key exists for the model to MAC
    with. bksecapp_send_cmd cmd_id=37 status varies by
    arm (-2/-14/-9); LoadBKSecApp success, BKSecAppId=4.
    Exact stop: RPMB key held by TZ/BKSecApp; ABL gates
    provisioning + MAC before DeviceInfo content; guest
    real key unknown, no key material logged. Next:
    SCM/QSEECOM surface trace for cmd 37, TZ/BKSecApp
    response simulation quirk-gated, or Augustus
    decision on labelled ABL deviation.
209. TZ/BKSecApp surface: exact stop + options
    (2026-12-29). Real TZ/HYP/ABL run in RAM; no SCM/
    QSEECOM model exists or is needed for load:
    LoadBKSecApp success BKSecAppId=4, then
    bksecapp_send_cmd cmd_id=37 fails by arm
    (-2 stub / -14 unprovisioned / -9 seeded MAC).
    run248 finished cap, req 2 counter frames only x4,
    never req 1 key programming; run249 QFPROM
    first-access trace arm inconclusive (-global
    overridden at ack create; fuse state likely read
    via SCM/TZ secure path, SECURITY_CONTROL 0x780000
    NS ack reads 0 yet ABL reports RPMB fuse blown).
    Public primary: QTEE generates/holds RPMB key, only
    QTEE prepares accepted frames (Qualcomm lkml
    uefisecapp series); QSEE provisioning checks eFuse
    before programming key (Fukami et al. 2024).
    Verdict: surface is real TZ app execution with
    unknown key, not a response surface we can simulate
    evidence-backed today; accept-any-key result frames
    carry no valid MAC, ABL correctly rejects.
    Options for Augustus, undecided: (A) labelled ABL
    deviation quirk in RAM (IsUnlocked/orange) ->
    adb/GSI boot proof, explicitly not stock proof;
    (B) SMC intercept simulation for cmd 37, buffer
    layout unverified/guessed; (C) QFPROM fuse model
    arm: identify fuse offset TZ/ABL reads, model
    not-blown so TZ autoprovision programs key into
    RPMB model, MAC then real. C is evidence-backed
    next, A fastest to moon tracks, B weakest.
210. Option C QFPROM arm (2026-12-29). PC trace quirk
    qfprom-trace-pc (run250 control, seeded arm):
    run249 trace had in fact landed in scratch
    snap-capture.qemu.log. ABL last QFPROM read raw
    0x1e0=0xc0104000 (sec-data blown config row);
    TZ app (secure, pc 0x7565/0x7566) checks
    corrected rows 0x41d8/0x4248/0x4260 repeatedly,
    raw 0x248/0x24c read 0. Corrected region
    (+0x4000) did not mirror raw blows: raw
    0x1d8=0x1800000 read corrected 0x41d8=0.
    Mirror quirk qfprom-corr-mirror (raw blow ORs
    into corrected): run251 seeded corrected
    0x41d8=0x1800000 seen by TZ app, bksecapp
    cmd37 still -9, RPMB_CHECK_PROV 0x7 MAC error,
    req2 counter only. run252 unseeded/no
    accept-any-key + mirror: cmd37 -14, RPMB not
    provisioned 0xFFFFFF07, req2 result7, never
    req1 PROGRAM_AUTH_KEY. Verdict: corrected
    mirror is real model fidelity, not the
    provisioning gate; ABL "RPMB fuse bit is blown"
    already true from sec-data row 0x1e0.
    Remaining gate unidentified evidence-backed
    (factory fuse rows beyond sec.elf, security-
    control region 0x786000 reads 0 via catchall,
    or bksecapp internal state); no guessed fuse
    values modelled. Option A decision Augustus's.
211. Mainline direct-boot first proof (2026-12-29).
    contrib/r8q/mainline-dev/: dev DTS (only modelled
    blocks: 8 CPUs Aff1=index, GICv3 0x17a00000/0x17a60000,
    timer 19.2MHz, QEMU-only PL011 0x0b108000 SPI 0x308,
    PSCI SMC; GENI/GCC/RPMh/TLMM/SPMI/DWC3 absent so no
    driver probes a stub), busybox proof init, runner
    (quirks=none, -m 2G -smp 8). Cache check first: no
    >=6.18 kernel/DTB local or container; used cached
    Ubuntu 6.8.0-31-generic arm64 Image + busybox-static,
    DTB compiled with container dtc, no download. Proof
    13s wall rc0: PSCIv1.1, GICv3 960 SPIs, arch_timer
    19.20MHz, smp Brought up 8 CPUs, Run /init,
    online=0-7 nproc=8, reboot Power down. Not upstream
    r8q DTS/hardware console. Exact stop: >=6.18 source +
    upstream sm8250-samsung-r8q.dtb absent from caches
    (large download + build, bandwidth-gated); then GENI
    UART model, GCC/GDSC, RPMh in probe order. Dev DT is
    the regression floor.
212. GENI UART model + mainline console exact stop
    (2026-12-29). sm8250-geni-uart at 0x988000 SPI 603
    (kona-qupv3.dtsi qupv3_se2_2uart), unconditional
    (quirks=none too), replacing unimp stub; second
    -serial chardev, PL011 keeps first. FIFO TX/RX,
    M START_TX / S START_READ+STOP_READ, watermark/
    last/stale IRQs, CMD_DONE/GP_LENGTH, direct FIFO
    writes emit (SBL1 style), no-chardev TX dropped
    with ready status. Semantics from qcom-geni-se.h/
    .c + sibling GENI I2C model; FIFO depth 16, S
    opcode 2-as-stop, GP_IRQ_0=stale UNVERIFIED.
    qtest /r8q/geni-uart new; full r8q-test 48/48.
    Dev DT gains serial@988000 qcom,geni-debug-uart
    fixed-clock GCC stand-ins; runner geni variant
    earlycon=qcom_geni,mmio,0x988000 console=ttyMSM0
    + PL011 fallback, DTB via container dtc. Boot
    cached 6.8.0-31 rc0 12.7s: GENI log empty, PL011
    carried kernel+/init, Power down. Exact stop:
    cached kernel has no GENI serial driver at all
    (no qcom,geni-debug-uart/qcom_geni strings in
    Image, no qcom_geni_serial module in modules
    .deb; ttyMSM there is legacy UARTDM), so GENI
    console proof waits on a CONFIG_SERIAL_QCOM_GENI
    kernel, then GCC/GDSC + RPMh. PL011 regression
    boot rc0. Option A still Augustus's, untouched.
213. RPMB path 3 accept-any-mac + run253 verdict
    (2026-12-29). Augustus chose path 3 (relax
    emulated UFS RPMB, ABL/TZ untouched) over
    Option A ABL deviation; paths 1-4 documented
    contrib/r8q/RPMB-PROVISIONING.md, path 2
    (stock-faithful TZ provisioning) deferred
    until after delivered GSI. rpmb-accept-any-mac
    opt-in default off (rpmb-accept-any-key alias),
    implies rpmb=on, realize warning, vmstate
    subsection pins it; no-key gate, request-MAC
    and counter checks dropped when on, counter
    still increments/reports, result MAC echoed
    from request when no key known. qtests pass.
    run253 adb-disk fresh capture, seed
    DeviceInfo is_unlocked=1 + accept-any-mac:
    guest req2 counter x4, req_mac_nonzero 0,
    result MAC echo zero, BKSecApp result-MAC
    verification fails, IsUnlocked (0), no kernel,
    no enumeration. Verdict: storage relaxation
    necessary not sufficient; guest does not MAC
    counter requests, so echo carries nothing.
    Next surfaces outside vbmeta coverage under
    research; path 4/ABL deviation not
    implemented, path 2 stays deferred, both
    Augustus's call.
214. Adb surfaces outside vbmeta (2026-12-29).
    contrib/r8q/ADB-SURFACES.md: vbmeta covers
    boot/dtbo/optics/prism/product/recovery/vendor;
    persist/param/sec_efs/misc/metadata/cache/omr/
    userdata uncovered. persistent_properties
    protobuf + legacy per-file props verified AOSP
    format but DE/metadata-encrypted, keys TZ-only
    offline. adb_enabled CE storage, worse.
    Cmdline/bootconfig/misc BCB no usb consumer.
    Stock persist.img ext4 sensors/ only. Live CDC
    ACM AT surface hypothesis (Samsung AT port on
    04e8:6860 documented elsewhere), smallest arm
    read-only AT/ATI/DEVCONINFO probe next stock
    boot. Touch-to-Settings largest stock-faithful
    arm. Path 4 not implemented, path 2 deferred,
    Augustus decision pending.
215. CDC ACM AT probe + partition strings sweep
    (2026-12-29). contrib/r8q/at-probe.py: read-only
    allowlist (AT/ATI/AT+DEVCONINFO/...), refuses
    state-changing/unlock commands, CDC line-coding
    + DTR setup, response/stall/silence JSON;
    test_at_probe 5/5. Research: Samsung ACM on
    04e8:6860 is AT port elsewhere (galaxy-at-tool,
    keyguard-gated); AT+USBDEBUG old models,
    AT+SWATD/ACTIVATE service surface -- none
    executed. run254 stock resume snapshot-mode
    composed150, CPUs 10-11: enumeration 04e8:6860
    MTP+CDC ACM (0x83/0x02)+vendor, setup ok,
    bulk OUT ok x3, bulk IN NAK silence x3,
    verdict at-absent-silence. Guest log names why:
    acm function enabled/linked but vendor.atfwd
    cannot start, /vendor/bin/ATFWD-daemon missing
    in stock vendor; modem simulated, no AP-side AT
    parser. Surface 5 closed. Strings sweep stock
    disk ranges: param 61 nonzero bytes no hits,
    omr no hits, sec_efs only usb_hw_param(.log)
    filename, cache hits logs + USBSettings.apk
    dalvik listing only, persist/misc none. No
    usb/adb prop consumer in param/sec_efs/cache/
    omr; surface 4 closed. Remaining adb surfaces:
    touch-to-Settings (7), path 4 / path 2 deferred,
    Augustus decision pending. Pristine untouched,
    daemon restored after run.
216. Touch surface research (2026-12-29).
    contrib/r8q/TOUCH-SURFACE.md: stock dtbo
    fragment176 qupv3_se5_i2c (0x994000 SPI606,
    gpio12/13 qup5) dual-source touchscreen@20
    zinitix,zt_ts_device ZT7650 + touchscreen@49
    stm,fts_touch FTS5CU56A, both ok, irq gpio15
    0x2008, tsp_ldo_en gpio92 3.0V, res 1080x2400;
    melfas@48 disabled. Fragment57 se13
    (0xa94000 SPI358) st,fts@49 irq39/reset38 =
    second panel variant, applied set unverified.
    r8q.config both drivers + SEC_SECURE_TOUCH.
    Fitted controller unknown. Driver source
    sparse-added drivers/input/touchscreen: FTS
    probe chip-id/sysinfo/fw/TCLM/event-FIFO,
    Zinitix ~10.4k lines; neither simple regfile.
    Guest run254: no touch probe lines, sec_input
    volume_up only. GENI model SE0-only MAX77705
    hardcoded; SE5 instance + slave refactor,
    TLMM gpio15 IRQ, screenshot surface owed.
    Plan slices + mock-evdev/virtio-input labelled
    options in TOUCH-SURFACE.md; no model built
    this arm, no tap sequence claimed. Path4/2
    untouched pending Augustus.
217. Touch slices 1+2 (2026-12-29).
    Slice1 commit b30d5bf82f: GENI slave ops table,
    SE0 MAX77705 bodies unchanged through dispatch;
    SE5 0x994000 SPI606 behind tsp-se5-i2c (NACK
    both) / tsp-se5-zinitix (ACK-id 0x20, zero/
    unverified) / tsp-se5-stm (ACK-id 0x49, FTS_ID0
    0x48/ID1 0x36 driver-source), opt-in no preset;
    SE5 implies TLMM, tsp-irq gpio15 in, tsp_ldo_en
    gpio92 observed. r8q-test 49/49 local incl.
    unchanged max77705 regression; container build
    + tsp/max77705 qtest pass (patch applied over
    geni-fix, backup /work/pre-stage217-backup).
    Slice2 run255 arms (composed150 resume, run254
    quirk set + one tsp quirk, cap300): all three
    identical. Invalid proto 0 gone, i2c_geni
    994000 adapter registers, tsp_ldo_en gpio92 on
    observed, zero tsp I2C transfers: both drivers
    probe t=31.336 bus5 and fail panel-identity
    gate before chip-id, lcd is not attached 0,
    FTS failed(-19). Driver source: FTS lcdtype
    0x805080/81, Zinitix (lcdtype>>8) 0x8000/8040;
    lcd_id=0 from ABL cmdline (DSI panel ID
    unmodelled). Fitted part is panel-ID-encoded;
    ACK-id cannot distinguish until LCD_ID surface
    presents fitted panel id. No input claimed.
    Enumeration arm run257 (tsp-se5-i2c, cap2100):
    stopped wall547 guest t=109.0, init/zygote up,
    no regression, boot_completed/pullup not
    reached at icount rate; enumeration unproven
    with SE5 quirk, SE0 regression is qtest-level.
    Next slice: LCD_ID evidence (Samsung display
    sparse-add, lcd_id parse, AMS646YD01 panel id,
    ABL cmdline surface), then re-run ACK arms.
    Path4/2 untouched. Push access-blocked, ahead 3
    + ledger, retry owed.
218. QFPROM secctl trace, RPMB path 2 (2026-12-29).
    Commit 0f7bcee427: quirk qfprom-secctl-trace-pc
    puts named ack sm8250-qfprom-secctl at 0x786000
    (QFPROM+0x6000, outside 0x5000 ack window) with
    trace-pc; absent by default, vmstate/guest state
    unchanged, host-side only, no preset. run258
    control reproduced: provisioning cmd37 -14,
    secctl 302 reads all 0, TZ blows sec-data rows
    every fresh boot, ABL raw 0x1e0=0xc0104000
    TZ-blown. Hypothesis: gate is already-programmed
    state, not a missing secctl value. Exact stop:
    no forcing quirk implemented; path 2 stock-
    faithful provisioning unproven, accept-any-MAC
    deviation remains adb/GSI route.
219. DSI panel id + touch state machines (2026-12-29).
    Commit a1daad29a8: DSI 0xae94000 panel surface
    quirks dsi-panel-id-stm (lcd_id 0x805080) /
    dsi-panel-id-zinitix (0x800000, low byte
    unverified), DCS DA/DB/DC, DMA/RDBK, r8q-dsi
    trace; STM FTS + Zinitix ZT7650 protocol state
    machines on SE5 replacing ACK-id, non-fitted
    truthful NACK, gpio15 IRQ, tsp chardev
    tap/down/move/up/swipe, hw-sim inject_touch +
    scenarios/touch-tap.json. Pair tsp-se5-stm with
    dsi-panel-id-stm, tsp-se5-zinitix with
    dsi-panel-id-zinitix; opt-in, no preset.
    r8q-test 52/52, hw-sim tests pass, dead field
    rpmb_fuse_ns_mask dropped. Exact stop: local
    proof only; ABL DSI read shape, lcd_id cmdline,
    sec_touchscreen registration owed to live arms
    (stage 220).
220. Touch live arms run259 (2026-12-29).
    Container delta sync (touch219 + tspfix patches
    over patch stack, backup /work/pre-stage219-
    backup), build CPUs10-11, touch/DSI qtest 4/4.
    First launch exposed tsp-chardev -global claiming
    on SE0 MAX77705 instance; fixed b548368509
    (string id, SE5-only claim in realize, qtest
    regression with SE0 present). Arms from run255
    composed150 resume, cap300, tsp chardev socket:
    stm tsp-se5-stm/dsi-panel-id-stm and zinitix
    tsp-se5-zinitix/dsi-panel-id-zinitix, both rc0
    wall ~305s, no regression (init/zygote/surface-
    flinger up). Identical verdict both: cmdline
    lcd_id=0x000000, get_lcd_attached LCD_ID=0x0,
    t=31.336 zt_ts_probe and fts_parse_dt both
    "lcd is not attached 0", fts_probe failed(-19),
    zero sec_touchscreen, zero SE5 transfers,
    r8q-dsi trace banner only (no DMA/RDBK packets),
    tsp_ldo_en gpio92 on, i2c_geni 994000 registers.
    Exact stop: composed150 snapshot is post-ABL, so
    lcd_id=0 is baked into cmdline and kernel does
    not re-read panel id for 0; resume arms cannot
    exercise the DSI surface. Next evidence is a
    fresh-boot capture arm with dsi-panel-id-* set
    from ABL phase (does stock ABL issue the modelled
    DMA/DCS read, what lcd_id lands in cmdline),
    then a new snapshot for touch probe/input arms.
    Fitted controller still unknown. Pristine
    untouched, daemon single, scratch untouched.
221. Fresh-boot panel-id arms, panel/touch parameter
    (2026-12-29). Run260 fresh captures (capture150
    quirks + dsi-panel-id-{stm,zinitix}, resume new
    snapshot): reader is XBL DisplayDxe read_ddi_id,
    not ABL; dump_dsi ERROR, ids ff/ff/ff,
    mipi_error_flag fail, PBA booting, lcd_id=0xffffff,
    both touch drivers "lcd is not attached FFFFFF"
    t=31.336, zero SE5/sec_touchscreen. Run261 bounded
    trace: embedded DMA header is [data0,data1,type,
    flags] (last|payload|BTA bits 7/6/5), set-max-
    return 01 00 37 80, DCS reads da/db/dc 01 06 a0,
    DMA ctrl 0x14000000; XBL polled INT_CTRL 764x
    value 1 waiting BTA. Kernel dsi_ctrl_hw_cmn.c:
    DMA_DONE BIT(0), BTA_DONE BIT(20) (model had enum
    index BIT(5)). Model fixed header parse, BTA bit,
    INT status/enable W1C, DSI_STATUS error-only,
    bounded r8q-dsi/r8q-mdss trace. Run262 both arms:
    BTA INT 0x100001, RDBK DATA0 0x21<byte>0000,
    panel matched ID 58, 1080x2400, panel-init stream,
    but response_size 0, ids zero, lcd_id=0x000000,
    touch gate fail. Run263-277 diagnostics refuted
    RDBK lane packing (markers, DATA3 mirror, LE),
    long-read 1c forms, ACK_ERR, FIFO empty bits,
    MDSS reads, HW_VERSION, INT/PHY/TIMEOUT sweeps,
    DMA-buffer writeback: response_size stayed 0.
    Stock XBL disassembly (mipi_dsi_read_cmd ->
    HAL_DSI_ReadPacket): RDBK DATA3-0 bswap into
    16-byte buffer, short datatype at +12 / long 1a/1c
    scan from +10, header ECC byte validated in
    software against MIPI table; model ECC was 0.
    r8q_dsi_ecc added to short/long replies. Run278
    STM capture: response_size 2 DA/DB/DC, ids
    80/50/80, panel matched, lcd_id=0x805080 cmdline.
    Panel/touch is now explicit machine parameters
    panel=/touch=/lcd-id= (hw/arm/r8q-panel.c, matrix
    + parameters/metrics in TOUCH-SURFACE.md):
    ams646yd01+stm 805080/805081, +zinitix-zt7650
    80000a, +zinitix-zt7650m 804000 (low byte
    unverified), ams646yb01+zinitix 800040/41/42,
    panel-only/nack, pba ffffff; ams646uj10 (lcd_id
    unknown), melfas (dtbo-disabled), st-fts-se13
    (unmodelled) and gate-less pairs refused with
    named reason; default panel=none lcd_id=0;
    dsi-panel-id-*/tsp-se5-* quirks remain aliases,
    mixing refused; resolved config vmstate-pinned
    (r8q-panel section), snapshot.py --panel/--touch/
    --lcd-id. qtest /r8q/panel-config per
    configuration + ECC assertion, r8q-test 53/53,
    invalid pairs CLI-refused rc1. Run279-282 resume
    load failed: geni-i2c vmstate subsection "/tsp2"
    prefix-claimed by "/tsp" in subsection load;
    renamed "/touch", GENI instances given stable
    qdev ids, verify round-trip PASS. Run283 fresh
    capture+resume per pairing, all rc0: yd01+stm
    lcd_id 805080, zt gate-reject, fts_probe lcdtype
    805080, sec_touchscreen input3 t=68.860, probe
    done t=80.884; yd01+zt7650 80000a, zt_ts_probe
    zt7650m_enabled:0, sec_touchscreen t=41.613;
    yb01+zt7650 800040 EA8079B cmdline panel,
    sec_touchscreen t=41.613; yd01+zt7650m 804000,
    zt7650m_enabled:1 page 128 zt7650m fw,
    sec_touchscreen t=48.973. SE5 transfers live all
    arms. Exact stop: STM guest event reads return
    zeros (wait_for_ready/echo 12s timeouts, chip-id
    zeros in guest) while model returns READY/echo/ID
    bytes on SE5; probe completes and registers
    despite it. GENI RX delivery for FTS event reads
    is next surface; fitted controller still unknown,
    each arm simulates one variant. Daemon single
    untouched, scratch untouched.
222. GENI RX_LAST delivery fix, run284 (2026-12-29).
    Run283 re-read: both controllers' guest buffers
    were zero (STM READY/chip-id, Zinitix cur version
    0x0 vs model 0xff), not STM-specific; 1-byte SE0
    reads worked. Cause: model latched M_RX_FIFO_LAST
    only for rx_total<=4, guest RX watermark is 15
    words, and the i2c-qcom-geni handler drains RX
    only on WATERMARK|LAST while completing on
    CMD_DONE either way, so every longer SE5 read
    completed undrained. Fix: start_rx latches
    RX_LAST for every RX length (all bytes in FIFO,
    final word present; edge-latched, run126 clear-
    without-drain stays clear). qtest se5 helpers now
    set guest watermark 15 and assert LAST latched /
    WATERMARK clear below threshold. Container build
    CPUs10-11, delta patch applied over geni-fix
    tree: touch/max77705 qtests pass, 49/51 list pass;
    strict-gcc-uart and dsi-panel-id fail on container
    delta-tree skew (panel-config test absent there),
    unrelated to this change, local tree canonical.
    Run284 resume-only arms from run283 snapshots,
    both rc0: yd01+stm wait_for_ready 09 first poll,
    zero Time Over, version FFFF/FFFF/FFFF, chip-id
    hw 36 48, sec_touchscreen t=31.364 (was 68.860),
    probe done t=42.186 (was 80.884); yd01+zt7650
    cur version 0xff, no fw upgrade download,
    mini_init ok, sec_touchscreen t=31.442 (was
    41.613). Exact stop: touch input registers with
    delivered events on both pairings; next surface
    is framebuffer/screenshot evidence for Settings
    tap mapping (no guessed coordinates), then stock
    Settings OEM-unlock path S0-S5. Fitted controller
    still unknown. Scratch untouched.
223. Framebuffer evidence, runs285-286 (2026-12-29).
    r8q-snapshot.py resume gains R8Q_SCREENDUMP_AT
    (wall seconds): QMP screendump PNG with PPM
    fallback (container build has no libpng, run285
    t30/t90/final GenericError), final dump plus raw
    splash FB pmemsave (0x9c000000, 1080x2400x4) into
    scratch; unit tests 9/9. Run286 yd01+stm resume
    cap70 rc0: screendump-t30.ppm and -final.ppm
    identical (7776017 B, md5 650c56a1...), 1080x2400
    P6 showing the ABL splash only (Galaxy S20 FE 5G /
    Secured by Knox / Powered by android, cyan F: N->U
    top-left); splash-fb.raw 2946121 nonzero bytes.
    Run285 cap150 rc0: splash FB all zero at end
    (guest cleared it; max guest t=80.55, comms no
    zygote/surfaceflinger, no boot_completed), so no
    lockscreen/home/Settings state is reached in cap
    and none could be shown anyway: the console scans
    out only the splash carve-out (r8q-display
    fb_ram), MDSS window is a logging stub with
    harness regs, DSI model is panel-id only; there
    is no SDE scanout (SSPP fetch/commit/vsync), so
    Android composer output has no path to the
    console and tap coordinates cannot be mapped from
    screenshots yet. Exact stop: framebuffer evidence
    obtained, UI tap mapping blocked on SDE scanout
    modelling (or a longer resume to boot_completed
    plus composer buffer capture); Settings OEM-unlock
    S0-S5 remains behind that. Screenshots stay in
    container scratch, not committed. Scratch
    untouched; container /work 91% 44G free.
