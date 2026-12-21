# Samsung kernel source as emulator spec

Augustus, 2026-12-20: reverse engineering proprietary bits is
the last resort. When stuck on a block, first find the
open-source driver/software for it and replicate the other
side's logic. The kernel is open source; Samsung publishes
it, and GitHub forks carry it.

## Reference fetched (2026-12-20)

- Samsung Open Source lists SM-G781B `G781BXXSIHYJ1` (our
  stock build, kernel 4.19.113) with
  `SM-G781B_13_Opensource.zip`:
  https://opensource.samsung.com/uploadSearch?searchValue=G781B
- Working copy (sparse, blobless, depth 1; 72 MB, storage
  discipline): `~/workspace/ingredients/samsung-sm8250-kernel`
  = LineageOS `android_kernel_samsung_sm8250` branch
  `lineage-22.2` at `94ec7aff498231c938b2d3aff4154b3d1417da9f`
  (Samsung 4.19 base + LineageOS merges; r8q's LineageOS
  kernel). Sparse paths: `drivers/scsi/ufs`, `drivers/spmi`,
  `drivers/clk/qcom`, `drivers/phy/qualcomm`,
  `drivers/soc/qcom`, `drivers/regulator`,
  `drivers/thermal/qcom`, `drivers/watchdog`,
  `drivers/crypto/msm`, `drivers/bluetooth`,
  `include/dt-bindings`, `arch/arm64/boot/dts/vendor`,
  `arch/arm64/configs`. Widen with `git sparse-checkout add`
  as new blocks block; do not full-clone.
- Caveat: LineageOS merges drift from stock HYJ1. Where a
  value matters exactly, cross-check the Samsung zip above
  or the stock DTB/log; label drift unverified.

## What it settled (stage 63)

- SPMI arbiter v5 (`drivers/spmi/spmi-pmic-arb.c`):
  `PMIC_ARB_VERSION_V5_MIN 0x50000000`; APID->PPID map read
  once at probe from core+0x900
  (`pmic_arb_read_apid_map_v5`), ownership from cnfg+0x700
  (`SPMI_OWNERSHIP_TABLE_REG`), write EE must equal
  `qcom,ee` (0) or writes are `-EPERM`
  ("disallowed SPMI write"); RW channel offset
  `0x10000*apid`, observer `0x10000*ee + 0x80*apid`;
  `fmt_cmd_v2 = opc<<27 | (addr&0xff)<<4 | bc&7`, opcodes
  EXT_WRITEL 0 / EXT_READL 1 / EXT_WRITE 2 / EXT_READ 13 /
  WRITE 14 / READ 15. The 0xb00 mapping-table tree is the
  v1 path only. DT (`arch/arm64/boot/dts/vendor/qcom/
  kona.dtsi` spmi@c440000): core 0xc440000/0x1100, chnls
  0xc600000, obsrvr 0xe600000, intr 0xe700000, cnfg
  0xc40a000/0x26000. Our cnfg falls in the catch-all
  (reads 0, so ownership write_ee=0=ee -- correct by
  accident, now documented; promote cnfg if a stage writes
  ownership and reads it back).
- Consequence for snapshots: the APID map is programmed by
  SBL1/TZ before kernel entry and read once by the kernel.
  Ack models without vmstate resumed at presets = empty
  map = every SPMI transaction `-ENODEV`. Stage 63 adds
  ack vmstate (regs/sparse + SPMI map/PMIC/PBS globals).
- GDSC (`drivers/clk/qcom/gdsc-regulator.c`, the stock
  driver; `gdsc.c` is the pm-domain variant): PWR_ON
  BIT(31), SW_COLLAPSE BIT(0), poll PWR_ON with
  `qcom,gds-timeout` (ufs_phy_gdsc: reg 0x177004,
  retain-regs, timeout 500, kona.dtsi). No
  `qcom,poll-cfg-gdscr` in stock DT; CFG_GDSCR (+4,
  POWER_UP_COMPLETE BIT(16) / POWER_DOWN_COMPLETE BIT(15),
  gdsc.c) is the mainline-guest surface modelled in
  stage 62.
- UFS (`drivers/scsi/ufs/ufs-qcom.c`): probe enables
  vdd-hba regulator (= ufs_phy_gdsc, kona.dtsi ufshc@1d84000
  / ufs_ice@1d90000), clocks, `phy_power_on`,
  reset assert/deassert, `ufs_qcom_power_up_sequence`.
  That guest sequence is what our GDSC/PHY/UFS models must
  serve; ufshcd success on stock is still unverified
  (secdbg flush pending).
- UFS identity/crypto (stage 65, same source): the ICE
  region failure was not a second claimant driver.
  `ufs_qcom_get_controller_revision` reads vendor
  `REG_UFS_HW_VERSION` (+0xe4, major<<28); ours read 0, so
  `hw_ver.major < 2` took the legacy path and ioremapped
  resource[1] (ufs_ice 0x1d90000) as `dev_ref_clk_ctrl_mmio`,
  and `ufshcd_crypto_qti_init_crypto` then failed
  `devm_ioremap_resource` -16.  Major 3 also selects
  QUNIPRO/QUNIPRO_CLK_GATING/SVS2 caps; major 2 would set
  `UFSHCD_QUIRK_BROKEN_UFS_HCI_VERSION` and report HCI 2.0.
  HCI `VER` (+0x08) must be a version the 4.19 driver knows
  (ufshci.h up to 3.0); generic QEMU 0x410 logged "invalid
  UFS version".  Crypto init is unconditional in
  `ufshcd_init` and `ufshcd_hba_init_crypto_qti_spec`
  returns -ENODEV unless CAP.CS (MASK_CRYPTO_SUPPORT) is
  set, then reads CCAP/CRYPTOCAP; `crypto_qti_init_crypto`
  (drivers/soc/qcom/crypto-qti-common.c) rejects ICE
  version major < 3 at ICE+0x08.  Modelled: HW_VERSION
  3.0.0, VER 0x210, CAP.CS, CCAP/CRYPTOCAP, vendor-reg
  storage, ICE window with version 3.1.0 -- minor/step and
  cap/keyslot counts labelled unverified in code.

## Rule going forward

Stuck -> Samsung/mainline driver source first, replicate
the hardware side, cite file+symbol in the model comment
and BOOTCHAIN-STATUS. Proprietary RE only when no
open-source implementation exists for that block.
