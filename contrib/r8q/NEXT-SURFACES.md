# r8q next surfaces beyond SMPS/DDR: research + implementation plan

Date: 2026-12-16. Base verified: branch `droidius-r8q`, HEAD
`81c910c` ("PMIC regulator map, scan log, devcfg count
nullification"), clean tree at research start. This file is the
deliverable: **docs only, no code**, so it cannot conflict with
the SMPS-creator or UFS-race tracks. No Samsung/Qualcomm/Apple
binaries; facts from mainline Linux, Omamobile (MIT / GPL DTS
facts only), U-Boot, and open EDK2 documentation.

## 0. Verified current state (from BOOTCHAIN-STATUS.md + code)

- PBL stub -> XBL_SEC EL3 -> SBL1 EL1 works; SBL1 through
  clock/RPMh/GCC/SPMI init, UFS `boot_flash_init`, devcfg, PM
  device init (834 `PM_SET_VAL` PASS).
- Exact stop: PM scan reaches slave1 periph `0x14` (first SMPS),
  devcfg count nullification installed, then hangs in/after SMPS
  creator `0x14829114` before next scan/creator SPMI read.
  Next surface there is allocator heap pools / creator assert;
  needs PC sample on a race-free run (UFS coldplug race kills
  some runs: `boot_sdcc_coldplug.c:326/315`, 3 SMCs/12 SCSI).
- DDR init, TZ/HYP/ABL/kernel/Android: **not run yet**.
- Current models (`hw/arm/sm8250.c`, ACK register files):
  GCC `0x00100000/0x1f0000` ones=bit30, self-clear bit0,
  bit31 only at `0x189004`; SPMI arbiter `0x0c440000/0x1100`,
  APID `0x0c600000/0x2000000`, EE `0x0e600000/0x100000` (+ee2
  `0x0e700000/0xa0000`), ones=1 status, PMIC regfile keyed
  (slave,periph,addr), PBS RAM periph `0x70`; RPMh
  `0x18200000/0x100000`, trigger `(off&0xfff)==0x28` sets
  bit29 at `off&~0xfff`. SRAM `0x14600000/0x300000` (IMEM
  inside it), TZ RAM `0x1c000000/0x800000`, DRAM
  `0x80000000` up to 8 GiB. **No SMEM, cmd-db, IMEM-cookie,
  DDR-controller, or AOP/QMP model exists yet** — DRAM is plain
  QEMU RAM, so SMEM/cmd-db addresses are just zeroed RAM today.

## 1. Address map for the next surfaces (DTB/mainline-verified)

| Block | Base | Size | Notes |
|---|---|---|---|
| GCC | `0x00100000` | `0x1f0000` | `qcom,gcc-sm8250` |
| SPMI arbiter cnfg | `0x0c440000` | `0x1100` | APID map at `+0x900` (v5) |
| SPMI APID (RW ch) | `0x0c600000` | `0x2000000` | ch stride `0x10000`, 512 ch |
| SPMI EE (obs ch) | `0x0e600000` | `0x100000` | ch stride `0x80` |
| AOP QMP mailbox | `0x0c300000` | `0x1000` | currently unimp stub |
| IMEM | `0x146bf000` | `0x1000` | inside SRAM RAM window; `qcom,sm8250-imem` |
| RPMh RSC apps | `0x18200000` | 3x`0x10000` | DRV0/1/2, SPI 3/4/5, tcs-offset `0xd00`, drv-id 2 |
| hyp region | `0x80000000` | `0x600000` | DRAM base; `hyp.mbn` load/entry `0x80000000/0x80040000` |
| xbl_aop region | `0x80603000` | `0x25d000` | SBL1 DRAM segs `0x80613000` etc. live here |
| cmd-db | `0x80860000` | `0x20000` | RPMh command DB (AOP-populated on HW) |
| XBL/UEFI log | `0x80880000` | `0x14000` | |
| SMEM | `0x80900000` | `0x200000` | `smem_mem`, no-map |
| removed/TZ carveout | `0x80b00000` | `0x6300000` | |
| ABL load | `0x9fa00000` | `0x220000` | EDK2 FD at `0x9fc00000/0x270000`, splash FB `0x9c000000/0x2300000` |
| TZ load | `0x14680000` entry | segs `0x1c018000..` | SRAM + TZ RAM |

## 2. DDR: nullify training, preserve every side effect

Principle (Augustus): hardware effect nullified in QEMU,
software-visible side effects preserved. QEMU RAM already *is*
trained DDR; the job is to let SBL1's DDR driver believe it
trained, while keeping everything downstream reads:

1. **Do not pre-zero or pre-fill DRAM carveouts.** SBL1/XBL
   writes SMEM, cmd-db is AOP's, IMEM cookies, boot log,
   RAM partition table. Any QEMU-side fabrication must happen
   only where the real writer is absent (AOP cmd-db, §5) and
   be labelled as such.
2. **Training-data partition**: `ddr` partition type GUID
   `20A0C19C-286A-42FA-9CE7-F64C3226A794` (already in
   `make-stock-luns.py`), zero-filled in current LUNs. On HW
   SBL1 reads cached training data from it (staged via IMEM)
   and writes it back after a full train. With zeros, expect
   either a full-train path (PHY register polling — the hang
   surface) or a checksum/magic reject then full train.
   Plan: first observe which; nullify at the poll, not by
   forging training data (format is opaque/proprietary).
3. **Poll surfaces to ACK** (promote from catch-all only when
   observed, log is the spec): DDR PHY/controller status,
   SHUB/LLCC (`0x09200000/0x1d0000`, broadcast
   `0x09600000/0x50000`; bit7 already ACKed at `0xff1044` /
   `0x88e7044`), GCC DDR clocks (CBCR semantics §4), RPMh
   DDR/CX/MX votes (§5), SPMI SMPS/LDO rails for DDR
   (already regfile-acked). Each ACK: writes stick, ready/
   lock/done bits read complete, error bits read clear.
4. **Side effects that must survive nullification**, checked
   after DDR stage passes, before TZ load:
   - IMEM cookie magic/version + `DdrTrainingCookie` (§3);
   - SMEM initialized, item 402 RAM partition table and
     item 603 DDR details populated by SBL1 itself (§3);
   - `ddr` partition write-back attempt (UFS write logged;
     snapshot drives discard it — fine, but log it);
   - CDT/platform ID in SMEM/IMEM (default CDT, Platform
     ID 8 today — DDR geometry must match the 8 GiB SKU or
     ABL/kernel memory map will disagree with `-m`).
5. **RAM-size consistency**: machine accepts `-m` < 8 GiB;
   stock chain assumes the SKU. For stock-boot runs pin
   `-m 8G` (current recipe) until 402 table is observed;
   then either assert equality or make the nullification
   report `machine->ram_size`. Do not let ABL build a memory
   map larger than QEMU RAM.

## 3. SMEM + IMEM contracts (what ABL actually consumes)

### SMEM (`0x80900000/0x200000`, SBL1-initialized)

Mainline `drivers/soc/qcom/smem.c` semantics:

- Allocate-only heap; global header at region start:
  `version[32]` (SBL version index 7; version 11 = global
  heap, **12 = global partition**, max item count set by
  bootloader), then TOC of 512 global entries (pre-v12).
- Private partitions via ptable 4 KiB from region end,
  magic `"$TOC"` (`0x24 0x54 0x4f 0x43`); partition header
  magic, host0/host1, cached/non-cached regions, private
  entries linked list; non-cached allocs grow from start,
  cached from end.
- Allocation lock: hwspinlock 3 (TCSR mutex) — if SBL1 or
  ABL polls it, TCSR window `0x01fc0000` ACK must read
  unlocked/acquirable. Watch for this; currently ones=0.
- **Item 402** `SMEM_USABLE_RAM_PARTITION_TABLE`: ABL/UEFI's
  memory-map source. Header: magic1 `0x9DA5E0A8`, magic2
  `0xAF9EC4E2`, version (>=2 current, 1 = v1, 0 = dead
  loop), num_partitions (<=32). Entry: name[16], start u64,
  length u64, attribute, category (SDRAM=14, IRAM=4,
  IMEM=5), domain, type (SYS_MEMORY=1; Apps/ToolsFv/Quest/
  Abl memory = pre-loaded/reserved), hw_info; v2+ adds
  highest_bank_bit u8, min_pasr_size u32, available_length
  u64 (usable; may be < length). UEFI: SysMemory+Sdram ->
  `EfiConventionalMemory`, others reserved.
- **Item 603** `SMEM_DDR_INFO_ID`: DDR details, **unversioned**
  struct (v3-v7 distinguished by size/heuristics in mainline
  `smem_dramc.c`): manufacturer_id, device_type (LPDDR4=6,
  LPDDR4X=7, LPDDR5=8), per-channel part details (rev1/rev2/
  width/density u16s, max 8 channels), freq plan (13 or 14
  entries {freq_khz u32, enabled u8}, num_ddr_freqs,
  clk_period_address), num_channels; v4+ adds num_ranks[8],
  highest_bank_addr_bit[8][2] (HBB, valid 13..19 — GPU/MDSS
  programming depends on it). Note 603 > 512: only possible
  under SMEM v12 global partition with bootloader-set max
  items — a useful fingerprint that SBL1 did full SMEM init.
- QEMU plan: **no SMEM model initially** — it is DRAM, SBL1
  writes it, ABL/kernel read it. Add only (a) a debug dump
  helper (monitor/HMP or `-d unimp` trigger) to verify
  402/603 after DDR, and (b) TCSR hwspinlock ACK if polled.
  Fabricating 402/603 in QEMU is the fallback only if DDR
  nullification bypasses the SBL1 code that writes them —
  then fabricate exactly: one SYS_MEMORY/SDRAM entry
  `0x80000000`+ram_size (available = length minus carveouts
  ABL must not allocate: hyp/xbl_aop/cmd-db/log/SMEM/removed/
  splash/ABL/FD), HBB consistent with 603.

### IMEM (`0x146bf000/0x1000`, inside SRAM RAM)

- Boot shared cookie (open EDK2 Qualcomm ABI doc; treat
  offsets as to-verify against stock behaviour): magic
  `0xC1F8DB40` +0x00, version `0x4` +0x04, EtbBufAddr +0x08,
  L2CacheDumpBuffAddr +0x10, pad +0x18, UefiRamDumpMagic
  +0x1c, **DdrTrainingCookie +0x20**, AbnormalResetOccurred
  +0x24, ResetStatusRegister +0x28, RpmSyncCookie +0x2c,
  DebugConfig +0x30, BootLogAddr +0x34 (u64, unaligned),
  BootLogSize +0x3c, BootFailCount +0x40, Sbl1ErrorType
  +0x44, UefiImageMagic +0x48, BootDeviceType +0x4c,
  BootDevtreeAddr +0x50, BootDevtreeSize +0x58, BootSetType
  +0x60. Append-only layout. DLOAD signals at IMEM+`0x748`
  (QSEE) and +`0xb20` (QHEE), magic `0x44554d50` ("DUMP").
- **Preserve, don't clear**: SRAM is plain RAM and PBL stub
  already writes shared data at `0x14600000`, page tables at
  `0x14610000`, pool globals `0x146abf64..`, SMMU mode
  `0x146ac118`. None collide with IMEM `0x146bf000`. Rule:
  QEMU must never zero IMEM on reset in stock-boot (warm-
  reset cookies: download mode, boot fail count, DDR
  training state are *inputs* to the next boot). If a
  download-mode/EDL or ramdump path is ever modelled, it is
  via these cookies, not a machine property.
- Verify step: dump IMEM after SBL1 DDR stage; confirm
  magic/version and that DdrTrainingCookie changed from its
  pre-DDR value. That delta is the training side effect to
  preserve if training itself is later stubbed in guest code.

## 4. GCC / SPMI ACK semantics (exact, mainline)

### GCC (`0x00100000/0x1f0000`)

- Branch CBCR: bit0 `CLK_ENABLE`; bit31 `CBCR_CLK_OFF`
  (1 = halted); bits30:28 `CBCR_NOC_FSM_STATUS`
  (2 = FSM ON); bit14/13 force-mem core/periph on, bit12
  force-mem periph off, bits11:8 wakeup, bits7:4 sleep.
  Enable-complete = CLK_OFF clear **or** FSM status == 2.
  Current model (ones=bit30) reads FSM=4, CLK_OFF=0: passes
  "wait until on", but a disable-wait (poll CLK_OFF set)
  would hang, and is_enabled readback is polluted by ones.
  Next iteration: stateful CBCR — on write bit0=1 clear
  bit31/set FSM=2; bit0=0 set bit31/FSM=0. Only for offsets
  observed as CBCRs; RCG cfg-update bit0 self-clears
  (current global self-clear bit0 is wrong for CBCR enable
  readback — split by register class when observed).
- PLL: alpha-PLL status lock bit (observed `0x189004`
  bit31). Keep per-register, never global ones=bit31
  (breaks CBCR halt polling, already known).
- GDSC: gdscr bit0 SW_COLLAPSE, bit31 PWR_ON status —
  expect in DDR/display power-up; ACK PWR_ON=1 when observed.

### SPMI arbiter v5 (current model is close; tighten decode)

- Cmd word (v2/v5 fmt): `(opc<<27) | ((addr&0xff)<<4) |
  (bc&0x7)`, bc = byte_count-1 (max 8). Opcodes:
  EXT_WRITEL=0, EXT_READL=1, EXT_WRITE=2, RESET=3, SLEEP=4,
  SHUTDOWN=5, WAKEUP=6, AUTHENTICATE=7, MSTR_READ=8,
  MSTR_WRITE=9, EXT_READ=13, WRITE=14, READ=15,
  ZERO_WRITE=16.
- **Gap in current model**: read decode tests bit27 only
  (= EXT_READL exactly, ok) but write decode tests bit26,
  which is not an opcode bit — EXT_WRITEL is opc 0, so a
  plain long write has bits31:27 = 0 and bit26 = 0 unless
  SBL1 sets it as a private flag. It works today, so SBL1
  evidently sets bit26; but ABL/kernel (mainline fmt) will
  not. Fix when touching: decode opc = val>>27, write if
  opc in {0,2,14,16}, read if opc in {1,13,15}, keep bit26
  path as legacy OR. Also bc is 3 bits (`val&0x7`), current
  `len=(val&0xf)+1` over-reads by one bit — harmless while
  SBL1 writes bc<8, fix with the opcode change.
- Channel regs: CMD +0x00, CONFIG +0x04, STATUS +0x08
  (bit0 DONE, bit1 FAILURE, bit2 DENIED, bit3 DROPPED),
  WDATA0/1 +0x10/+0x14, RDATA0/1 +0x18/+0x1c. RW channels
  stride `0x10000` (APID window), observer stride `0x80`
  (EE window). APID map table at cnfg+`0x900`, PPID =
  slave<<8|periph, ownership table cnfg+`0x700`.
  Current ones=1 gives DONE always, errors never: correct
  ACK shape. Preserve exact RDATA (already special-cased).
- PMIC regfile: unwritten reads 1 is a placeholder; as ABL/
  kernel arrive, preset only checked registers (PON, RTC,
  fuel gauge, charger MAX77705 is I2C not SPMI) from
  mainline/Omamobile facts, log every unpreset read.

## 5. RPMh / AOP / cmd-db

Mainline `rpmh-rsc.c` register map (per DRV, DRV stride
`0x10000`, TCS base = DRV + tcs-offset `0xd00`, TCS stride
672 = `0x2a0`, max 16 cmds/TCS, cmd stride 20):

- DRV: SOLVER_CONFIG +0x04, PRNT_CHLD_CONFIG +0x0c
  (num TCS in low 6 bits).
- Common (tcs_base): IRQ_ENABLE +0x00, IRQ_STATUS +0x04
  (write-1-to-clear, one bit per TCS).
- Per TCS: CMD_WAIT_FOR_CMPL +0x10 (bit per cmd),
  CONTROL +0x14 (bit0 trigger), STATUS +0x18
  (**0 = busy**, nonzero = idle/complete), CMD_ENABLE +0x1c
  (bit per cmd).
- Per cmd: MSGID +0x30, ADDR +0x34, DATA +0x38,
  STATUS +0x3c, RESP_DATA +0x40.
- SM8250 apps RSC: DRVs `0x18200000/0x18210000/0x18220000`,
  SPI 3/4/5, drv-id 2 (apps), tcs-config ACTIVE 2 /
  SLEEP 3 / WAKE 3 / CONTROL 0 (SM8350 sibling values;
  verify SM8250/Omamobile DTS before hard-coding counts).

**Gap in current model**: trigger decode `(off&0xfff)==0x28`
+ bit29 at page base does not match this map (CONTROL is
TCS+0x14; TCS0 CONTROL = `0x18220d14` for DRV2). It passes
SBL1 today, so SBL1 either uses a different RSC instance/
offset convention or polls the bit29 location for another
reason — observed poll was `0x18280000`, outside the apps
RSC DRVs entirely (possibly a second RSC, e.g. display/AOP
side, or SBL1's own TCS abstraction). Do not "fix" blind:
next RPMh patch logs (addr,val) for every write in
`0x18200000..0x18300000` during a race-free run, maps them
onto DRV/TCS/cmd fields, then implements: CONTROL bit0 ->
complete synchronously: STATUS nonzero, IRQ_STATUS bit set
(+ SPI 3/4/5 pulse if IRQ_ENABLE), RESP_DATA = DATA for
read-type MSGIDs, log vote (addr,data) decoded via cmd-db.
Keep the legacy bit29 ack until SBL1 is re-verified without
it.

cmd-db (`0x80860000/0x20000`, AOP-populated on HW, zeroed
RAM today): header version u32, magic bytes
`db 30 03 0c`, 8x rsc_hdr {slv_id, header_offset,
data_offset, cnt, version, reserved[3]} (u16s), checksum,
reserved; entry {id[8], priority[2] u32, addr u32, len u16,
offset u16}; slave id = addr bits19:16, VRM addr =
bits19:4. If SBL1/ABL/kernel cmd_db lookup fails on zeroed
DB, fabricate a minimal DB in QEMU **only** for resource
IDs actually queried (log misses), with plausible VRM
addresses — votes are logged/acked anyway, so DB content
only needs internal consistency. AOP QMP mailbox
`0x0c300000`: expect ABL/kernel AOP messages (DDR freq,
display); ACK with response-ready semantics when observed,
never run `aop.mbn`.

## 6. TZ / HYP / ABL requirements, in order

1. **Image load/auth**: SBL1 loads tz/hyp/abl/aop/devcfg/
   cmnlib/keymaster etc. from UFS LUN3 by type GUID (builder
   already emits GUIDs), authenticates via XBL_SEC SMCs.
   Surfaces: boot_elf_loader auth (already: patching SBL1
   before auth breaks, error 1000034 — any guest-code
   nullification must install post-auth, like the devcfg
   count stub), QFPROM reads 0 (unfused), PRNG, QCE.
   Expect first failure = auth of a segment whose hash
   covers something QEMU changed, or a missing SMC service.
2. **TZ (`tz.mbn`, entry `0x14680000`, segs `0x1c018000+`)**:
   EL3 monitor + S-EL1 TEE. Needs: GIC security extensions
   (on in stock-boot), SMMU/xPU ACKs (present), SPMI APID
   ownership programming, IMEM DLOAD offset, RPMB/keymaster
   SMCs later. QEMU: plain RAM for TZ regions is fine
   (no xPU enforcement); watch SMC IDs SBL1/ABL issue and
   log unhandled ones via guest error path, not QEMU traps.
3. **HYP (`hyp.mbn`, `0x80000000`, entry `0x80040000`)**:
   NS EL2 QHEE. Needs EL2 present (stock-boot sets it),
   stage-2/IOMMU ACKs, HVC from ABL/kernel. If hyp blocks,
   fallback is the documented stub strategy (enter ABL at
   NS EL1, no EL2) — but that changes the chain; only as a
   labelled bring-up fork, not silently.
4. **ABL (`abl.elf` `0x9fa00000`, EDK2 FD `0x9fc00000`)**:
   NS EL1 UEFI + LinuxLoader. Consumes: SMEM 402 (memory
   map/HOBs), IMEM cookie (boot device, devtree addr/size,
   boot set), DDR details 603, UFS DXE (same UFS model;
   ABL fastboot/Odin over DWC3 gadget `0x0a600000` — stub),
   GOP/cont-splash FB `0x9c000000`, SPMI PON/keys, TLMM
   `0x0f000000` GPIO, GENI UART `0x988000` (console; model
   as chardev-backed GENI UART when ABL output is needed —
   SBL1 UART writes at `0x00a90000+0x700` already decode
   from unimp log), AVB vbmeta verify, RPMB rollback
   (UFS RPMB LU currently INQUIRY-only — expect a stop
   here), misc BCB, dtbo overlay, kernel+ramdisk+DTB load,
   ExitBootServices, kernel NS EL1 x0=DTB.
5. **Kernel/Android**: PSCI CPU_ON via real TZ, RPMh TCS
   (mainline-format, §5), SCM/QSEECom, PIL PAS SMCs,
   SMEM/GLINK/IPCC `0x00408000`, UFS ICE `0x1d90000` FBE.
   Each is an ACK-until-observed surface; Android FBE
   partitions are zero-filled (per-device provisioned) and
   may need Augustus-supplied plain images — not a boot-
   chain blocker until userdata mount.

## 7. Patch split (non-conflicting, in landing order)

All after SMPS creator stop is passed; each independently
revertible, qtest first where register semantics are exact:

1. `docs: next-surfaces plan` — this file. (No code.)
2. `hw/arm: SPMI opcode/bc decode` — opc>>27 + bc&0x7,
   legacy bit26 OR kept; qtest: EXT_WRITEL/EXT_READL round
   trip on APID/EE channels, STATUS DONE-only.
3. `hw/arm: RPMh TCS model` — log-first run, then DRV/TCS/
   cmd semantics §5 + IRQ; legacy bit29 ack retained behind
   observation; qtest: trigger TCS0 DRV2, STATUS/IRQ_STATUS.
4. `hw/arm: GCC CBCR state` — enable/disable FSM transitions
   for observed CBCR offsets, split RCG self-clear; qtest.
5. `hw/arm: DDR ACK windows` — only blocks observed polling
   in first DDR run (PHY/SHUB/GDSC), ones-mask per block,
   each with observed-address comment like existing ACKs.
6. `contrib/r8q: SMEM/IMEM dump helper` — host-side script
   parsing a RAM dump / monitor `xp` output: SMEM header,
   402 table, 603 details, IMEM cookie; no guest change.
7. `hw/arm: cmd-db fabrication` — only if lookup misses are
   observed; minimal DB for queried IDs, labelled fabricated.
8. GENI UART chardev model, TLMM sparse ACK, DWC3 gadget
   stub, UFS RPMB data path — ABL-stage, separate tracks.

Explicitly not now: running AOP firmware, xPU enforcement,
real DDR training, forging training data or auth, clearing
IMEM/SMEM between stages, pushing anything.

## 8. Sources

- Local: `contrib/r8q/BOOTCHAIN-STATUS.md`,
  `docs/system/arm/r8q-design-notes.md`, `hw/arm/sm8250.c`,
  `hw/arm/r8q.c`, `include/hw/arm/sm8250.h` (HEAD `81c910c`).
- SMEM 402 / IMEM cookie ABI:
  https://github.com/vishalo/edk2-platforms/blob/HEAD/Platform/Qualcomm/QualcommMinPlatformPkg/README.md
  (open EDK2 doc; offsets to verify against stock runs).
- SMEM 603 DDR details (mainline series, v3-v7):
  https://lore.kernel.org/lkml/qdip4rtk2zusxkdlui4ujnybsh7jfqk25tazx477tueytp6cbm@dom2fduk2r6z/T/
- SMEM heap semantics: mainline `drivers/soc/qcom/smem.c`
  (version 12 global partition, "$TOC" ptable, hwspinlock 3).
- RPMh RSC binding/map:
  https://www.kernel.org/doc/Documentation/devicetree/bindings/soc/qcom/rpmh-rsc.txt
  and mainline `drivers/soc/qcom/rpmh-rsc.c` (TCS stride 672,
  CONTROL +0x14, STATUS +0x18, cmd +0x30 stride 20).
- cmd-db format: mainline `drivers/soc/qcom/cmd-db.c`
  (magic `db 30 03 0c`, entry/rsc headers).
- SPMI arbiter: mainline `drivers/spmi/spmi-pmic-arb.c`
  (fmt_cmd opc<<27, status bits, v5 channel strides,
  APID map +0x900).
- GCC CBCR: mainline `drivers/clk/qcom/clk-branch.h`
  (CBCR_CLK_OFF bit31, FSM bits30:28, ON=2).
- IMEM binding: https://www.kernel.org/doc/Documentation/devicetree/bindings/sram/qcom,imem.yaml
  (`qcom,sm8250-imem`, example `0x146bf000/0x1000`).
- DDR training partition GUID:
  https://dragonwingdocs.qualcomm.com/archives/2.1/Key-Documents/Software-Release-Notes/partition-table
  (`ddr_a` = `20A0C19C-286A-42FA-9CE7-F64C3226A794`).
- Omamobile r8q (in-review community port, DTS facts only):
  https://github.com/derekross/omamobile ,
  https://omamobile.org/devices/
