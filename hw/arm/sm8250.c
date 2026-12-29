/*
 * Qualcomm SM8250 (kona) SoC, as fitted to the Samsung Galaxy
 * S20 FE 5G (SM-G781B, "r8q").
 *
 * This is a pragmatic development model, not a cycle- or
 * register-accurate SM8250: the CPUs, GICv3, architected timer
 * and UFS host are real; every other major block from the
 * DTB-verified memory map (docs/system/arm/r8q-design-notes.md)
 * is an unimplemented-device stub so guest accesses log with
 * "-d unimp" instead of aborting.  The stock PBL/XBL/TZ/HYP
 * boot chain is stubbed out entirely: the board enters the
 * kernel (or, later, EDK2/ABL) directly at Non-secure EL1 and
 * QEMU's PSCI SMC emulation stands in for the secure monitor.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "hw/arm/bsa.h"
#include "hw/arm/sm8250.h"
#include "hw/arm/sm8250-mhi.h"
#include "hw/arm/sm8250-cci.h"
#include "hw/arm/sm8250-geni-i2c.h"
#include "hw/arm/r8q-panel.h"
#include "hw/arm/sm8250-geni-uart.h"
#include "hw/char/pl011.h"
#include "hw/core/boards.h"
#include "hw/core/qdev-properties.h"
#include "monitor/qdev.h"
#include "hw/misc/r8q-strict.h"
#include "hw/quirks.h"
#include "hw/misc/unimp.h"
#include "crypto/hash.h"
#include "qemu/log.h"
#include "qemu/timer.h"
#include "chardev/char-fe.h"
#include "hw/virtio/virtio-mmio.h"
#include "qapi/error.h"
#include "qemu/error-report.h"
#include "qobject/qlist.h"
#include "system/address-spaces.h"
#include "system/physmem.h"
#include "system/reset.h"
#include "system/system.h"
#include "target/arm/cpu-qom.h"
#include "target/arm/cpu.h"
#include "exec/cpu-common.h"
#include "migration/qemu-file-types.h"
#include "migration/vmstate.h"

/*
 * CNTFRQ under the labelled dilation quirks: stock 19.2 MHz,
 * virtual-time-dilation halves it, -8x/-16x/-32x divide by
 * eight/sixteen/thirty-two so slow hosts get that many times the instructions per guest
 * second (softdog window, stage 93).  Guest-visible; stock
 * timeouts are never patched.
 */
static uint32_t sm8250_cntfrq(void)
{
    if (quirks_enabled("virtual-time-dilation-32x")) {
        return 600000U;
    }
    if (quirks_enabled("virtual-time-dilation-16x")) {
        return 1200000U;
    }
    if (quirks_enabled("virtual-time-dilation-8x")) {
        return 2400000U;
    }
    return quirks_enabled("virtual-time-dilation") ?
           9600000U : 19200000U;
}

/*
 * Unimplemented SM8250 blocks.  Base/size are DTB-verified
 * (r8q-design-notes.md section 3) unless noted.  Promote a
 * block to a real model only when a boot stage or driver
 * actually blocks on it; until then the log is the spec.
 */
static const struct {
    hwaddr base;
    hwaddr size;
    const char *name;
} sm8250_unimp[] = {
    /* Clocks / power / pin control */
    { 0x0f000000, 0x1000000, "sm8250-tlmm" },
    /* APSS PDC 0x0b200000 (incl. OS DRV 0x0b220000) is an
     * ACK model below. */
    /* LLCC 0x09200000 is an ACK model below. */
    /* LLCC broadcast 0x09600000 is an ACK model below. */
    /* CAMCC/VIDEOCC/NPUCC are ACK models below. */
    /* GPUCC 0x03d90000 is an ACK model below. */
    /* DISPCC 0x0af00000 is an ACK model below. */
    /* Security / boot state */
    /* IMEM is inside the SRAM RAM window, see sm8250.h */
    { 0x17c10000, 0x1000, "sm8250-watchdog" },
    /* Inter-processor / remoteproc plumbing (SLPI, modem, ...) */
    { 0x00408000, 0x1000, "sm8250-ipcc" },
    /* GENI/QUP serial engines: serial0 console UART SE at
     * 0x988000 is a real model below (sm8250-geni-uart). */
    /* QUPV3 wrappers 0x8c0000/0x9c0000/0xac0000 are ACK
     * models with first-touch trace (stage 109). */
    /* Storage / USB */
    { 0x08804000, 0x1000, "sm8250-sdhci" },
    { 0x0a600000, 0x100000, "sm8250-usb0-dwc3" },
    { 0x0a800000, 0x100000, "sm8250-usb1-dwc3" },
    { 0x01d90000, 0x8000, "sm8250-ufs-ice" },
    /* Display / GPU / camera-adjacent */
    { 0x0ae00000, 0x84208, "sm8250-mdss" }, /* incl. DSI ctrl/PHY */
    { 0x03d00000, 0x40000, "sm8250-kgsl-gpu" },
    { 0x03da0000, 0x10000, "sm8250-gpu-smmu" },
    /* IOMMU / crypto / modem data path */
    { 0x01de0000, 0x20000, "sm8250-qce" },
    { 0x01e00000, 0x10000, "sm8250-ipa" }, /* nominal window */
    /* PCIe: controller+PHY merged into one 0x8000 stub each.
     * r8q hangs QCA6390 Wi-Fi/BT and the SDX55 modem (MHI)
     * off these; config windows are nominal 16 MiB stubs. */
    { 0x01c00000, 0x8000, "sm8250-pcie0" },
    { 0x01c08000, 0x8000, "sm8250-pcie1" },
    { 0x01c10000, 0x8000, "sm8250-pcie2" },
    { 0x40000000, 0x1000000, "sm8250-pcie1-config" },
    { 0x60000000, 0x1000000, "sm8250-pcie0-config" },
    { 0x64000000, 0x1000000, "sm8250-pcie2-config" },
};


/*
 * ACK register-file model for SM8250 blocks the stock boot chain
 * polls: writes are stored, reads return the stored value ORed
 * with a per-block "ones" mask (status/lock/ready bits that read
 * as complete).  This is deliberately not register-accurate; each
 * block promoted here was observed blocking XBL_SEC/SBL1/TZ/ABL
 * or the kernel, and the mask records exactly the bits that
 * stage polls.  Accesses log under LOG_UNIMP like the stubs.
 *
 * PRNG (0x791000, observed in XBL_SEC): +0x100 config (0xcccc),
 * +0x104 enable (2), +0x04 status bit0 = data ready, +0x00 data.
 * Modelled with a deterministic xorshift so runs reproduce; this
 * is NOT a source of real entropy for keys.
 */
#define TYPE_SM8250_ACK "sm8250-ack"
OBJECT_DECLARE_SIMPLE_TYPE(Sm8250AckState, SM8250_ACK)

struct Sm8250AckState {
    SysBusDevice parent_obj;
    MemoryRegion iomem;
    uint32_t *regs;
    GHashTable *sparse; /* register file for catch-all windows */
    uint32_t size;
    uint32_t ones;
    uint32_t prng_state;
    bool is_prng;
    bool smmu_idr;
    bool is_xpu;
    bool tlmm_xpu; /* xPU sharing the TLMM base, see ack ops */
    uint32_t xpu_regions;
    uint32_t xpu_type;
    uint32_t xpu_mode;
    bool tz_smmu;
    bool hyp_smmu;
    uint32_t numsmrg;
    uint32_t numpagendxb;
    uint32_t numcb;
    bool is_timer;
    bool self_clear_bit0;
    bool is_rpmh;
    qemu_irq irq[3]; /* RPMh drv0/1/2 completion, SPI 3/4/5; GPU uses [0] */
    /* Last RPMh resource values, for CMD_RESP_DATA reads. */
    uint32_t rpmh_addr[1024];
    uint32_t rpmh_data[1024];
    bool is_gcc;
    bool is_spmi_ee;
    bool is_spmi_apid;
    bool is_spmi_arbiter;
    char *name;
    uint64_t ack_base;
    GByteArray *ce_input; /* cryptobam producer data (hash) */
    uint32_t ce_state[8]; /* SHA-256 state from IV cmd regs */
    uint64_t ce_state64[8]; /* SHA-384/512 state, IV +0x310.. */
    uint32_t ce_config;   /* CE +0x300 config (bit17 first, bit16 last) */
    uint64_t ce_total;    /* producer bytes this hash */
    uint32_t vm_nregs;    /* vmstate: regs[] length (0 = sparse) */
    uint32_t vm_custom;   /* vmstate: sparse + SPMI globals anchor */
    uint64_t cp_save_addr; /* CP preemption record (stage 82) */
    /* MMIO profile (R8Q_MMIO_PROFILE=1): host-side only,
     * never guest-visible, not in vmstate. */
    uint64_t prof_reads;
    uint64_t prof_writes;
    GHashTable *prof_offsets; /* offset<<1|write -> count */
    bool is_catchall; /* name == sm8250-mmio-ack, cached */
    /* First-touch trace (GCC/QUPV3 probe gates, stage 109):
     * host-side only, not migrated, so capture and resume
     * first touches are distinguishable in their logs. */
    bool trace_first;
    bool trace_pc;
    bool corr_mirror;
    uint64_t *trace_rd;
    uint64_t *trace_wr;
};

/*
 * Strict validation for the GCC/SPMI ACK stubs (spec sections
 * 4.2/4.3): observation only in warn mode; the one guest-visible
 * effect is explicit error injection (gcc:pll-nolock clears the
 * PLL lock bit on the injected read).  Other ACK blocks are not
 * checked yet.
 */
/*
 * SPMI arbiter v5 interrupt accumulation (mainline
 * spmi-pmic-arb.c ver_ops v5): per-APID ACC_ENABLE at
 * wr_base+0x100+apid*0x10000, IRQ_STATUS +0x104,
 * IRQ_CLEAR +0x108; owner bitmap at intr+ee*0x10000+
 * word*4.  Parent line is PDC irq1 -> GIC SPI 481
 * (stock DTB spmi interrupts-extended <pdc 1 4>,
 * qcom,pdc-ranges first tuple pdc0->gic480 count94).
 * Behind spmi-arbiter-irq: without it status/owner read
 * as before and no line is ever asserted.
 */
static uint8_t sm8250_spmi_acc_enable[512];
static uint8_t sm8250_spmi_irq_status[512];

static const char *sm8250_ack_strict_kind(Sm8250AckState *s)
{
    if (s->is_gcc) {
        return "gcc";
    }
    if (s->is_spmi_arbiter) {
        return "spmi-arbiter";
    }
    if (s->is_spmi_apid) {
        return "spmi-apid";
    }
    if (s->is_spmi_ee) {
        return "spmi-ee";
    }
    return NULL;
}


/*
 * AOP DALCFG blob construction (AOP CPU not emulated).
 *
 * TZ DAL init (0x1c09d474) gets its config pointer from the
 * AOP shared mailbox word at 0x0c3f000c (provider
 * 0x1c09d5b8) and validates blob[0] == 1,
 * blob[4] == 0x0c0330db; lookup 0x1c09cf80 walks up to
 * eight 16-byte header slots {+8 type, +0xa data offset,
 * +0xc end offset, +0xe property count, +0x10 version} with
 * 24-byte property entries at blob + 0xa6 + offset - 0x16.
 * Reading the mailbox as zero made every property lookup
 * fail, so "mx.lvl" (0x1c0ab598) read 0 and TZ err_fatal'd.
 *
 * On hardware the AOP firmware builds this blob itself:
 * DAL init (aop.mbn 0x80819fec) zeroes a 0x2000 heap at
 * AOP-view DRAM 0x80860000, writes version/magic, then
 * registers
 * three property tables (0x8081a06c -> 0x80819ee0) copied
 * from its DRAM data segment.  The descriptors below are
 * that registration, decoded from stock aop.mbn
 * (AOP.HO.2.0-319108): {type, count, entries, tail, tail
 * size}.  Property values are copied from the guest-loaded
 * AOP tables in DRAM, never invented; if the expected
 * "mx.lvl" entry is not where the stock layout puts it,
 * no blob is published and the mailbox reads zero, as
 * before.  Guest writes to the mailbox take over.
 *
 * The blob is published at the AOP heap address
 * 0x80860000 itself.  An earlier SMEM alias (0x80960000,
 * from when 0x80860000 faulted in DAL init validation
 * before the stage-29 icbcfg containment fix) made TZ
 * AC init (0x1c0c6fb0) see a mailbox pointer != its
 * static AOP region {0x80860000, 0x20000} and rewrite
 * that read-only region to {0x861df000, 0x20000}, inside
 * the OEM PIL secure region {0x82400000, 0x6000000};
 * the PIL access check then failed for every VMID and
 * TZ init dead-looped with error 0x300041.  With the
 * heap address published, DAL init dereferences it
 * fine and PIL init passes (gdb-verified).
 */
#define R8Q_AOP_DALCFG_BLOB 0x80860000U
#define R8Q_AOP_DALCFG_MAGIC 0x0c0330dbU

static bool r8q_aop_dalcfg_build(void)
{
    static const struct {
        uint16_t type;
        uint16_t count;
        uint32_t entries;
        uint32_t tail;
        uint16_t tail_size;
        uint16_t version;
    } tables[] = {
        /*
         * Slot version is the register function's r1
         * (aop.mbn 0x80819ee0, strh r1, [slot, #0x10]);
         * the type 3/3/5 registration callers
         * (0x8081a06c) pass 0x1000 for all three.
         */
        { 3, 0x16, 0x808005e0U, 0x808004a0U, 0x140, 0x1000 },
        { 3, 0x0a, 0x80800808U, 0x808007f0U, 0x014, 0x1000 },
        /*
         * Type 5 (BCM) aux tail is at the DRAM segment
         * base 0x80800000, immediately before the entries
         * (stock AOP descriptors {count, tail_size, tail,
         * entries} in SRAM: {37, 0x128, 0x80800000,
         * 0x80800128}, {22, 0x140, 0x808004a0,
         * 0x808005e0}, {10, 0x14, 0x808007f0,
         * 0x80800808}).  Copying the entries as their own
         * aux data (stages 25-57) gave every BCM resource
         * garbage aux words (name/priority instead of
         * max-freq/width); kernel msm_bus commit then
         * faulted writing read-only memory at 272 s in
         * arm_smmu_power_on (probe200).
         */
        { 5, 0x25, 0x80800128U, 0x80800000U, 0x128, 0x1000 },
    };
    uint8_t blob[0x2000];
    uint8_t name[8];
    uint32_t data = 0x90; /* (blob + 0x97) & ~7, per AOP init */
    unsigned i;

    /* "mx.lvl" is entry 2 of the first table in stock aop.mbn. */
    if (address_space_read(&address_space_memory,
                           tables[0].entries + 2 * 24,
                           MEMTXATTRS_UNSPECIFIED, name, sizeof(name)) ||
        memcmp(name, "mx.lvl\0\0", sizeof(name))) {
        return false;
    }
    memset(blob, 0, sizeof(blob));
    stl_le_p(blob, 1);
    stl_le_p(blob + 4, R8Q_AOP_DALCFG_MAGIC);
    for (i = 0; i < ARRAY_SIZE(tables); i++) {
        uint32_t entries_size = tables[i].count * 24U;
        uint32_t total = (entries_size | 7U) + tables[i].tail_size;

        total &= ~7U;
        if (data + total > sizeof(blob) ||
            address_space_read(&address_space_memory,
                               tables[i].entries,
                               MEMTXATTRS_UNSPECIFIED,
                               blob + data, entries_size) ||
            address_space_read(&address_space_memory, tables[i].tail,
                               MEMTXATTRS_UNSPECIFIED,
                               blob + data + entries_size,
                               tables[i].tail_size)) {
            return false;
        }
        stw_le_p(blob + i * 16 + 8, tables[i].type);
        stw_le_p(blob + i * 16 + 0xa, data - 0x90);
        stw_le_p(blob + i * 16 + 0xc, data - 0x90 + entries_size);
        stw_le_p(blob + i * 16 + 0xe, tables[i].count);
        stw_le_p(blob + i * 16 + 0x10, tables[i].version);
        data += total;
    }
    /*
     * Fourth table, type 4: CMD-DB/VRM resources.  On
     * hardware AOP registers these dynamically (DALCFG
     * add-property aop.mbn 0xb005b6c via 0xb0145a4,
     * entry {name[8], value, 0, value, size=4,
     * tail offset}, 4-byte tail whose first byte is
     * the resource type).  Without it TZ pmic init
     * (0x1c1114bc, via sec-data) fatals at 0x1c1115e0
     * when the "ldoa12" name lookup (0x1c09d180)
     * returns 0.  Names below are the stock AOP VRM
     * name list verbatim (aop.mbn SRAM rodata,
     * smpc1..divclkc1).  Address encoding is AOP's
     * CMD encoder 0xb014550: base(type) + id << 8 +
     * slave << 16, with base 4/0/8 for type 0/1/2;
     * the VRM wrapper (0xb013e78) passes type 1 and
     * slave = slot type 4 (as the static ARC/BCM
     * tables carry 0x3xxxx/0x5xxxx addresses), so
     * addr = 0x40000 + id << 8 with id = list index.
     * Omitting slave << 16 (stage 34-56) made the
     * kernel rpmh-regulator probe reject every VRM
     * resource ("slave ID mismatch; config=0 (VRM)
     * != cmd-db=0", probe199): cmd-db slave id is
     * addr bits 19:16.  Exact resource ids remain
     * unverified.
     */
    {
        static const char *const vrm[] = {
            "smpc1", "smpc2", "smpc3", "smpc4", "smpc5",
            "NULL", "smpc7", "smpc8", "bobc1", "smpa1",
            "smpa2", "smpa5", "smpa6", "smpa7", "smpa8",
            "smpa9", "smpa10", "smpf1", "rfclkd1",
            "rfclkd2", "rfclkd3", "rfclkd4", "lnbclkd",
            "ldoa1", "ldoa2", "ldoa3", "ldoa4", "ldoa5",
            "ldoa6", "ldoa7", "ldoa8", "ldoa10", "ldoa11",
            "ldoa12", "ldoa13", "ldoa14", "ldoa15",
            "ldoa16", "ldoa17", "ldoa18", "ldoc1", "ldoc2",
            "ldoc3", "ldoc4", "ldoc5", "ldoc6", "ldoc7",
            "ldoc8", "ldoc9", "ldoc10", "ldoc11", "ldof1",
            "ldof2", "ldof3", "ldof4", "ldof5", "ldof6",
            "ldof7", "lnbclka1", "vrm.xob", "lnbclka2",
            "lnbclka3", "rfclka1", "rfclka2", "rfclka3",
            "divclka1", "divclka2", "lnbclkf1", "rfclkf1",
            "divclkf1", "pbs", "vreg.sp", "gpioa8",
            "divclkc1",
            /*
             * "ldoa9" is not in the static list above but
             * AOP carries a /pm/ldoa9/{mode,mV,en} node
             * (aop.mbn SRAM rodata, alongside smpa3,
             * smpa4, vrm.soc) and ABL PmicDxe queries it
             * in cmd-db (10th of its 41 config entries,
             * probe106): on hardware AOP's dynamic
             * add-property registration (count cap 0x63
             * at 0xb005b8c, above the static 74) must
             * publish it, else stock PmicDxe asserts
             * "Invalid cmd_db data for %s" (0x9afb438c).
             * Appended so static ids above are unchanged;
             * its exact resource id is unverified, as
             * for the rest of the table.  "smpa4" (also
             * a /pm node in aop.mbn) and "smpf2" are
             * likewise absent from the static list but
             * probed by the kernel rpmh-regulator
             * ("could not find RPMh address", probe199),
             * so AOP's dynamic registration must publish
             * them too; appended after ldoa9.
             */
            "ldoa9", "smpa4", "smpf2",
        };
        uint32_t count = ARRAY_SIZE(vrm);
        uint32_t entries_size = count * 24U;
        uint32_t total = ((entries_size | 7U) + count * 4U) & ~7U;
        uint32_t slot = ARRAY_SIZE(tables);

        if (data + total > sizeof(blob)) {
            return false;
        }
        for (i = 0; i < count; i++) {
            uint8_t *e = blob + data + i * 24U;
            uint32_t value = 0x40000U + (i << 8);

            memcpy(e, vrm[i], strlen(vrm[i]) + 1);
            stl_le_p(e + 8, value);
            stl_le_p(e + 0x10, value);
            stw_le_p(e + 0x14, 4);
            stw_le_p(e + 0x16, i * 4U);
            blob[data + entries_size + i * 4U] = 1;
        }
        stw_le_p(blob + slot * 16 + 8, 4);
        stw_le_p(blob + slot * 16 + 0xa, data - 0x90);
        stw_le_p(blob + slot * 16 + 0xc,
                 data - 0x90 + entries_size);
        stw_le_p(blob + slot * 16 + 0xe, count);
        /*
         * VRM slot version 0x0100 (v1.0), not the 0x1000
         * of the static tables: AOP VRM init caller
         * 0xb014588 passes r1 = 0x100 to the type-4
         * init 0xb005aec, which stores it at
         * 0xe3fd8 for the type-4 registration
         * (0x80819f90).  ABL PmicDxe (pm_prm_os.c,
         * 0x9afb444c) reads it back through CmdDbDxe's
         * cmd_db_protocol (GUID
         * 1c34f691-d33d-4e14-b8f8-32c6c029e95b, +0x28
         * getter 0x9b3da520 -> lookup 0x9b3dafa0
         * returns slot +0x10) and asserts "CMD_DB VRM
         * Version not supported" unless the major byte
         * is 0 or 1; 0x1000 (major 0x10) assert-failed
         * into SoC reset (stage 44 stop).
         */
        stw_le_p(blob + slot * 16 + 0x10, 0x0100);
    }
    return !address_space_write(&address_space_memory,
                                R8Q_AOP_DALCFG_BLOB,
                                MEMTXATTRS_UNSPECIFIED,
                                blob, sizeof(blob));
}

/*
 * GCC GDSCRs (stock DTB qcom,gdsc nodes, reg - GCC base
 * 0x00100000): pcie_2 0x6004, usb30_prim 0xf004,
 * usb30_sec 0x10004, pcie_0 0x6b004, ufs_phy 0x77004,
 * mmnoc tbu hf0/hf1/sf0/sf1 0x7d050/0x7d058/0x7d054/
 * 0x7d06c, pcie_1 0x8d004.  GDSCR bit0 is SW_COLLAPSE
 * (1 = collapsed), bit31 is PWR_ON status; the kernel
 * gdsc regulator clears bit0 and polls bit31 set
 * (probe203: ufs_phy_gdsc read back the GCC ones mask
 * 0x40000000, ufshcd probe timed out -110).  Other CC
 * GDSCRs (CAMCC/DISPCC/GPUCC/NPUCC/VIDEOCC, stock DTB)
 * already read correctly through the branch-CBCR rule
 * below, whose bit31 = !bit0 coincides with PWR_ON =
 * !SW_COLLAPSE.  Power effects nullified in QEMU; the
 * status follows SW_COLLAPSE synchronously.
 */
/*
 * Mainline other-side logic (Augustus 2026-12-20: replicate
 * the hardware side from mainline drivers): drivers/clk/
 * qcom/gdsc.c defines PWR_ON_MASK BIT(31), SW_COLLAPSE_MASK
 * BIT(0), and CFG_GDSCR at GDSCR+4 with
 * GDSC_POWER_UP_COMPLETE BIT(16) / GDSC_POWER_DOWN_COMPLETE
 * BIT(15); gcc-sm8x50.c marks the PCIe/USB/UFS PHY GDSCs
 * POLL_CFG_GDSCR, so a mainline guest polls CFG_GDSCR, not
 * PWR_ON.  The stock DTB has no qcom,poll-cfg-gdscr (its
 * 4.19 gdsc regulator polls PWR_ON, probe203), but the
 * CFG register exists in hardware either way, so model
 * both.  The mmnoc TBU GDSCs sit 4 bytes apart
 * (0x7d050..0x7d06c), so their +4 is the next GDSCR, not
 * a CFG register; they are excluded here (exact TBU CFG
 * layout unverified).
 */
static hwaddr sm8250_gcc_cfg_gdscr(hwaddr offset)
{
    switch (offset) {
    case 0x6008:
    case 0xf008:
    case 0x10008:
    case 0x6b008:
    case 0x77008:
    case 0x8d008:
        return offset - 4;
    default:
        return ~(hwaddr)0;
    }
}

/*
 * GCC branch CBCRs modelled with CLK_OFF = !enable:
 * every clk_branch in Samsung gcc-kona.c with
 * halt_reg == enable_reg and halt_check == BRANCH_HALT
 * (68 offsets; clk-branch.c clk_branch_wait polls
 * BRANCH_CLK_OFF BIT(31) for 200 x udelay(1), then
 * warns "status stuck at 'on'" and returns -EBUSY).
 * Stages 67/69 listed only observed-disable offsets
 * (camera HF/SF AXI, UFS ICE core, USB3 AXI, GPU SNOC
 * DVM); stage-69 resume then warned on the unlisted
 * UFS phy clocks (gcc_ufs_phy_unipro_core_clk 0x7705c,
 * axi 0x77010, ahb 0x77018, phy_aux 0x7709c,
 * aggre_ufs_phy_axi 0x770cc), pcie wifi/refgen and
 * ddrss_pcie_sf_tbu -- each stuck disable burns the
 * full 200-iteration poll on the single vCPU and
 * returns -EBUSY to clock-gating kworkers, so list
 * the whole BRANCH_HALT class from source instead of
 * whack-a-mole.  Excluded by construction:
 * BRANCH_HALT_VOTED (enable is a shared vote reg,
 * disable does not wait), BRANCH_HALT_DELAY
 * (udelay(10) only), BRANCH_HALT_SKIP.  No offset
 * collides with a gcc-kona.c RCG2 cmd_reg, alpha-PLL
 * or GDSC register (checked against source), so the
 * enable-bit0-sticks exemption cannot break an RCG
 * update poll.  Other GCC offsets keep plain
 * regfile/self-clear semantics (PLL update triggers
 * etc.).
 */
static bool sm8250_gcc_branch_cbcr(hwaddr offset)
{
    switch (offset) {
    case 0xb010: /* gcc_qmip_video_cvp_ahb_clk */
    case 0xb014: /* gcc_qmip_video_vcodec_ahb_clk */
    case 0xb018: /* gcc_qmip_camera_nrt_ahb_clk */
    case 0xb01c: /* gcc_qmip_camera_rt_ahb_clk */
    case 0xb020: /* gcc_qmip_disp_ahb_clk */
    case 0xb024: /* gcc_video_axi0_clk */
    case 0xb028: /* gcc_video_axi1_clk */
    case 0xb02c: /* gcc_camera_hf_axi_clk */
    case 0xb030: /* gcc_camera_sf_axi_clk */
    case 0xb034: /* gcc_disp_hf_axi_clk */
    case 0xb038: /* gcc_disp_sf_axi_clk */
    case 0xf010: /* gcc_usb30_prim_master_clk */
    case 0xf018: /* gcc_usb30_prim_sleep_clk */
    case 0xf01c: /* gcc_usb30_prim_mock_utmi_clk */
    case 0xf054: /* gcc_usb3_prim_phy_aux_clk */
    case 0xf058: /* gcc_usb3_prim_phy_com_aux_clk */
    case 0xf07c: /* gcc_cfg_noc_usb3_prim_axi_clk */
    case 0xf080: /* gcc_aggre_usb3_prim_axi_clk */
    case 0x10010: /* gcc_usb30_sec_master_clk */
    case 0x10018: /* gcc_usb30_sec_sleep_clk */
    case 0x1001c: /* gcc_usb30_sec_mock_utmi_clk */
    case 0x10054: /* gcc_usb3_sec_phy_aux_clk */
    case 0x10058: /* gcc_usb3_sec_phy_com_aux_clk */
    case 0x1007c: /* gcc_cfg_noc_usb3_sec_axi_clk */
    case 0x10080: /* gcc_aggre_usb3_sec_axi_clk */
    case 0x14004: /* gcc_sdcc2_apps_clk */
    case 0x14008: /* gcc_sdcc2_ahb_clk */
    case 0x16004: /* gcc_sdcc4_apps_clk */
    case 0x16008: /* gcc_sdcc4_ahb_clk */
    case 0x33004: /* gcc_pdm_ahb_clk */
    case 0x33008: /* gcc_pdm_xo4_clk */
    case 0x3300c: /* gcc_pdm2_clk */
    case 0x36004: /* gcc_tsif_ahb_clk */
    case 0x36008: /* gcc_tsif_ref_clk */
    case 0x3600c: /* gcc_tsif_inactivity_timers_clk */
    case 0x48004: /* gcc_cpuss_rbcpr_clk */
    case 0x4818c: /* gcc_cpuss_dvm_bus_clk */
    case 0x4d004: /* gcc_npu_cfg_ahb_clk */
    case 0x64000: /* gcc_gp1_clk */
    case 0x65000: /* gcc_gp2_clk */
    case 0x66000: /* gcc_gp3_clk */
    case 0x6f004: /* gcc_pcie_phy_aux_clk */
    case 0x6f02c: /* gcc_pcie0_phy_refgen_clk */
    case 0x6f030: /* gcc_pcie1_phy_refgen_clk */
    case 0x6f034: /* gcc_pcie2_phy_refgen_clk */
    case 0x71004: /* gcc_gpu_cfg_ahb_clk */
    case 0x71018: /* gcc_gpu_snoc_dvm_gfx_clk */
    case 0x73004: /* gcc_npu_bwmon_cfg_ahb_clk */
    case 0x73008: /* gcc_npu_bwmon_axi_clk */
    case 0x75010: /* gcc_ufs_card_axi_clk/gcc_ufs_card_axi_hw_ctl_clk */
    case 0x75018: /* gcc_ufs_card_ahb_clk */
    case 0x7505c: /* gcc_ufs_card_unipro_core_clk/gcc_ufs_card_unipro_core_hw_ctl_clk */
    case 0x75064: /* gcc_ufs_card_ice_core_clk/gcc_ufs_card_ice_core_hw_ctl_clk */
    case 0x7509c: /* gcc_ufs_card_phy_aux_clk/gcc_ufs_card_phy_aux_hw_ctl_clk */
    case 0x750cc: /* gcc_aggre_ufs_card_axi_clk/gcc_aggre_ufs_card_axi_hw_ctl_clk */
    case 0x77010: /* gcc_ufs_phy_axi_clk/gcc_ufs_phy_axi_hw_ctl_clk */
    case 0x77018: /* gcc_ufs_phy_ahb_clk */
    case 0x7705c: /* gcc_ufs_phy_unipro_core_clk/gcc_ufs_phy_unipro_core_hw_ctl_clk */
    case 0x77064: /* gcc_ufs_phy_ice_core_clk/gcc_ufs_phy_ice_core_hw_ctl_clk */
    case 0x7709c: /* gcc_ufs_phy_phy_aux_clk/gcc_ufs_phy_phy_aux_hw_ctl_clk */
    case 0x770cc: /* gcc_aggre_ufs_phy_axi_clk/gcc_aggre_ufs_phy_axi_hw_ctl_clk */
    case 0x8c000: /* gcc_ufs_1x_clkref_en */
    case 0x8c004: /* gcc_pcie_wifi_clkref_en */
    case 0x8c008: /* gcc_pcie_wigig_clkref_en */
    case 0x8c00c: /* gcc_pcie_mdm_clkref_en */
    case 0x8c010: /* gcc_usb3_sec_clkref_en */
    case 0x8c014: /* gcc_gpu_iref_en */
    case 0x8d058: /* gcc_ddrss_pcie_sf_tbu_clk */
        return true;
    default:
        return false;
    }
}


/*
 * CAMCC branch CBCRs / RCG2 CMD registers, exact
 * classification from Samsung camcc-kona.c (stage 70):
 * 65 clk_branch halt==enable BRANCH_HALT offsets and
 * 33 clk_rcg2 cmd_rcgr offsets, no overlap.  The old
 * "every CAMCC offset >= 0x5000 is a branch CBCR"
 * rule misclassified RCG CMDs: clk-rcg2.c
 * CMD_UPDATE BIT(0) / CMD_ROOT_EN BIT(1) /
 * CMD_ROOT_OFF BIT(31), is_enabled polls ROOT_OFF
 * clear and update_config polls UPDATE clear, but
 * CBCR semantics made ROOT_OFF = !UPDATE, so
 * cam_cc_slow_ahb_clk_src (0x7058) enable warned
 * "rcg didn't turn on" / "didn't update its
 * configuration", cam_cpas soc_enable_resources
 * failed -EBUSY and the error path NULL-derefed in
 * cam_cpas_node_tree_cleanup (resume70 panic,
 * guest t=66613).  RCG CMD: UPDATE self-clears
 * (ack_write), ROOT_OFF follows !ROOT_EN.
 * BRANCH_HALT_DELAY cam_cc_core_ahb_clk 0xc150
 * excluded (udelay only, plain regfile).
 */
static bool sm8250_camcc_branch_cbcr(hwaddr offset)
{
    switch (offset) {
    case 0x5018: /* cam_cc_mclk0_clk */
    case 0x5034: /* cam_cc_mclk1_clk */
    case 0x5050: /* cam_cc_mclk2_clk */
    case 0x506c: /* cam_cc_mclk3_clk */
    case 0x5088: /* cam_cc_mclk4_clk */
    case 0x50a4: /* cam_cc_mclk5_clk */
    case 0x50c0: /* cam_cc_mclk6_clk */
    case 0x6018: /* cam_cc_csi0phytimer_clk */
    case 0x601c: /* cam_cc_csiphy0_clk */
    case 0x6038: /* cam_cc_csi1phytimer_clk */
    case 0x603c: /* cam_cc_csiphy1_clk */
    case 0x6058: /* cam_cc_csi2phytimer_clk */
    case 0x605c: /* cam_cc_csiphy2_clk */
    case 0x6078: /* cam_cc_csi3phytimer_clk */
    case 0x607c: /* cam_cc_csiphy3_clk */
    case 0x6098: /* cam_cc_csi4phytimer_clk */
    case 0x609c: /* cam_cc_csiphy4_clk */
    case 0x60b8: /* cam_cc_csi5phytimer_clk */
    case 0x60bc: /* cam_cc_csiphy5_clk */
    case 0x7028: /* cam_cc_bps_clk */
    case 0x7038: /* cam_cc_bps_axi_clk */
    case 0x7054: /* cam_cc_bps_areg_clk */
    case 0x7070: /* cam_cc_bps_ahb_clk */
    case 0x8028: /* cam_cc_ipe_0_clk */
    case 0x8038: /* cam_cc_ipe_0_axi_clk */
    case 0x803c: /* cam_cc_ipe_0_areg_clk */
    case 0x8040: /* cam_cc_ipe_0_ahb_clk */
    case 0x9014: /* cam_cc_sbi_clk */
    case 0x9034: /* cam_cc_sbi_csid_clk */
    case 0x9038: /* cam_cc_sbi_cphy_rx_clk */
    case 0x903c: /* cam_cc_sbi_axi_clk */
    case 0x9040: /* cam_cc_sbi_ahb_clk */
    case 0x9044: /* cam_cc_sbi_ife_0_clk */
    case 0x9048: /* cam_cc_sbi_ife_1_clk */
    case 0xa028: /* cam_cc_ife_0_clk */
    case 0xa030: /* cam_cc_ife_0_areg_clk */
    case 0xa03c: /* cam_cc_ife_0_dsp_clk */
    case 0xa058: /* cam_cc_ife_0_csid_clk */
    case 0xa080: /* cam_cc_ife_0_cphy_rx_clk */
    case 0xa084: /* cam_cc_ife_0_axi_clk */
    case 0xa088: /* cam_cc_ife_0_ahb_clk */
    case 0xb028: /* cam_cc_ife_1_clk */
    case 0xb030: /* cam_cc_ife_1_areg_clk */
    case 0xb03c: /* cam_cc_ife_1_dsp_clk */
    case 0xb058: /* cam_cc_ife_1_csid_clk */
    case 0xb060: /* cam_cc_ife_1_cphy_rx_clk */
    case 0xb064: /* cam_cc_ife_1_axi_clk */
    case 0xb068: /* cam_cc_ife_1_ahb_clk */
    case 0xc018: /* cam_cc_ife_lite_clk */
    case 0xc034: /* cam_cc_ife_lite_csid_clk */
    case 0xc03c: /* cam_cc_ife_lite_cphy_rx_clk */
    case 0xc040: /* cam_cc_ife_lite_ahb_clk */
    case 0xc044: /* cam_cc_ife_lite_axi_clk */
    case 0xc060: /* cam_cc_jpeg_clk */
    case 0xc08c: /* cam_cc_icp_clk */
    case 0xc094: /* cam_cc_icp_ahb_clk */
    case 0xc0b0: /* cam_cc_fd_core_clk */
    case 0xc0b8: /* cam_cc_fd_core_uar_clk */
    case 0xc0d4: /* cam_cc_cci_0_clk */
    case 0xc0f0: /* cam_cc_cci_1_clk */
    case 0xc0f4: /* cam_cc_cpas_ahb_clk */
    case 0xc114: /* cam_cc_camnoc_axi_clk */
    case 0xc11c: /* cam_cc_camnoc_dcd_xo_clk */
    case 0xc16c: /* cam_cc_gdsc_clk */
    case 0xc188: /* cam_cc_sleep_clk */
        return true;
    default:
        return false;
    }
}

static bool sm8250_camcc_rcg_cmd(hwaddr offset)
{
    switch (offset) {
    case 0x5000: /* cam_cc_mclk0_clk_src */
    case 0x501c: /* cam_cc_mclk1_clk_src */
    case 0x5038: /* cam_cc_mclk2_clk_src */
    case 0x5054: /* cam_cc_mclk3_clk_src */
    case 0x5070: /* cam_cc_mclk4_clk_src */
    case 0x508c: /* cam_cc_mclk5_clk_src */
    case 0x50a8: /* cam_cc_mclk6_clk_src */
    case 0x6000: /* cam_cc_csi0phytimer_clk_src */
    case 0x6020: /* cam_cc_csi1phytimer_clk_src */
    case 0x6040: /* cam_cc_csi2phytimer_clk_src */
    case 0x6060: /* cam_cc_csi3phytimer_clk_src */
    case 0x6080: /* cam_cc_csi4phytimer_clk_src */
    case 0x60a0: /* cam_cc_csi5phytimer_clk_src */
    case 0x7010: /* cam_cc_bps_clk_src */
    case 0x703c: /* cam_cc_fast_ahb_clk_src */
    case 0x7058: /* cam_cc_slow_ahb_clk_src */
    case 0x8010: /* cam_cc_ipe_0_clk_src */
    case 0x901c: /* cam_cc_sbi_csid_clk_src */
    case 0xa010: /* cam_cc_ife_0_clk_src */
    case 0xa040: /* cam_cc_ife_0_csid_clk_src */
    case 0xa068: /* cam_cc_cphy_rx_clk_src */
    case 0xb010: /* cam_cc_ife_1_clk_src */
    case 0xb040: /* cam_cc_ife_1_csid_clk_src */
    case 0xc000: /* cam_cc_ife_lite_clk_src */
    case 0xc01c: /* cam_cc_ife_lite_csid_clk_src */
    case 0xc048: /* cam_cc_jpeg_clk_src */
    case 0xc074: /* cam_cc_icp_clk_src */
    case 0xc098: /* cam_cc_fd_core_clk_src */
    case 0xc0bc: /* cam_cc_cci_0_clk_src */
    case 0xc0d8: /* cam_cc_cci_1_clk_src */
    case 0xc0f8: /* cam_cc_camnoc_axi_clk_src */
    case 0xc154: /* cam_cc_xo_clk_src */
    case 0xc170: /* cam_cc_sleep_clk_src */
        return true;
    default:
        return false;
    }
}


/*
 * VIDEOCC/NPUCC branch CBCRs / RCG2 CMDs, exact
 * classification from Samsung videocc-kona.c /
 * npucc-kona.c (stage 70, same misclassification as
 * CAMCC: resume70 log "video_cc_ahb_clk_src: rcg
 * didn't turn on" at cmd_rcgr 0xbd4 under the old
 * every-offset-is-CBCR rule).  Firmware-observed
 * CBCR offsets not in the kernel branch lists stay
 * CBCR: VIDEOCC +0xd18/+0xbf8/+0xd98 and NPUCC
 * +0x1004 (stage 55 ClockDxe descriptor/LMH poll;
 * kernel classification of those offsets
 * unverified).  RCG CMD semantics as CAMCC.
 */
static bool sm8250_videocc_branch_cbcr(hwaddr offset)
{
    switch (offset) {
    case 0xc34: /* video_cc_mvs0c_clk */
    case 0xe58: /* video_cc_ahb_clk */
    case 0xeec: /* video_cc_xo_clk */
    case 0xf10: /* video_cc_sleep_clk */
    case 0xbf8: /* firmware descriptor, stage 55 */
    case 0xd18: /* firmware descriptor, stage 55 */
    case 0xd98: /* firmware descriptor, stage 55 */
        return true;
    default:
        return false;
    }
}

static bool sm8250_videocc_rcg_cmd(hwaddr offset)
{
    switch (offset) {
    case 0xb94: /* video_cc_mvs0_clk_src */
    case 0xbb4: /* video_cc_mvs1_clk_src */
    case 0xbd4: /* video_cc_ahb_clk_src */
    case 0xecc: /* video_cc_xo_clk_src */
    case 0xef0: /* video_cc_sleep_clk_src */
        return true;
    default:
        return false;
    }
}

static bool sm8250_npucc_branch_cbcr(hwaddr offset)
{
    switch (offset) {
    case 0x1030: /* npu_cc_core_clk */
    case 0x1074: /* npu_cc_llm_clk */
    case 0x1078: /* npu_cc_isense_clk */
    case 0x107c: /* npu_cc_dpm_clk */
    case 0x1090: /* npu_cc_llm_xo_clk */
    case 0x1094: /* npu_cc_dpm_xo_clk */
    case 0x1098: /* npu_cc_cal_hm0_cdc_clk */
    case 0x109c: /* npu_cc_cal_hm0_dpm_ip_clk */
    case 0x10a0: /* npu_cc_cal_hm0_perf_cnt_clk */
    case 0x10a4: /* npu_cc_cal_hm1_cdc_clk */
    case 0x10a8: /* npu_cc_cal_hm1_dpm_ip_clk */
    case 0x10ac: /* npu_cc_cal_hm1_perf_cnt_clk */
    case 0x10b0: /* npu_cc_noc_dma_clk */
    case 0x10b8: /* npu_cc_noc_axi_clk */
    case 0x10c0: /* npu_cc_noc_ahb_clk */
    case 0x10d0: /* npu_cc_atb_clk */
    case 0x10d8: /* npu_cc_bwmon_clk */
    case 0x10dc: /* npu_cc_bto_core_clk */
    case 0x10e0: /* npu_cc_rsc_xo_clk */
    case 0x1110: /* npu_cc_cal_hm0_clk */
    case 0x1150: /* npu_cc_cal_hm1_clk */
    case 0x1214: /* npu_cc_dsp_ahbm_clk */
    case 0x1218: /* npu_cc_dsp_bwmon_ahb_clk */
    case 0x121c: /* npu_cc_dsp_axi_clk */
    case 0x1224: /* npu_cc_dsp_bwmon_clk */
    case 0x1234: /* npu_cc_dl_llm_clk */
    case 0x1238: /* npu_cc_dl_dpm_clk */
    case 0x1410: /* npu_cc_xo_clk */
    case 0x1004: /* firmware LMH disable poll, stage 55 */
        return true;
    default:
        return false;
    }
}

static bool sm8250_npucc_rcg_cmd(hwaddr offset)
{
    switch (offset) {
    case 0x28: /* npu_dsp_core_clk_src */
    case 0x1010: /* npu_cc_core_clk_src */
    case 0x1060: /* npu_cc_lmh_clk_src */
    case 0x1100: /* npu_cc_cal_hm0_clk_src */
    case 0x1140: /* npu_cc_cal_hm1_clk_src */
    case 0x1400: /* npu_cc_xo_clk_src */
        return true;
    default:
        return false;
    }
}

static bool sm8250_gcc_gdscr(hwaddr offset)
{
    switch (offset) {
    case 0x6004:
    case 0xf004:
    case 0x10004:
    case 0x6b004:
    case 0x77004:
    case 0x7d050:
    case 0x7d054:
    case 0x7d058:
    case 0x7d06c:
    case 0x8d004:
        return true;
    default:
        return false;
    }
}

static void sm8250_snapshot_retained(void);
/* Sec-data warm reset: TCSR scratch bit4 pending re-present
 * after SBL1 consumption (see ack reset/write). */
static bool sm8250_scratch_bit4_pending;

static bool sm8250_mmio_profile(void)
{
    static int enabled = -1;

    if (enabled < 0) {
        enabled = getenv("R8Q_MMIO_PROFILE") != NULL;
    }
    return enabled;
}

static GSList *sm8250_prof_devices;
static void sm8250_prof_print(void);

static void sm8250_prof_access(Sm8250AckState *s, hwaddr offset,
                               bool write)
{
    gpointer key;
    uintptr_t count;

    if (write) {
        s->prof_writes++;
    } else {
        s->prof_reads++;
    }
    if (!sm8250_mmio_profile()) {
        return;
    }
    if (!s->prof_offsets) {
        s->prof_offsets = g_hash_table_new(NULL, NULL);
        if (!sm8250_prof_devices) {
            atexit(sm8250_prof_print);
        }
        sm8250_prof_devices =
            g_slist_prepend(sm8250_prof_devices, s);
    }
    key = GUINT_TO_POINTER((offset << 1) | write);
    count = (uintptr_t)g_hash_table_lookup(s->prof_offsets, key);
    g_hash_table_insert(s->prof_offsets, key,
                        GUINT_TO_POINTER(count + 1));
}

typedef struct Sm8250ProfEntry {
    uintptr_t key;
    uintptr_t count;
} Sm8250ProfEntry;

static int sm8250_prof_cmp(const void *a, const void *b)
{
    const Sm8250ProfEntry *ea = a;
    const Sm8250ProfEntry *eb = b;

    return ea->count < eb->count ? 1 :
           ea->count > eb->count ? -1 : 0;
}

static void sm8250_prof_print(void)
{
    GSList *l;

    for (l = sm8250_prof_devices; l; l = l->next) {
        Sm8250AckState *s = l->data;
        GHashTableIter iter;
        gpointer k, v;
        Sm8250ProfEntry *entries;
        guint n, i;

        fprintf(stderr, "mmio-profile: %s base=%#" PRIx64
                " reads=%" PRIu64 " writes=%" PRIu64 "\n",
                s->name, s->ack_base, s->prof_reads,
                s->prof_writes);
        if (!s->prof_offsets) {
            continue;
        }
        n = g_hash_table_size(s->prof_offsets);
        entries = g_new(Sm8250ProfEntry, n ? n : 1);
        i = 0;
        g_hash_table_iter_init(&iter, s->prof_offsets);
        while (g_hash_table_iter_next(&iter, &k, &v)) {
            entries[i].key = (uintptr_t)k;
            entries[i].count = (uintptr_t)v;
            i++;
        }
        qsort(entries, n, sizeof(*entries), sm8250_prof_cmp);
        for (i = 0; i < 20 && i < n; i++) {
            fprintf(stderr, "mmio-profile:   %s %s +%#" PRIxPTR
                    " count=%" PRIuPTR "\n", s->name,
                    entries[i].key & 1 ? "write" : "read",
                    entries[i].key >> 1, entries[i].count);
        }
        g_free(entries);
    }
}

/*
 * Catch-all fast path: plain offsets are a sparse regfile with
 * ones=0.  The only modelled catch-all offsets are the CPAS
 * identity, display-RSC config/status and TSENS status reads
 * below, plus the GMU handshake writes in ack_write; every
 * other offset skips the named-window dispatch chain.  Profile
 * stage 86: 95.4M catch-all reads in one slowhost boot.
 */
static bool sm8250_catchall_special_read(hwaddr offset)
{
    return (offset >= 0x0ac40000 && offset < 0x0ac4000c) ||
           offset == 0x0af2000c || offset == 0x0af21c18 ||
           offset == 0x0af21eb8 ||
           (offset >= 0x0c2630a0 && offset < 0x0c2630e0) ||
           offset == 0x0c2630e4 || offset == 0x0c2630ec ||
           (offset >= 0x0c2650a0 && offset < 0x0c2650e0) ||
           offset == 0x0c2650e4 || offset == 0x0c2650ec;
}

static bool sm8250_catchall_special_write(hwaddr offset, unsigned size)
{
    return size == 4 &&
           (offset == 0x03d7e000 || offset == 0x03d7e618 ||
            offset == 0x03d7e650 || offset == 0x03d7e644 ||
            offset == 0x0af21c08 || offset == 0x0af21c14 ||
            offset == 0x0af21eb4 ||
            (offset >= 0x0af21c30 && offset < 0x0af21d70 &&
             (offset - 0x0af21c30) % 0x14 == 0) ||
            (offset >= 0x0af21ed0 && offset < 0x0af21f10 &&
             (offset - 0x0af21ed0) % 0x14 == 0));
}

static void sm8250_sparse_store(Sm8250AckState *s, hwaddr offset,
                                uint64_t val, unsigned size)
{
    guint key = (guint)(offset / 4);

    if (size == 8) {
        g_hash_table_insert(s->sparse, GUINT_TO_POINTER(key),
                            GUINT_TO_POINTER((guint)val));
        g_hash_table_insert(s->sparse, GUINT_TO_POINTER(key + 1),
                            GUINT_TO_POINTER((guint)(val >> 32)));
    } else if (size == 4) {
        g_hash_table_insert(s->sparse, GUINT_TO_POINTER(key),
                            GUINT_TO_POINTER((guint)val));
    } else {
        uint32_t mask = (1u << (size * 8)) - 1;
        int shift = (offset & 3) * 8;
        uint32_t cur = GPOINTER_TO_UINT(g_hash_table_lookup(
                           s->sparse, GUINT_TO_POINTER(key)));

        cur = (cur & ~(mask << shift)) | ((uint32_t)val << shift);
        g_hash_table_insert(s->sparse, GUINT_TO_POINTER(key),
                            GUINT_TO_POINTER(cur));
    }
}

/*
 * APSS timer count: host time at 1/4 of nominal 19.2 MHz
 * (see ack_read timer frame).  Shared with the RAM batch
 * updater so both paths report the same count.
 */
static uint32_t sm8250_timer_count(void)
{
    static int64_t timer_epoch_ns;
    int64_t now_ns = qemu_clock_get_ns(QEMU_CLOCK_HOST);

    if (!timer_epoch_ns) {
        timer_epoch_ns = now_ns;
    }
    return (uint32_t)((now_ns - timer_epoch_ns) / 208) &
           0x3fffffffU;
}

static uint64_t sm8250_ack_read(void *opaque, hwaddr offset, unsigned size)
{
    Sm8250AckState *s = opaque;
    uint32_t val;

    sm8250_prof_access(s, offset, false);

    if (s->is_catchall && !sm8250_catchall_special_read(offset)) {
        val = GPOINTER_TO_UINT(g_hash_table_lookup(
                  s->sparse, GUINT_TO_POINTER((guint)(offset / 4)))) |
              s->ones;
        if (size < 4) {
            val = (val >> ((offset & 3) * 8)) &
                  ((1u << (size * 8)) - 1);
        }
        return val;
    }
    if (offset == 0 && s->name && !strcmp(s->name, "sm8250-apcs") &&
        sm8250_scratch_bit4_pending) {
        /*
         * TZ EL3 entry decode (0x146849a8) reads APCS +0
         * first; SBL1 reads +4/+0x20/+0x24 but not +0.
         * Re-present scratch bit4 here (see ack write
         * comment; exact stock setter unverified).
         */
        uint32_t scratch;

        physical_memory_read(0x01fd3000ULL, &scratch, sizeof(scratch));
        scratch |= 0x10U;
        physical_memory_write(0x01fd3000ULL, &scratch, sizeof(scratch));
        sm8250_scratch_bit4_pending = false;
    }
    if (!strcmp(s->name, "sm8250-mmio-ack") &&
        offset >= 0x0ac40000 && offset < 0x0ac4000c) {
        /*
         * CPAS top HW version (Samsung cam_cpastop_hw.c
         * cam_cpastop_get_hw_info): +0 camera version,
         * +4 CPAS version, +8 capability.  Kona camera
         * is cam480 (kona-camera.dtsi cam480-cpas-cdm,
         * vfe480/csid480), so CAM_CPAS_CAMERA_VERSION_480
         * 0x00040800 / CAM_CPAS_VERSION_100 0x10000000
         * (cam_cpas_api.h), the only 480 mapping
         * (TITAN_480_V100).  Capability bits unverified:
         * read 0, driver only records it.  Stage 75:
         * catch-all read 0.0.0, init_hw_version rejected
         * it (but returns 0), camnoc_info stayed NULL and
         * cam_cpastop_poweron NULL-derefed at +0x30.
         * Read-only identity; guest writes ignored here
         * by read override, rest plain regfile.  Keyed
         * by absolute address in the catch-all, not a
         * new ack device: a new vmstate section breaks
         * loading the kernel-entry snapshot (section
         * footer mismatch, observed stage 75).
         */
        static const uint32_t ver[3] = {
            0x00040800U, 0x10000000U, 0
        };
        val = ver[(offset - 0x0ac40000) / 4];
    } else if (!strcmp(s->name, "sm8250-gpu") &&
               (offset == 0xf118 || offset == 0x5c)) {
        /*
         * GBIF halt ack follows the halt request
         * (adreno.c do_gbif_halt/adreno_clear_pending_
         * transactions poll ack & mask == mask):
         * GBIF_HALT dword 0x3c45 -> +0xf114, ACK
         * 0x3c46 -> +0xf118; RBBM_GBIF_HALT 0x16 ->
         * +0x58, ACK 0x17 -> +0x5c (a6xx_reg.h).
         * No GBIF traffic exists to drain; ack is
         * synchronous.  CP ringbuffer/fence completion
         * is modelled in sm8250_cp_submit (stage 82);
         * rendering is not.
         */
        val = s->regs ? s->regs[(offset - 4) / 4] : 0;
    } else if (!strcmp(s->name, "sm8250-mmio-ack") &&
               (offset == 0x0af2000c || offset == 0x0af21c18 ||
                offset == 0x0af21eb8)) {
        /*
         * Display RPMh RSC (disp_rsc, kona.dtsi rsc@af20000,
         * drv-id 0, tcs-offset 0x1c00, tcs-config ACTIVE 0 /
         * SLEEP 1 / WAKE 1 / CONTROL 0).  In the catch-all,
         * so DRV_PRNT_CHLD_CONFIG (+0xc) read 0, max_tcs 0,
         * rpmh_probe_tcs_config returned -EINVAL
         * (drivers/soc/qcom/rpmh-rsc.c: sleep+wake 2 > 0),
         * "rpmh: probe of af20000.rsc failed -22", the
         * sde_rsc_rpmh child never populated rpmh_dev, and
         * sde_rsc probe failed "rpmh device node is not
         * available" (techpack/display/msm/sde_rsc.c).
         * Report exactly the TCS slots the DT configures
         * (drv0 field bits 5:0 = 2) and NCPT 16 in bits
         * 31:27, as the APSS RSC model does; exact silicon
         * NCPT unverified.  TCS STATUS (+0x1c00 + tcs*0x2a0
         * + 0x18, RSC_DRV_STATUS) bit0 idle for both TCS:
         * sleep/wake completion is modelled in
         * ack_write (SPI 129); no active TCS in DT config.
         * Read-only config; status writes stick in the
         * sparse regfile and read back ORed.  Keyed by
         * absolute address, no new ack device (snapshot
         * vmstate compat, stage 75).
         */
        if (offset == 0x0af2000c) {
            val = (16U << 27) | 2U;
        } else {
            val = 1U;
            if (s->sparse) {
                val |= GPOINTER_TO_UINT(g_hash_table_lookup(
                    s->sparse,
                    GUINT_TO_POINTER((guint)(offset / 4))));
            }
        }
    } else if (s->is_prng && offset == 0) {
        uint32_t x = s->prng_state;

        x ^= x << 13;
        x ^= x >> 17;
        x ^= x << 5;
        s->prng_state = x;
        val = x;
    } else if (s->is_prng && offset == 4) {
        val = 1; /* data ready */
    } else if (s->is_gcc && sm8250_gcc_gdscr(offset)) {
        /* GDSCR: PWR_ON (bit31) = !SW_COLLAPSE (bit0); the
         * GCC ones mask must not pollute the status word
         * the gdsc driver prints on timeout. */
        val = s->regs ? s->regs[offset / 4] : 0;
        val = (val & ~0x80000000U) |
              ((val & 1U) ? 0 : 0x80000000U);
    } else if (s->is_gcc && sm8250_gcc_cfg_gdscr(offset) != ~(hwaddr)0) {
        /* CFG_GDSCR (mainline gdsc.c): completion follows
         * SW_COLLAPSE synchronously; power effects nullified. */
        hwaddr gdscr = sm8250_gcc_cfg_gdscr(offset);
        uint32_t collapse = s->regs ? s->regs[gdscr / 4] & 1U : 0;
        val = collapse ? (1U << 15) : (1U << 16);
    } else if (!strcmp(s->name, "sm8250-ufs-phy") && offset == 0xd80) {
        /*
         * UFS QMP PHY PCS_READY_STATUS (mainline
         * drivers/phy/qualcomm/phy-qcom-qmp-ufs.c +
         * phy-qcom-qmp-pcs-ufs-v4.h: QPHY_V4_PCS_UFS_
         * READY_STATUS 0x180, PCS_READY BIT(0); PCS base
         * +0xc00 in this window, SBL1 polls +0xd80).
         * Mainline power_on sets POWER_DOWN_CONTROL
         * (+0xc04, SW_PWRDN BIT(0), active-low power-down)
         * and START_CTRL (+0xc00, SERDES_START BIT(0) |
         * PCS_START BIT(1)), then polls PCS_READY.  The
         * other side therefore reports ready only after
         * start is asserted; the old ones=1 read ready
         * unconditionally, which would hide a guest that
         * never starts the PHY.  SerDes/gear effects
         * nullified; ready follows START synchronously.
         */
        uint32_t start = s->regs ? s->regs[0xc00 / 4] : 0;

        val = (start & 0x3U) ? 1U : 0;
    } else if (s->is_gcc && offset == 0x89004) {
        val = (s->regs[offset / 4] | 0xc0000000U);
    } else if (s->is_gcc && (offset == 0 || offset == 0x1c000 ||
                   offset == 0x76000 || offset == 0x1000 ||
                   offset == 0x2000)) {
        /*
         * GPLL0/GPLL9 MODE (gcc-kona.c alpha PLL offsets
         * 0x0/0x1c000, LUCID regs) and the PLL at 0x76000
         * SBL1 programs (L_VAL 41 at +4, MODE bit20+enable
         * bit2, then polls bit30; stage-64 ones-mask
         * removal missed it and cold boot assert-looped
         * in SBL1 clock enable 0x1482d1b0) and the DDR
         * clock PLL at 0x2000 (parent descriptor
         * 0x14887f80, MODE 0x102000; enable helper
         * 0x1482ce18 polls bit30 there with a 200x
         * udelay(1) timeout -- stage 73: with CNTFRQ
         * fixed the timeout actually expires and DDR
         * init fails error 1000073 in a reset loop;
         * the old ~168x udelay masked the missing lock
         * bit by never reaching the timeout in wall
         * time anyone waited): SBL1 polls bit30 here.  Bit30 is a MODE/status bit
         * at these two offsets only -- as a window-wide
         * ones mask it polluted every GCC register,
         * notably GPLL0 L_VAL at +0x4 (guest-programmed
         * 30, read back 0x4000001e), so the kernel
         * clk-alpha-pll recalc gave gpll0 rate
         * 20616158174400000, "greater than highest
         * Fmax", and ufshcd core_clk (GCC_UFS_PHY_AXI_CLK,
         * parent gpll0) prepare_enable failed -22
         * (stage 64 resume, t=49771).  Other GCC
         * registers read back exactly as written.
         * Lock reported unconditionally: making it
         * follow enable bit2 regressed ABL ClockDxe
         * (stage 73 assert GUID 4DB5DEA6 reset cycle;
         * ABL enable path does not set bit2 on every
         * GPLL it polls).
         */
        val = (s->regs ? s->regs[offset / 4] : 0) | 0x40000000U;
    } else if (!strcmp(s->name, "sm8250-apcs-clk") &&
               (offset == 0 || offset == 0x1000)) {
        /*
         * APCS PLLs at 0x0c2a0000/0x0c2a1000 (clock structs
         * at 0x14887da0/0x14887e00, HYJ1): SBL1 clock init
         * (0x1482e450) programs the +0x1000 PLL, sets enable
         * bits 2 and 4, then polls bit31 (lock) with a
         * 600-iteration timeout and returns 0 on expiry,
         * which boot_extern_clk_interface.c:311 turns into
         * error 1000052 in the next image's pre-callbacks.
         * The enable helper (0x1482ce18) likewise polls
         * bit31, and its alternate path bit30, at the
         * +0x0000 PLL after setting bit2.  Report both lock
         * bits once bit2 is written; before that they read
         * clear so the PLL-programming path (0x1482c930,
         * which skips programming when bit31 already reads
         * set) still runs.  Branch CBCRs at +0x2000.. keep
         * plain regfile semantics: bit31 there is CLK_OFF
         * and must read clear after enable (0x1482d1e8).
         * No real PLL in QEMU; clock effects nullified.
         */
        val = s->regs[offset / 4];
        if (val & 4U) {
            val |= 0xc0000000U;
        }
    } else if (!strcmp(s->name, "sm8250-cfg-0908") && offset == 0x90) {
        /*
         * DDRSS timer count at 0x09080090 SBL1 DDR delay loops
         * poll; same host-time 19.2 MHz/4 scale as APSS timer.
         */
        static int64_t ddr_timer_epoch_ns;
        int64_t now_ns = qemu_clock_get_ns(QEMU_CLOCK_HOST);

        if (!ddr_timer_epoch_ns) {
            ddr_timer_epoch_ns = now_ns;
        }
        val = (uint32_t)((now_ns - ddr_timer_epoch_ns) / 208);
    } else if (s->is_timer &&
               (offset == 0x10 || offset == 0x1010 || offset == 0x3010 ||
                offset == 0x5010)) {
        /*
         * CNTFRQ: SBL1 timer init (0x1481bea4) reads the
         * frame frequency at base+0x10 and stores it for
         * udelay tick math (ticks = freq * usec / 1e6 at
         * 0x1481bed4).  The APSS window ones mask
         * (0xc0000000, clock lock bits for the count
         * register) leaked into this read, so every udelay
         * ran ~168x long (0xc0000000 / 19.2 MHz) and cold
         * boot crawled in SBL1 delay loops (stage 73:
         * capture still in SBL1 at 4900 s wall).  Report
         * the real 19.2 MHz CNTFRQ (machine CNTFRQ, DTB
         * timer clock-frequency).
         */
        val = sm8250_cntfrq();
    } else if (s->is_timer && (offset == 0x1000 || offset == 0x3000 ||
                        offset == 0x5000)) {
        /*
         * APSS timer count SBL1 delay loops poll at 0x17c21000;
         * advance fast so udelay() terminates, keep bit30/31 set
         * for the clock-enable poll on the same register.  TZ
         * delay 0x1468379c polls the same count at 0x17c25000
         * (second timer frame) until the delta reaches its
         * computed tick target; a constant there hung TZ init
         * right after RPMH TCS setup.
         */
        /*
         * SBL1 get_timestamp() requires two consecutive reads to
         * agree (stable sample), and its UFS polls time out in
         * timer ticks while QEMU completes UFS commands from a
         * bottom half on another thread.  A per-read advance
         * makes those timeouts race host scheduling (the same
         * stock boot nondeterministically timed out mid-scan),
         * so run the count off host time at 1/4 of the nominal
         * 19.2 MHz: ticks are ~0.21 us apart, consecutive reads
         * usually agree, and guest timeouts are ~4x longer in
         * host time than the hardware values SBL1 programmed.
         * Stage 73: CNTFRQ reading the ones mask made udelay
         * ~168x long; fixing CNTFRQ (above) plus the missing
         * DDR PLL lock bit (GCC+0x2000) made SBL1 fast, and
         * a nominal-rate count then broke ABL DXE dispatch
         * (qupv3 Stall phase never completed in 1800 s), so
         * the 1/4 rate stays.
         */
        val = s->ones | sm8250_timer_count();
    } else if (!strcmp(s->name, "sm8250-tcsr") && offset == 0x8000) {
        /*
         * TCSR HW-version register SBL1 chipinfo init reads at
         * 0x01fc8000: chip version = ((reg >> 8) & 0xff) << 16 |
         * (reg & 0xff).  Reading 0 made CPR rail-table lookup
         * (entries keyed 0x10000..0x100ff / 0x20000..0x200ff,
         * version field wildcard 5) find no table and
         * assert-loop in pmic XBL init.  Report SM8250 v2.0;
         * CPR voltage effects are nullified in the PMIC regfile.
         * High halfword is the chip ID SBL1's DDR stage uses
         * to name its config blob
         * "/%04X_%04X_%01X_dcb.bin" (reg>>16, reg&0xff00,
         * LP type): xbl_config carries 6008_0200_1_dcb.bin,
         * so report 0x60080200, not just the version.
         */
        val = (s->regs ? s->regs[offset / 4] : 0) | 0x60080200U;
    } else if ((s->ack_base + offset == 0x0c2630e4ULL ||
                s->ack_base + offset == 0x0c2650e4ULL ||
                s->ack_base + offset == 0x0c2630ecULL ||
                s->ack_base + offset == 0x0c2650ecULL ||
                (s->ack_base + offset >= 0x0c2630a0ULL &&
                 s->ack_base + offset < 0x0c2630e0ULL) ||
                (s->ack_base + offset >= 0x0c2650a0ULL &&
                 s->ack_base + offset < 0x0c2650e0ULL)) &&
               !strcmp(s->name, "sm8250-mmio-ack")) {
        /*
         * TSENS TM status (Samsung tsens2xxx.c, kona.dtsi
         * tsens0/1 TM bases 0x0c263000/0x0c265000; in the
         * catch-all, so keyed by absolute address -- a new
         * ack window would break snapshot vmstate compat).
         * TRDY (+0xe4) BIT(3) is FIRST_ROUND_COMPLETE:
         * reading 0 made every tsens2xxx_get_temp() take
         * the controller-reset path -- 145-line bus-id
         * register dump, SCM TSENS re-init call, hw_init,
         * -EAGAIN -- on every thermal poll (stage 74:
         * 159 dumps in one sec_log ring, "first round not
         * complete0x0" throughout, initcall crawl).
         * SN_STATUS (+0xa0 + hw_id*4) BIT(21) is VALID
         * with a 12-bit temp code in bits11:0 (driver
         * converts code*100 mC); MIN_TEMP (+0xec) valid
         * is BIT(16) with the same code.  Report a fixed
         * 30.0 C (code 300); no thermal model, exact
         * silicon temp is whatever the die is.  Other
         * TRDY/status bits read 0 (no upper/lower/
         * critical trip asserted, consistent with 30 C).
         */
        hwaddr addr = s->ack_base + offset;

        if ((addr & 0xffU) == 0xe4U) {
            val = 1U << 3;
        } else if ((addr & 0xffU) == 0xecU) {
            val = (1U << 16) | 300U;
        } else {
            val = (1U << 21) | 300U;
        }
    } else if (!strcmp(s->name, "sm8250-sec-watchdog") &&
               (offset == 0xc || offset == 0x10)) {
        /*
         * Secure watchdog BARK_TIME/BITE_TIME at 0x0c230000
         * (TZ dbg_cfg +0, programmer 0x1c063f0c): 20-bit tick
         * value, TZ preserves bit31 across the write then polls
         * it set -- hardware sets it when the value latches into
         * the sleep-clock domain.  No such domain in QEMU, so
         * report sync-complete immediately, like PLL lock.
         * No expiry timer: host-time bite would fire during
         * slow TCG boot; bark INTID 516 unmodelled for now.
         */
        val = ((s->regs ? s->regs[offset / 4] : 0) & 0xfffffU) |
              0x80000000U;
    } else if (!strcmp(s->name, "sm8250-cryptobam") &&
               offset == 0x1000) {
        /*
         * BAM revision at cryptobam+0x1000: TZ BAM pipe
         * allocator 0x1c11a40c -> 0x1c087f90 rejects
         * revision 0 (accepted: (rev & 0xf8) == 0x20 or
         * bit rev in 0x3f800fc0), so every HWCE object
         * init failed 0x300001, SHA-256 init returned -1,
         * and sec-data processing dead-looped TZ init
         * with error 0x600037.  Report a revision in the
         * 0x20 family TZ takes the generic path for;
         * exact silicon revision/capability fields are
         * unverified.  Read-only hardware config.
         */
        val = 0x20U;
    } else if (!strcmp(s->name, "sm8250-cryptobam") &&
               offset == 0x1008) {
        /* BAM caps: low byte pipe count (TZ ctx+0),
         * bits14..15 feature field TZ 0x1c087d70 tests
         * for 1.  Exact silicon value unverified. */
        val = 0x4008U;
    } else if (!strcmp(s->name, "sm8250-cryptobam") &&
               offset == 0x36000) {
        /* CE version at 0x01dfa000: TZ HWCE alg check
         * 0x1c04310c takes the legacy path unless
         * version >> 17 >= 0x283.  Exact silicon value
         * unverified; report a version above that gate.
         * Read-only hardware config. */
        val = 0x06000000U;
    } else if (!strcmp(s->name, "sm8250-cryptobam") &&
               offset == 0x36108) {
        /* CE capability bits at +0x108: TZ 0x1c043020
         * maps alg/mode to a required bit (SHA-256 alg
         * 10 / mode 8 needs bit4) and fails HWCE init
         * with 5 when clear, so SHA-256 init returned
         * -1.  Report the feature bits TZ can ask for;
         * exact silicon mask unverified. */
        val = 0x0400007fU;
    } else if (!strcmp(s->name, "sm8250-apss-pdc") &&
               offset == 0x1008) {
        /*
         * APSS PDC sequence-memory capacity at 0x0b201008:
         * TZ LPM-sequence allocator 0x1c0a1e1c reads
         * capacity = (reg >> 14) & 0x3fc and returns 0
         * (caller 0x1c0a1c28 turns that into -4, init
         * 0x1c0a1a04 dead-loops at 0x1c0a1a90) unless the
         * four apss sequences (21+24+24+27 = 102 bytes,
         * entry table at TZ 0x1c16edb0, bases
         * 0x0b000000+0x200000 / 0x17800000+0xa00000 =
         * PDC / RPMh RSC) fit.  The packed sequence bytes
         * land at +0x200000; control regs at +0x4500..
         * +0x5000 are plain regfile.  Report 256 bytes of
         * sequence memory (hardware size unverified; the
         * +0x1004 bits 12..15 resource count TZ loops
         * over at 0x1c0a1dd4 likewise reads 0 for now).
         * Read-only hardware config: writes do not stick.
         */
        val = 256U << 14;
    } else if (!strcmp(s->name, "sm8250-aop-qmp") && offset == 0) {
        /* AOP-ready magic TZ polls; see creation comment.
         * Guest descriptor writes take over once present. */
        val = (s->regs && s->regs[0]) ? s->regs[0] : 0xa0c00c1eU;
    } else if (s->is_rpmh && offset >= 0x80000 && (offset & 0xfff) == 0x94) {
        /*
         * RSC trigger status at 0x18294094/0x18290094: TZ 0x1c0b7a1c
         * writes control +0x90 = ((index >> 2) << 1) | 1
         * then polls status +0x94 for bit index >> 2
         * (observed index 8, control 5, bit2).  Completion
         * is synchronous in QEMU, so report the requested
         * bit set while control bit0 is set.
         */
        uint32_t ctrl = s->regs ? s->regs[(offset - 4) / 4] : 0;

        val = (ctrl & 1U) ? 1U << ((ctrl >> 1) & 0x1fU) : 0;
    } else if (!strcmp(s->name, "sm8250-camcc") &&
               (offset == 0 || offset == 0x1000 || offset == 0x2000 ||
                offset == 0x3000 || offset == 0x4000)) {
        /*
         * CAMCC alpha PLL MODEs (Samsung camcc-kona.c:
         * cam_cc_pll0..4 offsets 0/0x1000/0x2000/0x3000/
         * 0x4000, LUCID/ZONDA; clk-alpha-pll.c MODE bits:
         * OUTCTRL 0, BYPASSNL 1, RESET_N 2, UPDATE 22,
         * UPDATE_BYPASS 23, ACK_LATCH 29, ACTIVE 30,
         * LOCK_DET 31).  Stage 66: cam_cpas probe set
         * slow_ahb rate via cam_cc_pll0 lucid set_rate,
         * which sets UPDATE and, with UPDATE_BYPASS set,
         * requires ACK_LATCH -- plain regfile read it
         * clear, "PLL latch failed", set_rate -EINVAL,
         * soc_enable_resources -22, and the error path
         * NULL-derefed in cam_cpas_node_tree_cleanup.
         * Other side synchronously: ACK_LATCH follows
         * UPDATE, LOCK_DET/ACTIVE follow RESET_N (enable
         * sets BYPASSNL then RESET_N then polls LOCK;
         * disable clears OUTCTRL/RESET_N/BYPASSNL).
         * Guest bits honoured; rate effects nullified.
         * PLL register blocks below +0x5000 are plain
         * regfile, not branch CBCRs (L_VAL at +4 etc.).
         */
        val = s->regs ? s->regs[offset / 4] : 0;
        val &= ~(0x20000000U | 0xc0000000U);
        if (val & (1U << 22)) {
            val |= 0x20000000U;
        }
        if (val & 4U) {
            val |= 0xc0000000U;
        }
    } else if (s->is_gcc && sm8250_gcc_branch_cbcr(offset)) {
        /*
         * GCC branch CBCRs (Samsung gcc-kona.c:
         * gcc_camera_hf_axi_clk 0xb02c,
         * gcc_camera_sf_axi_clk 0xb030,
         * gcc_ufs_card_ice_core_clk 0x75064,
         * gcc_ufs_phy_ice_core_clk 0x77064; stage 68
         * resume: phy ICE disable warned status stuck
         * at 'on', clk-branch.c:98),
         * BRANCH_HALT, clk_branch2_ops; clk-branch.c
         * BRANCH_CLK_OFF BIT(31), disable waits CLK_OFF
         * set).  Stage 66: plain regfile CLK_OFF never
         * set, disable warned "status stuck at 'on'"
         * -EBUSY in cam_cpas resource unwind.  CLK_OFF
         * follows enable bit0 synchronously.
         */
        val = s->regs ? s->regs[offset / 4] : 0;
        val = (val & ~0x80000000U) |
              ((val & 1U) ? 0 : 0x80000000U);
    } else if ((!strcmp(s->name, "sm8250-camcc") &&
                sm8250_camcc_rcg_cmd(offset)) ||
               (!strcmp(s->name, "sm8250-videocc") &&
                sm8250_videocc_rcg_cmd(offset)) ||
               (!strcmp(s->name, "sm8250-npucc") &&
                sm8250_npucc_rcg_cmd(offset)) ||
               (!strcmp(s->name, "sm8250-gpucc") &&
                offset == 0x1120)) {
        /*
         * CAMCC/VIDEOCC/NPUCC RCG2 CMD: see helpers.
         * GPUCC gpu_cc_gmu_clk_src cmd_rcgr 0x1120
         * (Samsung gpucc-kona.c) same semantics:
         * stage 79 SF kgsl_open -> gmu_start ->
         * gmu_enable_clks failed "fail to enable
         * gpucc clk idx 0" / "GMU doesn't boot"
         * because CMD_UPDATE bit0 stuck in plain
         * regfile (clk-rcg2.c update_config -EBUSY),
         * and SF aborted (signal 6) in a loop.
         */
        val = s->regs ? s->regs[offset / 4] : 0;
        val = (val & ~0x80000001U) |
              ((val & 2U) ? 0 : 0x80000000U);
    } else if (!strcmp(s->name, "sm8250-gpucc") &&
               offset == 0x1540) {
        /*
         * GPU CX GDSC hw-ctrl status at 0x3d91540
         * (kona.dtsi gpu_cx_hw_ctrl, the only Kona GDSC
         * with hw-ctrl-addr): gdsc-regulator.c
         * poll_gdsc_status() polls PWR_ON BIT(31) at the
         * hw-ctrl register, not the GDSCR, when hw_ctrl
         * is present.  Plain regfile read 0, so every
         * gpu_cx_gdsc enable timed out (500 us x2,
         * "GDS_HW_CTRL: 0x0"), arm_smmu_power_on failed
         * and gmu_user attach failed; gmu_remove then
         * detached the freed domain and panicked
         * (stage 76).  PWR_ON follows the CX GDSCR
         * SW_COLLAPSE bit0 at +0x106c synchronously,
         * as the GDSCR's own PWR_ON below does; other
         * hw-ctrl bits are guest regfile (exact layout
         * unverified).
         */
        val = s->regs ? s->regs[offset / 4] : 0;
        val = (val & ~0x80000000U) |
              ((s->regs && (s->regs[0x106c / 4] & 1U)) ?
               0 : 0x80000000U);
    } else if ((!strcmp(s->name, "sm8250-gpucc") &&
                (offset == 0x100c || offset == 0x106c ||
                 offset == 0x2000 || offset == 0x2004 ||
                 /* BRANCH_HALT CBCRs (gpucc-kona.c):
                  * gx_gmu 0x1064, cx_gmu 0x1098,
                  * cxo 0x109c; CLK_OFF = !enable. */
                 offset == 0x1064 || offset == 0x1098 ||
                 offset == 0x109c)) ||
               (!strcmp(s->name, "sm8250-dispcc") &&
                (offset == 0x2080 || offset == 0x3000 ||
                 offset == 0x10000)) ||
               (!strcmp(s->name, "sm8250-videocc") &&
                sm8250_videocc_branch_cbcr(offset)) ||
               (!strcmp(s->name, "sm8250-npucc") &&
                sm8250_npucc_branch_cbcr(offset)) ||
               (!strcmp(s->name, "sm8250-camcc") &&
                (sm8250_camcc_branch_cbcr(offset) ||
                 /* CAMCC GDSCRs (kona.dtsi qcom,gdsc):
                  * bps 0x7004, ipe_0 0x8004, sbi 0x9004,
                  * ife_0 0xa004, ife_1 0xb004, titan_top
                  * 0xc144.  GDSCR bit0 SW_COLLAPSE, bit31
                  * PWR_ON = !SW_COLLAPSE -- same read
                  * formula as CBCR CLK_OFF = !enable.
                  * Stage 75: titan_top was plain regfile,
                  * cam_cpas regulator enable timed out
                  * 0x0, error path NULL-derefed. */
                 offset == 0x7004 || offset == 0x8004 ||
                 offset == 0x9004 || offset == 0xa004 ||
                 offset == 0xb004 || offset == 0xc144)) ||
               (!strcmp(s->name, "sm8250-videocc") &&
                offset == 0xc98)) { /* mvs1c_gdsc, as above */
        /*
         * GPUCC branch CBCRs at +0x100c/+0x106c and the
         * GPU SMMU clock CBCR/CMD at +0x2000/+0x2004
         * (HYP clock table entry gpucc_gpu_smmu_clk
         * 0x3d92000, parent 0x3d92004; HYP clock enable
         * clears bit0 at +0x2004 and waits bit31 set
         * 0x80063ef8, then sets bit0 at +0x2000 and waits
         * bit31 clear 0x80063d58 -- regfile bit31 never
         * set, so SMMU clock lock returned -1 and
         * VMManagerInit panicked): bit0 is
         * CLK_ENABLE, bit31 is CLK_OFF, i.e. bit31 reads
         * as the inverse of bit0.  TZ GPU clock init
         * clears bit0 at +0x100c and polls bit31 set
         * (0x1c0b5fc8, unbounded tbz), and polls bit31
         * set at +0x106c (0x1c0b5e04, 10000-try); later
         * TZ init (0x1c0b6310, after pimem) sets bit0 at
         * +0x100c and polls bit31 clear (0x1c0b6350,
         * unbounded tbnz), which a constant bit31-set
         * model never satisfies.  No clock tree in QEMU;
         * the branch follows the enable bit
         * synchronously, other guest bits honoured.
         * CAMCC/VIDEOCC/NPUCC branch CBCRs follow the
         * same rule at every offset except the PLL MODE
         * candidates at +0/+0x1000 (stage 55: LMH NPU
         * init disables the branch at NPUCC +0x1004 via
         * ClockDxe helper 0x9b37614c and polls CLK_OFF
         * unbounded; descriptor table also lists
         * VIDEOCC +0xd18/+0xbf8/+0xd98.  Exact CBCR vs
         * RCG CMD classification per offset is
         * unverified; an RCG update poll in these
         * windows would need its offset exempted like
         * DISPCC).  Stage 73 ABL trace: ClockDxe
         * disables GCC 0x9004/0x75004, GPUCC 0x3004 and
         * CAMCC 0xc144 (write 0) then polls each
         * 10000 times for CLK_OFF; plain regfile never
         * sets it, so DXE dispatch burned >1800 s in
         * Stall loops and cold capture never reached
         * kernel entry.  0xc144 is titan_top GDSCR
         * (above), not a CBCR; PWR_ON formula coincides.
         */
        val = s->regs ? s->regs[offset / 4] : 0;
        val = (val & ~0x80000000U) |
              ((val & 1U) ? 0 : 0x80000000U);
    } else if ((!strcmp(s->name, "sm8250-dispcc") &&
                (offset == 0 || offset == 0x1000)) ||
               (!strcmp(s->name, "sm8250-npucc") &&
                (offset == 0 || offset == 0x400)) ||
               (!strcmp(s->name, "sm8250-gpucc") &&
                offset == 0x100) ||
               (!strcmp(s->name, "sm8250-videocc") &&
                (offset == 0x42c || offset == 0x7d0))) {
        /*
         * DISPCC PLL0/PLL1 MODE (descriptor bases
         * 0x0af00000/0x0af01000 in ClockDxe data, stage
         * 52 probe168): Stromer PLL enable HAL
         * (ClockDxe img+0x1125c) writes +0x38 = 1, sets
         * MODE bit2, polls MODE bit31 (lock) with a
         * 200-try timeout, then sets MODE bit0;
         * IsEnabled (img+0x11324) tests (MODE & 5) == 5.
         * Regfile bit31 never set, so disp_cc_pll0
         * enable returned false and Clock_SourceOn
         * asserted ClockSources.c:302 (GUID
         * 4DB5DEA6-... = ClockDxe).  Lock follows the
         * bit2 enable synchronously; guest bits
         * honoured.  Same HAL vtable serves CAMCC/GPUCC
         * PLLs.  Stage 73: with SBL1 udelay fixed
         * (CNTFRQ), ABL reached ClockDxe fast enough
         * to assert on npu_cc_pll1 (descriptor base
         * 0x09980400, assert probe stack
         * "ClockSources.c +302") in a reset cycle --
         * the old SBL1 crawl had masked it by never
         * reaching ABL in the capture window.  NPUCC
         * PLL0/PLL1 offsets 0/0x400, GPUCC PLL1 0x100,
         * VIDEOCC PLL0/PLL1 0x42c/0x7d0 (Samsung
         * npucc/gpucc/videocc-kona.c alpha PLL offsets)
         * follow the same lock rule.
         *
         * Stage 79: the kernel's lucid alpha-PLL
         * set_rate (Samsung clk-alpha-pll.c
         * alpha_pll_lucid_set_rate) sets MODE
         * PLL_UPDATE bit22 with PLL_UPDATE_BYPASS
         * bit23 (set by clk_lucid_pll_configure) and
         * requires ALPHA_PLL_ACK_LATCH bit29, else
         * "PLL latch failed" -EINVAL.  disp_cc_pll1
         * set_rate to 600 MHz (core_clk 300 MHz =
         * PLL1/2, dispcc-kona.c ftbl) failed that
         * way, so sde_power_resource_init failed
         * -22, msm_drm master bind failed -22, no
         * DRM card/connector existed, and the QTI
         * composer null-derefed in
         * HWCSession::InitSupportedDisplaySlots
         * ("Failed to create CoreInterface"),
         * crash-looping SurfaceFlinger.  ACK_LATCH
         * follows UPDATE synchronously, as CAMCC
         * stage 67; guest bits honoured.
         */
        val = s->regs ? s->regs[offset / 4] : 0;
        val = (val & ~0xa0000000U) |
              ((val & 4U) ? 0x80000000U : 0) |
              ((val & (1U << 22)) ? (1U << 29) : 0);
    } else if (!strcmp(s->name, "sm8250-aop-shared") && offset == 0xc) {
        /* AOP DALCFG pointer; see r8q_aop_dalcfg_build(). */
        val = s->regs ? s->regs[offset / 4] : 0;
        if (!val && r8q_aop_dalcfg_build()) {
            val = R8Q_AOP_DALCFG_BLOB;
        }
    } else if (!strcmp(s->name, "sm8250-sec-watchdog") && offset == 0) {
        val = 0; /* RST/pet: write-only */
    } else if (s->is_rpmh && (offset & 0xffff) == 0xc) {
        /*
         * RPMh RSC DRV_PRNT_CHLD_CONFIG at each DRV base
         * (0x18200000 + drv * 0x10000) + 0xc: per-DRV TCS
         * count in 6-bit fields at shift 6 * drv, commands
         * per TCS (NCPT) in bits 31:27 (mainline
         * rpmh-rsc.c).  TZ RPMH init (0x1c0a7500, config
         * entry at 0x1c16f830: drv0 base 0x18200000)
         * reads it twice (0x1c0a861c: & 0x3f = drv0 TCS
         * count; 0x1c0a866c: >> 27 = NCPT) and asserts
         * count >= 4, NCPT >= 16, matching the 4 TCS x 16
         * commands its entry configures; reading 0 from
         * the regfile assert-failed into err_fatal, whose
         * DAIF unmask took an IRQ into an unmapped vector
         * page (fetch-fault loop at 0x74ec11200).  Report
         * exactly the slots TZ configures and QEMU's
         * accept-and-complete TCS model implements.
         * ABL RpmhDxe (stage 43) configures drv2
         * (APSS, base 0x18200000, type 2): its entry
         * requires TCS count >= 8 and NCPT >= 16
         * (rpmh_image_os.c assert at 0x9b3b21d4,
         * fields read at 0x1822000c bits 12..17 and
         * 31..27); reporting drv2 count 0 assert-failed
         * into DebugPrint(NULL) / ERROR C90000002:
         * V03000007 GUID CB29F4D1-... (RpmhDxe) and
         * SoC reset.  Report 8, the count ABL
         * configures; exact silicon count unverified.
         * Other DRV fields read 0 (unverified).
         * Read-only hardware config: writes do not stick.
         */
        val = (16U << 27) | (8U << 12) | 4U;
    } else if (s->is_rpmh && offset < 0x40000 &&
               (offset & 0xffff) >= 0xd18 &&
               ((offset & 0xffff) - 0xd18) % 0x2a0 == 0 &&
               ((offset & 0xffff) - 0xd18) / 0x2a0 <
                   ((offset >> 16) == 2 ? 8U : 4U)) {
        /*
         * TCS STATUS at drv base + 0xd00 (TCS block) +
         * tcs * 0x2a0 + 0x18: zero while busy, bit0 set
         * when idle (mainline rpmh-rsc.c RSC_DRV_STATUS;
         * TZ 0x1c0a8b4c reads & 1, its caller 0x1c0a8c28
         * returns -9 when clear and the init walk
         * 0x1c0a7708 asserts success).  QEMU TCS commands
         * complete synchronously (accept-and-complete), so
         * every modelled TCS (drv0-3, 4 TCS each, drv2
         * 8, per the config register above) reads idle.
         */
        val = (s->regs ? s->regs[offset / 4] : 0) | 1U;
    } else if (!strcmp(s->name, "sm8250-llcc-icbcfg")) {
        /*
         * LLCC icbcfg address-map block (TZ /dev/icbcfg/boot;
         * icbcfg_info in tz.mbn: chip 0x5d, 6 regions, 4 copies
         * at bank stride 0x80000, 36-bit addresses, type 1).
         * Layout decoded from TZ populate 0x1c0b95d0,
         * consistency 0x1c0b9300, validate 0x1c0b94c4 and
         * get-info 0x1c0b91e0: header bits 4..9 are a
         * per-region flag; entry i (16 B at +4) is
         * {size_lo, size_hi[3:0], end_lo, end_hi[3:0]}.
         * Populate builds {base = previous end, size, flag};
         * validate checks only flag-clear entries for
         * increasing non-overlapping ranges, and get-info
         * accumulates flag-clear entries into a range that a
         * flag-set entry closes.  On hardware DSF/DDR init
         * programs the interleave regions; that training is
         * nullified here, so report the map the emulated DRAM
         * implements: a flag-clear group covering
         * 0..0x80000000 then DRAM 0x80000000..0x280000000
         * (8 GiB), closed by flag-set regions above DRAM.
         * Get-info then yields the single DRAM range
         * {0x80000000, 0x200000000} TZ boot init
         * 0x1c060cfc copies into its containment table;
         * with every flag set (the previous model) the table
         * stayed empty and AC heap registration failed
         * error 43.  Writes stick in the regfile and read
         * back ORed, so guest programming is honoured,
         * never skipped.
         */
        static const struct {
            uint64_t size, end;
        } icbcfg_regions[6] = {
            { 0x080000000ULL, 0x080000000ULL },
            { 0x200000000ULL, 0x280000000ULL },
            { 0x080000000ULL, 0x300000000ULL },
            { 0x100000000ULL, 0x400000000ULL },
            { 0x100000000ULL, 0x500000000ULL },
            { 0x100000000ULL, 0x600000000ULL },
        };
        uint32_t reg = s->regs ? s->regs[offset / 4] : 0;

        if (offset == 0) {
            /* Regions 2..5 flag-set: they close/skip the group. */
            val = reg | (0x3cU << 4);
        } else if (offset >= 4 && offset < 4 + 6 * 16 &&
                   (offset & 3) == 0) {
            unsigned i = (offset - 4) / 16;
            unsigned f = (offset - 4) % 16;
            uint64_t addr = f >= 8 ? icbcfg_regions[i].end
                                   : icbcfg_regions[i].size;

            val = reg | (uint32_t)(addr >> ((f & 4) ? 32 : 0));
        } else {
            val = reg;
        }
    } else if (!strcmp(s->name, "sm8250-llcc") &&
               (offset & 0xffff) == 0x802c) {
        /* LLCC instance status: low 5 bits read complete. */
        val = (s->regs ? s->regs[offset / 4] : 0) | 0x1fU;
    } else if (!strcmp(s->name, "sm8250-llcc") &&
               (offset & 0xffff) == 0x641c) {
        /*
         * DDR DCC-monitor status at instance+0x641c: SBL1
         * aborts unless the low 16 bits all read set
         * (observed 0x099641c in DRAM DCC step).
         */
        val = (s->regs ? s->regs[offset / 4] : 0) | 0xffffU;
    } else if (!strcmp(s->name, "sm8250-llcc") &&
               (offset & 0xffff) == 0x8070) {
        /*
         * LLCC instance state: 2 after SBL1 issues command
         * 0x1d at +0x8020, 0 otherwise (both polled).
         */
        val = (s->regs && s->regs[offset / 4] == 0x1dU) ? 2U : 0;
    } else if (!strcmp(s->name, "sm8250-llcc-broadcast") &&
               (offset & 0x3ffff) == 0x39fbc) {
        /* DDR PHY status bit18 SBL1 polls set. */
        val = (s->regs ? s->regs[offset / 4] : 0) | (1U << 18);
    } else if (!strcmp(s->name, "sm8250-llcc-broadcast") &&
               ((offset & 0x3ffff) == 0x38d10 ||
                (offset & 0x3ffff) == 0x38d30 ||
                (offset & 0x3ffff) == 0x38d50)) {
        /*
         * DDR PHY PLL-cal done bit0 SBL1 polls set: three
         * PLLs at instance+0x38d00+{0x10,0x30,0x50}, instance
         * stride 0x80000/channel masked out by 0x3ffff.
         */
        val = (s->regs ? s->regs[offset / 4] : 0) | 1U;
    } else if (!strcmp(s->name, "sm8250-llcc-broadcast") &&
               ((offset & 0x3ffff) == 0x38d18 ||
                (offset & 0x3ffff) == 0x38d38 ||
                (offset & 0x3ffff) == 0x38d58)) {
        /*
         * DDR PHY PLL-cal result at instance+0x38d58 (and
         * +0x38d38/+0x38d18 for the other PLLs): SBL1 masks
         * &0x3ff, splits two 5-bit cal fields, and logs a
         * TRN_ISSUE (codes 0x28..0x2d) when the high field
         * (or the whole value when <=0x1f) reaches 12.
         * QEMU RAM needs no PLL, so report a cal code under
         * that limit (high field 8, low field 16); training
         * effects nullified.
         */
        val = (s->regs ? s->regs[offset / 4] : 0) | 0x110U;
    } else if (!strcmp(s->name, "sm8250-ddrss") && offset == 0x10004) {
        /* DSF shared-struct magic SBL1 checks at 0x09060004. */
        val = 0x009c080eU;
    } else if (!strcmp(s->name, "sm8250-ddrss") && offset == 0x8) {
        /* DDRSS status bit0 SBL1 polls at 0x09050008. */
        val = (s->regs ? s->regs[offset / 4] : 0) | 1U;
    } else if (!strcmp(s->name, "sm8250-ddrss") && offset == 0x6c) {
        /*
         * DDRSS mailbox response at 0x0905006c echoes the
         * command written to +0x68 with bits masked and 0xf0
         * set; SBL1 polls for exactly that value.
         */
        val = ((s->regs ? s->regs[0x68 / 4] : 0) & 0xf8ff0000U) | 0xf0U;
    } else if (s->is_prng && offset == 0x140) {
        val = 1u << 25; /* SBL1 polls ready, bit26 = error */
    } else if (s->tz_smmu && offset == 0x20) {
        /*
         * TZ SMMU (SMMUv2) IDR0 at base+0x20, read by TZ
         * 0x1c1152c4 into ctx+8 (low byte, stream mapping
         * groups) and ctx+0xd (bits 9..12, stream-ID size
         * shift).  These bases were in the catch-all, so
         * IDR0 read 0: phase-1 init passed (no stream check
         * there), but phase-2 stream config 0x1c1156d4
         * rejected stream 1 of id 40 (base 0x1e30000) with
         * error 5, dead-looping TZ init at 0x1c0c2e7c
         * (0x70007f).  Report the per-instance group count
         * from TZ's own ctx table (0x1c15e008, +8 field)
         * and a 6-bit stream-ID size (streams up to 48 are
         * configured for id 40); exact silicon IDR values
         * are unverified.  Read-only: writes do not stick.
         * No translation enforcement in QEMU; SMR/S2CR/CBA2R
         * programming at +0x800/+0xc00/+0xe00 is regfile.
         */
        val = s->numsmrg | (6U << 9);
    } else if (s->tz_smmu && offset == 0x24) {
        /* IDR1: TZ ctx+0xc = bits 8..11, must be 5..7 or
         * init 0x1c1150d4 errors (6 = 2 groups at +0x80). */
        val = 6U << 8;
    } else if (s->tz_smmu && (offset == 0x28 || offset == 0x34)) {
        /* IDR2/IDR7: TZ ctx+0xe/+0xa, no check observed. */
        val = 0;
    } else if (s->tz_smmu && offset >= 0x3ec && offset <= 0x3fc &&
               !(s->regs && s->regs[offset / 4])) {
        /* xPU ID decode, as in the smmu-ack windows: the
         * 0x1dc0000 TZ SMMU base is also an XBL_SEC xPU
         * base, and this window wins over that ACK. */
        static const uint32_t idr[5] = {
            0x0000003f, 0x00000000, 0x003f003f, 0x003f0002, 0x00000000
        };

        val = idr[(offset - 0x3ec) / 4];
    } else if (s->tz_smmu && offset >= 0x900 && offset < 0x928) {
        /* xPU group-enable bitmap, as in smmu-ack.  Aliases
         * SMR(64..); TZ configures at most stream 48. */
        val = offset == 0x900 ? 1U : 0;
    } else if (s->hyp_smmu && offset == 0x20) {
        /*
         * Apps SMMU (0x15000000) IDR0/IDR1/IDR2, read by
         * HYP SMMU driver (accessors 0x80058a04/18/2c).
         * IDR1 low byte is NUMCB: VirtBuff init
         * 0x8005cc7c mallocs NUMCB*4 for the VCBAR table
         * and reading 0 made the pool return NULL for a
         * zero-size request, failing SMMU init, then
         * VMManagerInit (level-4 log, dead-loop
         * 0x80045848).  IDR0 low byte NUMSMRG must cover
         * the 87 reserved stream groups in HYP's
         * APPS_TCU table (dev init err 4 at 0x8005dba4
         * when 64) and CB indices are capped at 0x5f in
         * HYP code, hence 128/96; IDR0 bit27 gates the
         * free-stream-group scan in 0x8005d12c (clear,
         * assignment decrements group 0 to -1, err 4).
         * Exact silicon IDR values unverified.  No
         * translation enforcement; SCR/SMR/S2CR/CBAR
         * programming is regfile.
         *
         * The kernel arm-smmu driver (Samsung source
         * drivers/iommu/arm-smmu.c device_cfg_probe,
         * arm-smmu-regs.h) also reads this IDR0: without
         * S1TS (bit30) / S2TS (bit29) it returns -ENODEV
         * ("no translation support!"), so no iommu domain
         * exists for any camera context bank,
         * cam_populate_smmu_context_banks fails before
         * cb_init_count advances, and cam_smmu_get_handle
         * strcmp()s the still-NULL name of an unpopulated
         * bank (stage-70 panic in cam_hw_cdm_probe).
         * Kona apps/GPU SMMUs do stage-1 (kernel) under
         * stage-2 (HYP), hence S1TS|S2TS|NTS (bit28);
         * bit27 is SMS, as HYP's scan already required.
         */
        /* NUMSIDB (bits 9..12) must cover Kona stream IDs;
         * 6 gave mask 0x3f and arm-smmu rejected most
         * masters ("stream ID out of range").  Stage 71
         * used 13 bits for DT cells up to 0x1830, but
         * vidc non_secure_cb is stream 0x2100 and camera
         * iommus reach 0x2480 (kona-camera.dtsi), so
         * 13 bits (mask 0x1fff) rejected vidc, its iommu
         * domain stayed NULL and msm_vidc_probe BUGged in
         * iommu_set_fault_handler (stage 75).  14 bits
         * covers 0x3fff.  Exact silicon NUMSIDB
         * unverified; HYP aperture split is IDR1, not
         * IDR0, so resume needs no recapture for this. */
        val = 128U | (14U << 9) | (0xfu << 27);
    } else if (s->hyp_smmu && offset == 0x24) {
        /* IDR1 NUMCB | NUMS2CB<<16 | NUMPAGENDXB<<28.
         * NUMPAGENDXB sets the global/CB aperture split
         * (arm-smmu.c: cb_base = base + reg_size/2, and
         * it warns when IDR1 disagrees): apps reg is
         * 1 MiB so split 0x80000 needs NUMPAGENDXB 6
         * (1<<(6+1)<<12), GPU reg 64 KiB needs 2.
         * HYP SMMUMapCBAperture maps the HLOS CB aperture
         * at base+(2<<NUMPAGENDXB)<<12, size
         * (NUMCB-reserved)<<12, and virtualizes IDR1 low
         * byte to NUMCB-reserved for the kernel; NUMS2CB
         * passes through, so 0 (reserved already
         * subtracted).  NUMCB bounded by DT CB IRQs:
         * apps 96, GPU 8 (arm-smmu.c probe fails above).
         * Stage-71 fault was a stale kernel-entry snapshot
         * captured with NUMPAGENDXB=0: HYP had mapped the
         * aperture at base+0x2000, kernel CB writes at
         * base+0x80000 stage-2 faulted.  Recapture after
         * any IDR change. */
        val = s->numcb | (s->numpagendxb << 28);
    } else if (s->hyp_smmu && offset == 0x28) {
        /*
         * IDR2: IAS/OAS/UBS fields (bits 0/4/8) encode
         * address sizes (5 = 48 bits) and PTFS_4K is
         * bit12 (arm-smmu-regs.h).  Reading 0 gave the
         * kernel 32-bit VA and no AArch64 page-table
         * format; exact silicon values unverified.
         */
        val = 5U | (5U << 4) | (5U << 8) | (1U << 12);
    } else if (s->hyp_smmu && offset == 0x34) {
        val = 0; /* IDR7 */
    } else if (s->smmu_idr && offset == 0x9044) {
        /* LLCC status bit7 SBL1 polls at 0x88e7044. */
        val = (s->regs ? s->regs[offset / 4] : 0) | 0x80U;
    } else if (s->smmu_idr && (offset & 0x1fff) >= 0x3ec &&
               (offset & 0x1fff) <= 0x3fc &&
               !(s->is_xpu && offset >= 0x1000) &&
               !(s->regs && s->regs[offset / 4])) {
        /*
         * SMMU/xPU ID registers XBL_SEC parses at base+0x3ec..:
         * +0x3f8 low bits = version 2, bits16.. = context banks-1;
         * +0x3ec low byte = stream IDs-1.  Plausible SM8250 values.
         */
        static const uint32_t idr[5] = {
            0x0000003f, 0x00000000, 0x003f003f, 0x003f0002, 0x00000000
        };

        val = idr[((offset & 0x1fff) - 0x3ec) / 4];
        if (s->is_xpu && (offset & 0x1fff) == 0x3f8 &&
            s->xpu_regions) {
            /* TZ ctx max-region = bits16.. + 1; TLMM xPUs
             * program 206 regions, past the generic 64. */
            val = ((s->xpu_regions - 1) << 16) |
                  (s->xpu_type ? s->xpu_type : 2);
        }
        if (s->is_xpu && (offset & 0x1fff) == 0x3f0 &&
            s->xpu_mode) {
            /*
             * TZ ctx+0x26 low bits = IDR+0x3f0[1:0] (ctx
             * decode 0x1c117e10).  Region programming
             * 0x1c117540 rejects mode 2/3 entries (error 7)
             * unless that field is at least mode-1, so an
             * instance whose TZ region table contains a
             * mode-3 entry (flags 0x21, e.g. id 58 group 4
             * at 0x962e000, full-range 0xffffffff) must
             * report at least 2 here; reading 0 dead-looped
             * TZ xPU init at entry 21 (0x70007e).  The
             * disable_xpu_ac devcfg property is 0 on stock
             * and does not skip the entry.  Exact silicon
             * value (2 vs 3) unverified.
             */
            val = s->xpu_mode;
        }
    } else if (s->smmu_idr && (offset & 0x1fff) >= 0x900 &&
               (offset & 0x1fff) < 0x928 &&
               !(s->is_xpu && offset >= 0x1000) &&
               !(s->regs && s->regs[offset / 4])) {
        /*
         * xPU group-enable bitmap at base+0x900 (10 words max,
         * XBL_SEC 0x146a75fc copies it, 0x146a3ca4 iterates the
         * set bits looking for a group matching a load range).
         * PBL configures/enables the groups on hardware and
         * leaves XBL_SEC in already-configured mode (global
         * 0x146ac118 = 2, fabricated by the PBL stub), so the
         * bitmap must read enabled here: with zeros no group
         * matches and the APDP DRAM segment load
         * (0x80633000-0x80636000, xPU id 46) dies in XBL_SEC
         * fatal 0x37.  Only group 0 reads enabled (the exact
         * PBL group assignment is unverified; one enabled
         * group is enough for the range match, whose
         * programming call is a no-op in already-configured
         * mode).  No xPU enforcement in QEMU; writes cannot
         * clear the bit.  Offset is masked to the 0x2000
         * stride between neighbouring xPU bases in the
         * XBL_SEC resource table (0x146aa530): the 64 KiB
         * ACK windows overlap, so e.g. QSEE id 0x27 at
         * 0x61c000 is reached through the 0x616000 window
         * at +0x63ec/+0x6900; unmasked, IDR/bitmap read
         * zero and XBL_SEC died in fatal 0x37 in QSEE auth.
         * Shrinking the window instead breaks early polls
         * above +0x2000 that rely on ACK ones.  (TZ xPU
         * bases 0x1000 apart, e.g. 0x1dc0000/0x1dc1000,
         * get their own priority windows below; masking
         * to 0x1000 would alias region regs at +0x1900
         * onto this bitmap and break readback verify.)
         */
        val = (offset & 0x1fff) == 0x900 ? 1U : 0;
    } else if (s->is_spmi_apid && quirks_enabled("spmi-arbiter-irq") &&
               (offset & 0xffff) >= 0x100 && (offset & 0xffff) <= 0x108 &&
               ((offset & 0xffff) & 3) == 0) {
        unsigned ch = offset / 0x10000;

        val = (offset & 0xffff) == 0x100 ?
              sm8250_spmi_acc_enable[ch] :
              (offset & 0xffff) == 0x104 ?
              sm8250_spmi_irq_status[ch] : 0;
    } else if (s->name && !strcmp(s->name, "sm8250-spmi-ee2") &&
               quirks_enabled("spmi-arbiter-irq") && offset < 0x10000) {
        /* EE0 owner-accumulation bitmap, 512 APIDs. */
        unsigned word = offset / 4, ch;

        val = 0;
        if (word < 16) {
            for (ch = word * 32; ch < word * 32 + 32; ch++) {
                if (sm8250_spmi_acc_enable[ch] &&
                    sm8250_spmi_irq_status[ch]) {
                    val |= 1U << (ch & 31);
                }
            }
        }
    } else if (s->is_spmi_ee && (offset & 0x7f) >= 0x18 &&
               (offset & 0x7f) < 0x20 && s->regs) {
        /* SPMI read data must be exact, not ORed with status ones. */
        val = s->regs[offset / 4];
    } else if (s->regs && offset / 4 < s->size / 4) {
        val = s->regs[offset / 4] | s->ones;
    } else if (s->sparse) {
        val = GPOINTER_TO_UINT(g_hash_table_lookup(
                  s->sparse, GUINT_TO_POINTER((guint)(offset / 4)))) |
              s->ones;
    } else {
        val = s->ones;
    }
    if (!(s->is_timer && (offset == 0x1000 || offset == 0x3000 ||
                        offset == 0x5000)) &&
        !strstr(s->name, "spmi") && !strstr(s->name, "mmio-ack") &&
        !strstr(s->name, "qce")) {
        qemu_log_mask(LOG_UNIMP, "%s@%#llx: read  %#06" HWADDR_PRIx
                      " -> %#010x\n", s->name,
                      (unsigned long long)s->ack_base, offset, val);
    }
    {
        const char *kind = sm8250_ack_strict_kind(s);

        if (kind && r8q_strict_ack_access(s->name, kind, offset, size,
                                          false, val) &&
            s->is_gcc && offset == 0x89004) {
            val &= ~0x80000000U; /* injected gcc:pll-nolock */
        }
    }
    /*
     * Sub-word reads return the addressed byte lane, matching
     * the lane-merge on the write side; returning the whole
     * word corrupts byte-wise readers of buffer-like windows
     * (observed: XBL_SEC hashing a DALCFG buffer).
     */
    if (size < 4) {
        val = (val >> ((offset & 3) * 8)) & ((1u << (size * 8)) - 1);
    }
    return val;
}

/*
 * SPMI PMIC register file behind the arbiter EE/APID channel
 * windows.  SBL1 command word (observed): bit27 = read,
 * bit26 = write, bits4..11 = register address low byte (the
 * peripheral is selected by the channel), bits0..3 = length-1.
 * Read channels are in the EE window at channel*0x80 (command
 * +0, status +8, data +0x18); write channels are in the APID
 * window at channel*0x10000 (command +0, status +8, data
 * +0x10).  The arbiter PPID mapping registers at +0x900+ch*4
 * (written by SBL1 itself, observed) encode slave in
 * bits16..19 and peripheral in bits8..15, so registers are
 * keyed by (slave, peripheral, address) like real SPMI.
 * Unwritten registers read as 1, matching the old
 * accept-and-complete behaviour.  Presets are the values
 * SBL1 checks: PMIC probe (peripheral 1 addr 0x04=0x51,
 * 0x05=0x1e; peripheral 10 addr 0x04=0x01, 0x05=0x06 for
 * model 0x24) on even slaves 0,2,4, PBS RAM size
 * (peripheral 0x70 addr 0x00=0, 0x01=3, 0x04=0x16), and PON/status
 * (slave 0 peripheral 8 addr 0x8c bit4, 0xda bit2) at
 * sbl1_hw.c:566-568.  These are placeholders for the real
 * PM8150-family register maps, not verified hardware values.
 */
static uint8_t sm8250_pmic_regs[16][256][256];

static void sm8250_pm8150l_gpio_identity(void)
{
    unsigned slave;

    for (slave = 0; slave < 12; slave++) {
        sm8250_pmic_regs[4][0xc0 + slave][0x04] = 0x10;
        sm8250_pmic_regs[4][0xc0 + slave][0x05] = 0x10;
    }
    /*
     * MV pads (subtype 0x11, num_sources=2): stock DTBO
     * states set power-source=<1> on PM8150 gpio9/10
     * (hall/usb2_vbus), PM8150L gpio8/11 (sde_fg_err/
     * chg_int), PM8150B gpio5 (haptics_boost).  LV
     * subtype there makes pin_config_group_set fail
     * -EINVAL before any register write (mainline
     * pinctrl-spmi-gpio pmic_gpio_config_set; run119
     * group 8/4 failures, hall -22).  Other DTBO pins
     * use power-source=<0>, consistent with LV;
     * unreferenced pins unverified.
     */
    sm8250_pmic_regs[0][0xc8][0x05] = 0x11;
    sm8250_pmic_regs[0][0xc9][0x05] = 0x11;
    sm8250_pmic_regs[4][0xc7][0x05] = 0x11;
    sm8250_pmic_regs[4][0xca][0x05] = 0x11;
    /*
     * MAX77705 chg_int on PM8150L gpio11 (periph 0xca):
     * status +0x08 bit7 valid, bit0 pin level (DDR strap
     * convention above).  Seed high = IRQ deasserted
     * (active-low line, no pending charger event); the
     * unwritten 0x01 left bit7 clear.  GENI MAX77705
     * INT drives this level via sm8250_max77705_int_n.
     */
    sm8250_pmic_regs[4][0xca][0x08] = 0x81;
    /* PM8150B identity omitted: run121 A/B pending. */
}
/*
 * PBS RAM behind peripheral 0x70: SBL1 sets a mode/pointer
 * via addr 0x40..0x42, then streams image words through
 * addr 0x48 (write) / 0x4c (read) and verifies readback
 * (pm_pbs_ram_image_verify).  Model an auto-incrementing
 * word RAM per slave, pointer reset on pointer-register
 * writes.
 */
static uint32_t sm8250_pbs_ram[16][8192];
static unsigned sm8250_pbs_ptr[16];
static uint32_t sm8250_spmi_map[512];
static bool sm8250_pmic_init_done;

static void sm8250_pmic_init(void)
{
    unsigned slave;

    if (!sm8250_pmic_init_done) {
        memset(sm8250_pmic_regs, 1, sizeof(sm8250_pmic_regs));
        if (quirks_enabled("spmi-arbiter-irq")) {
            /*
             * QPNPINT regs (mainline spmi-pmic-arb.c):
             * RT_STS 0x10, LATCHED_CLR 0x14, EN_SET 0x15,
             * EN_CLR 0x16, LATCHED_STS 0x18 reset clear;
             * the unwritten-1 regfile would report a
             * latched+enabled irq0 on every peripheral.
             */
            unsigned sl, pe;

            for (sl = 0; sl < 16; sl++) {
                for (pe = 0; pe < 256; pe++) {
                    sm8250_pmic_regs[sl][pe][0x10] = 0;
                    sm8250_pmic_regs[sl][pe][0x14] = 0;
                    sm8250_pmic_regs[sl][pe][0x15] = 0;
                    sm8250_pmic_regs[sl][pe][0x16] = 0;
                    sm8250_pmic_regs[sl][pe][0x18] = 0;
                }
            }
        }
        for (slave = 0; slave < 6; slave += 2) {
            /* Chip subtype @revid+5: PM8150 0x1e, PM8150B 0x20,
             * PM8150L 0x1f (mainline qcom-spmi-pmic.c). */
            static const uint8_t subtype[3] = { 0x1e, 0x20, 0x1f };
            sm8250_pmic_regs[slave][1][0x04] = 0x51;
            sm8250_pmic_regs[slave][1][0x05] = subtype[slave / 2];
            sm8250_pmic_regs[slave][10][0x04] = 0x01;
            sm8250_pmic_regs[slave][10][0x05] = 0x06;
            sm8250_pmic_regs[slave][0x70][0x00] = 0x00;
            sm8250_pmic_regs[slave][0x70][0x01] = 0x03;
            sm8250_pmic_regs[slave][0x70][0x04] = 0x16;
        }
        /*
         * Regulator peripherals from SBL1's own scan bitmap
         * (devcfg prop131, observed): PM8150 slave1 SMPS ctl
         * triplets 0x14..0x2f step 3 (10 rails), LDO 0x40..0x51
         * (18); PM8150L slave5 SMPS 0x14..0x29 step 3 (8),
         * LDO 0x40..0x4a (11).
         *
         * These are 510-generation regulators, not the older
         * FTS_CTL/LDO subtypes first preset here: with SMPS
         * subtype 0x08 SBL1's creator (0x14829114) passed its
         * entry check (type 0x1c, subtype & 0xfc == 8) and
         * allocated, then assert-looped at 0x148292bc on its
         * second check (type 0x1c requires subtype >= 0x0a;
         * type 0x03 requires subtype 0x0a).  Mainline
         * qcom_spmi-regulator.c 510 subtypes: FTSMPS_510
         * type 0x1c/subtype 0x0b, HFSMPS_510 type
         * 0x03/subtype 0x0a, LDO_510 type 0x04/subtypes
         * 0x6a..0x7d (SBL1 LDO creator likewise asserts
         * subtype < 0x30, new layout at >= 0x53).  PM8150 is
         * 8x FTS510 + 2x HFS510 (S4/S5, rails 4/5) + 18x
         * LDO510.  PM8150L HFS/FTS split and per-rail LDO
         * current classes are unverified placeholders: all
         * FTS510, LDO N600_510 (0x6b).  Hardware effect
         * nullified: writes stick, reads ack.
         */
        {
            static const struct { unsigned slave, smps, ldo; } pm[2] = {
                { 1, 10, 18 }, { 5, 8, 11 },
            };
            unsigned i, j;
            for (i = 0; i < 2; i++) {
                for (j = 0; j < pm[i].smps; j++) {
                    unsigned periph = 0x14 + j * 3;
                    /* PM8150 S4/S5 are HFS510, the rest FTS510. */
                    bool hfs = pm[i].slave == 1 && (j == 3 || j == 4);

                    sm8250_pmic_regs[pm[i].slave][periph][0x04] =
                        hfs ? 0x03 : 0x1c;
                    sm8250_pmic_regs[pm[i].slave][periph][0x05] =
                        hfs ? 0x0a : 0x0b;
                    /*
                     * Max-voltage register SBL1's SMPS creator
                     * reads (2 bytes LE, mV) at +0x39 (FTS510)
                     * or +0x68 (HFS510): entry max = value*1000
                     * uV, voltage-set above it returns 2 (half
                     * of PM post-init error 6: LDO9 3.3 V and
                     * SMPS4 2.04 V both exceeded the unwritten
                     * 0x0101 mV).  HFS/FTS510 max is 2.04 V
                     * (mainline qcom-rpmh-regulator ranges).
                     */
                    sm8250_pmic_regs[pm[i].slave][periph][0x39] = 0xf8;
                    sm8250_pmic_regs[pm[i].slave][periph][0x3a] = 0x07;
                    sm8250_pmic_regs[pm[i].slave][periph][0x68] = 0xf8;
                    sm8250_pmic_regs[pm[i].slave][periph][0x69] = 0x07;
                }
                for (j = 0; j < pm[i].ldo; j++) {
                    unsigned periph = 0x40 + j;
                    sm8250_pmic_regs[pm[i].slave][periph][0x04] = 0x04;
                    sm8250_pmic_regs[pm[i].slave][periph][0x05] = 0x6b;
                    /* LDO creator max-voltage read at +0x39. */
                    sm8250_pmic_regs[pm[i].slave][periph][0x39] = 0x10;
                    sm8250_pmic_regs[pm[i].slave][periph][0x3a] = 0x0e;
                }
            }
        }
        /*
         * PM8150 GPIO (mainline pm8150.dtsi gpio@c000, 10
         * GPIOs, type 0x10; subtype GPIO_LV 0x10) and SDAM
         * (type 0x2e, base 0xb000 in SBL1's table) on slave
         * 0.  Without identity presets the scan identity
         * check (reg5 != reg6) fails, creators never run,
         * and PM post-init GPIO/SDAM ops return 4 (other
         * half of error 6).  Counts via devcfg stub props
         * 107/152 below.  Writes stick, reads ack.
         */
        for (slave = 0; slave < 10; slave++) {
            sm8250_pmic_regs[0][0xc0 + slave][0x04] = 0x10;
            sm8250_pmic_regs[0][0xc0 + slave][0x05] = 0x10;
        }
        /*
         * PM8150L GPIO on slave 4 (stock DT pinctrl@c000,
         * gpio1-gpio12 hole gpio7, max77705 IRQ on gpio11):
         * without identity presets qcom-spmi-gpio fails
         * populate ("incorrect block type 0x1 at 0xc000",
         * unwritten regfile) and every PMIC-GPIO IRQ
         * consumer defers.  Subtype GPIO_LV as PM8150;
         * per-pin LV/MV split unverified.
         */
        if (quirks_enabled("pm8150l-gpio-identity")) {
            sm8250_pm8150l_gpio_identity();
        }
        /*
         * DDR type strap: sbl1_ddr_set_params reads PM8150
         * GPIO1 (slave0 periph 0xc1) status +0x08 and mode
         * +0x40 to detect LP5 vs LP4 ("Can't detect if LP5
         * or LP4" assert at 0x1482f12c): status bit7 must
         * read set, mode bit0 clear, status bit0 = LP5.
         * r8q is an LP5 build/device, so report 0x81/0x00.
         */
        sm8250_pmic_regs[0][0xc1][0x08] = 0x81;
        sm8250_pmic_regs[0][0xc1][0x40] = 0x00;
        for (slave = 0; slave < 8; slave++) {
            sm8250_pmic_regs[0][0xb0 + slave][0x04] = 0x2e;
            sm8250_pmic_regs[0][0xb0 + slave][0x05] = 0x01;
            /* Identity check requires reg5 != reg6. */
            sm8250_pmic_regs[0][0xb0 + slave][0x06] = 0x00;
            /*
             * SDAM size register creator reads at +0x40:
             * entry capacity = value << 5 bytes; post-init
             * reads offset 0x7f, so value must be >= 4.
             */
            sm8250_pmic_regs[0][0xb0 + slave][0x40] = 0x04;
        }
        /*
         * Type-0x06 misc peripherals 0x50.. (SBL1 table
         * base 0x5000 stride 0x100, 14 slots): first slot
         * subtype 1 creates the device, later slots are
         * recorded unless subtype is 0x0d..0x0f (creator
         * returns early) or 0/1 (op returns 0x20/4).
         * on platform ID 8 ops slot index 4 (periph
         * 0x54); without presets it returns 4.
         */
        for (slave = 0; slave < 14; slave++) {
            sm8250_pmic_regs[0][0x50 + slave][0x04] = 0x06;
            sm8250_pmic_regs[0][0x50 + slave][0x05] =
                slave == 0 ? 0x01 : 0x02;
            /* Identity check requires reg5 != reg6. */
            sm8250_pmic_regs[0][0x50 + slave][0x06] = 0x00;
        }
        /*
         * Type-0x09 subtype-7 peripheral at 0x1a00
         * (SBL1 table base, prop148 count 1, PMIC index1/slave2): DVDD-reset
         * config writes through its device; without the
         * preset pm_driver_init returns 4 at line 589.
         */
        sm8250_pmic_regs[2][0x1a][0x04] = 0x09;
        sm8250_pmic_regs[2][0x1a][0x05] = 0x07;
        sm8250_pmic_regs[2][0x1a][0x06] = 0x00;
        /*
         * Type-0x0d peripheral at 0x4200 on slave2
         * (prop126 count 1, PMIC index1): DVDD-reset
         * voltage-window write through its device.
         */
        sm8250_pmic_regs[2][0x42][0x04] = 0x0d;
        sm8250_pmic_regs[2][0x42][0x05] = 0x02;
        sm8250_pmic_regs[2][0x42][0x06] = 0x00;
        /* Vbatt raw 0x8000 (~4000 mV scaled, threshold 3300), fuel-gauge
         * peripheral 0x41 regs a0/a1 and a6/a7. */
        sm8250_pmic_regs[2][0x41][0xa0] = 0x00;
        sm8250_pmic_regs[2][0x41][0xa1] = 0x80;
        sm8250_pmic_regs[2][0x41][0xa6] = 0x00;
        sm8250_pmic_regs[2][0x41][0xa7] = 0x80;
        /*
         * Type-0x02 charger peripheral at 0x1000 on
         * slave2 (prop113 count 1, PMIC index1):
         * CHG/DVDD ops through its device return 4
         * without it.
         */
        sm8250_pmic_regs[2][0x10][0x04] = 0x02;
        sm8250_pmic_regs[2][0x10][0x05] = 0x01;
        sm8250_pmic_regs[2][0x10][0x06] = 0x00;
        /*
         * LED/PWM devices on PMIC index2: type-0x13
         * subtype-0x11 at 0xb000 slave5 (prop109) and
         * type-0x19 at 0xd000 slave5 (prop110); SBL
         * charging LED config returns 4 without them.
         */
        sm8250_pmic_regs[5][0xb0][0x04] = 0x13;
        sm8250_pmic_regs[5][0xb0][0x05] = 0x11;
        sm8250_pmic_regs[5][0xb0][0x06] = 0x00;
        sm8250_pmic_regs[5][0xd0][0x04] = 0x19;
        sm8250_pmic_regs[5][0xd0][0x05] = 0x02;
        sm8250_pmic_regs[5][0xd0][0x06] = 0x00;
        /*
         * PON status pair SBL1 checks before PM driver init
         * (0x88c bits 0x30, 0x8da bit 4); without it driver
         * init returns 4.  0x88c writes are ignored in the
         * SPMI write path: device init writes 0x20 there,
         * then driver init still expects 0x10 (status bit
         * hardware clears/does not latch).
         */
        sm8250_pmic_regs[0][8][0x8c] = 0x30;
        sm8250_pmic_regs[0][8][0xda] = 0x04;
        /*
         * PM8150 RTC (slave0 peripheral 0x60, ctrl +0x46,
         * read data +0x48..0x4b little-endian seconds):
         * report host epoch time, refreshed on access in
         * sm8250_pmic_reg().  The unwritten-regfile value
         * 0x01010101 is 1970, which TZ certificate-validity
         * checks (keymaster leaf not valid before 2025)
         * cannot accept; a real r8q RTC ticks with wall
         * time.  Exact ctrl reset value unverified.
         */
        sm8250_pmic_regs[0][0x60][0x46] = 0x01;
        sm8250_pmic_init_done = true;
    }
}

static uint8_t *sm8250_pmic_reg(unsigned ch, unsigned addr)
{
    uint32_t map = ch < 512 ? sm8250_spmi_map[ch] : 0;

    sm8250_pmic_init();
    if (((map >> 16) & 0xf) == 0 && ((map >> 8) & 0xff) == 0x60) {
        uint32_t secs = (uint32_t)time(NULL);
        int i;

        for (i = 0; i < 4; i++) {
            sm8250_pmic_regs[0][0x60][0x48 + i] = secs >> (8 * i);
        }
    }
    return &sm8250_pmic_regs[(map >> 16) & 0xf][(map >> 8) & 0xff]
                            [addr & 0xff];
}

static void sm8250_spmi_irq_line(Sm8250AckState *s)
{
    unsigned ch;
    bool pending = false;

    for (ch = 0; ch < 512; ch++) {
        if (sm8250_spmi_acc_enable[ch] &&
            sm8250_spmi_irq_status[ch]) {
            pending = true;
            break;
        }
    }
    qemu_set_irq(s->irq[0], pending);
}

static void sm8250_spmi_irq_recompute(Sm8250AckState *s, unsigned ch)
{
    uint32_t map = sm8250_spmi_map[ch];
    uint8_t *r = sm8250_pmic_regs[(map >> 16) & 0xf]
                                 [(map >> 8) & 0xff];

    /* Arbiter status accumulates latched & enabled bits. */
    sm8250_spmi_irq_status[ch] = r[0x18] & r[0x15];
    sm8250_spmi_irq_line(s);
}

static DeviceState *sm8250_spmi_apid_dev;

/*
 * MAX77705 INT (active-low) on PM8150L gpio11 (slave4
 * periph 0xca, stock DT irq <0xca 0>): status +0x08
 * valid|level, QPNPINT RT_STS +0x10 / LATCHED_STS +0x18
 * bit0.  Latching is level-derived here; edge/type
 * programming stays in the guest irqchip path, which
 * enables via EN_SET + ACC_ENABLE before delivery.
 */
static void sm8250_max77705_int_n(void *opaque, int n, int level)
{
    Sm8250AckState *s = opaque;
    uint8_t *r = sm8250_pmic_regs[4][0xca];
    unsigned ch;

    sm8250_pmic_init();
    r[0x08] = 0x80 | (level ? 1 : 0);
    if (!level) {
        r[0x10] |= 1;
        r[0x18] |= 1;
    } else {
        r[0x10] &= ~1;
    }
    if (!quirks_enabled("spmi-arbiter-irq")) {
        return;
    }
    for (ch = 0; ch < 512; ch++) {
        uint32_t map = sm8250_spmi_map[ch];

        if (((map >> 16) & 0xf) == 4 &&
            ((map >> 8) & 0xff) == 0xca) {
            sm8250_spmi_irq_recompute(s, ch);
        }
    }
}

/*
 * Bounded PMIC GPIO op trace (stage 112): SBL1 creator/PM
 * ops on PM8150 slave0 GPIOs (working) vs PM8150L slave4
 * (identity preset makes creator run, capture then loops
 * in ABL max77705 init).  Scan reads already logged.
 */
static unsigned sm8250_spmi_gpio_trace_n;

static void sm8250_spmi_gpio_trace(unsigned ch, bool write,
                                   unsigned addr, unsigned len,
                                   uint32_t data)
{
    unsigned slave = (sm8250_spmi_map[ch] >> 16) & 0xf;
    unsigned periph = (sm8250_spmi_map[ch] >> 8) & 0xff;

    if ((slave == 0 || slave == 4) && periph >= 0xc0 &&
        periph <= 0xcb && !(addr == 0 && len == 7) &&
        sm8250_spmi_gpio_trace_n < 600) {
        sm8250_spmi_gpio_trace_n++;
        fprintf(stderr,
                "spmi-gpio %s slave=%u periph=%02x addr=%02x "
                "len=%u data=%08x\n",
                write ? "wr" : "rd", slave, periph, addr, len,
                data);
    }
}

static bool sm8250_devcfg_counts_installed;

static void sm8250_devcfg_counts_install(void)
{
    /*
     * Nullified devcfg counts (Augustus: nullify
     * no-effect parts in QEMU), installed on first SPMI read (SBL1 PM probe):
     * after XBL_SEC segment auth (patching earlier
     * breaks boot_elf_loader auth), before PM_SET_VAL
     * SDAM ops set the lazy-init flag with count 0.  Under default CDT
     * (subtype 0, QFPROM unfused) devcfg fetch returns
     * 0 for SMPS count (prop 102) / LDO count (104),
     * creator assert-loops, DDR never reached.  Counts
     * are hardware facts (scan bitmap + mainline
     * inventory): PM8150 index0 10/18, PM8150L index2
     * 8/11.  Stub answers only 102/104/107/109/110/113/126/148/152, else original
     * prologue + fallthrough.  HYJ1 build, exact
     * first-word match required.
     */
    if (!sm8250_devcfg_counts_installed) {
        /*
         * Stub (assembled, plain counts): prop102
         * SMPS 10/0/8, prop104 LDO 18/0/11, prop107
         * GPIO 10/0/11, prop148 type9 1, prop152 SDAM 8
         * (148/152 index0 only; prop107 index2 = PM8150L
         * populated GPIOs (slots 0xc0..0xcb, hole gpio7),
         * added stage 111: identity
         * preset without the count assert-loops SBL1 PM
         * scan at slave4 periph 0xc0, PC 0x14824264);
         * else original prologue +
         * fallthrough.  Count << 5 (earlier stub)
         * made OCP loops iterate 64 entries and
         * SDAM lazy-init scan 96 bases.
         */
        static const uint32_t stub[] = {
            0x7101981f, 0x54000260, 0x7101a01f, 0x540002c0,
            0x7101ac1f, 0x54000320, 0x7101b41f, 0x54000340,
            0x7101b81f, 0x54000360, 0x7101c41f, 0x54000380,
            0x7101f81f, 0x540003a0, 0x7102501f, 0x540003c0,
            0x7102601f, 0x540003e0, 0xa9be4ff4, 0x17feceb3,
            0x7100003f, 0x54000480, 0x7100083f, 0x54000400,
            0x1400001b, 0x7100003f, 0x54000460, 0x7100083f,
            0x540003e0, 0x14000016, 0x7100003f, 0x54000340,
            0x14000038, 0x7100083f, 0x540002a0, 0x14000010,
            0x7100083f, 0x54000240, 0x1400000d, 0x7100043f,
            0x540001a0, 0x1400000a, 0x7100043f, 0x54000140,
            0x14000007, 0x7100043f, 0x540000e0, 0x14000004,
            0x7100003f, 0x540000c0, 0x14000001, 0x52800000,
            0xd65f03c0, 0x52800020, 0xd65f03c0, 0x52800100,
            0xd65f03c0, 0x52800140, 0xd65f03c0, 0x52800160,
            0xd65f03c0, 0x52800240, 0xd65f03c0,
        };
        /* prop107 index2 handler in free cave gap
         * 0x14876960 (devcfg stub ends 0x148768fc, ADC
         * caves 0x14876900.., ICB stub 0x14876940,
         * entry 0x14876980): cmp w1,#2; b.eq mov-11
         * (0x148768ec, shared); b return-0 (0x148768cc).
         * Count 12 (all slots) boot-loops: 9 guest SoC
         * resets vs 1 in run113, no kernel entry.
         * Appending it to stub[] instead overlaps the
         * ADC cave at +0x100 and is clobbered. */
        static const uint32_t gpio12_stub[] = {
            0x7100083f, 0x54fffc40, 0x17ffffd9,
        };
        uint32_t orig = 0, branch = 0x1401313b;
        sm8250_devcfg_counts_installed = true;
        if (!quirks_enabled("devcfg-counts") &&
            !quirks_enabled("adc-nullify") &&
            !quirks_enabled("icb-nullify") &&
            !quirks_enabled("ddr-geometry")) {
            return;
        }
        physical_memory_read(0x1482a314ULL, &orig,
                             sizeof(orig));
        if (orig == 0xa9be4ff4U) {
            if (quirks_enabled("devcfg-counts")) {
            physical_memory_write(0x14876800ULL, stub,
                                  sizeof(stub));
            physical_memory_write(0x14876960ULL, gpio12_stub,
                                  sizeof(gpio12_stub));
            physical_memory_write(0x1482a314ULL, &branch,
                                  sizeof(branch));
            }
            /*
             * ADC voltage-read nullification: DAL ADC
             * attach selects the PM855 BSP config under
             * default CDT and fails (error 0x40 in
             * pm_driver_init DVDD reset, its only caller).
             * Stub the read to return 0; outputs unused.
             */
            if (quirks_enabled("adc-nullify")) {
                static const uint32_t adc_stub[] = {
                    0x52800000, 0xd65f03c0,
                };
                uint32_t adc_orig = 0, adc_branch = 0x14015dcb;

                physical_memory_read(0x1481f1d4ULL, &adc_orig,
                                     sizeof(adc_orig));
                if (adc_orig == 0xd10183ffU) {
                    static const uint32_t adc2_stub[] = {
                        0xb9000020, 0x52800000, 0xd65f03c0,
                    };
                    uint32_t adc2_orig = 0;
                    uint32_t adc2_branch = 0x14015df0;

                    physical_memory_read(0x1481f150ULL,
                                         &adc2_orig,
                                         sizeof(adc2_orig));
                    if (adc2_orig == 0xd100c3ffU) {
                        uint32_t adc3_orig = 0;
                        uint32_t adc3_branch = 0x14015d82;

                        physical_memory_read(0x1481f318ULL,
                                             &adc3_orig,
                                             sizeof(adc3_orig));
                        if (adc3_orig == 0xd10143ffU) {
                            physical_memory_write(0x14876920ULL,
                                                  adc2_stub,
                                                  sizeof(adc2_stub));
                            physical_memory_write(0x1481f318ULL,
                                                  &adc3_branch,
                                                  sizeof(adc3_branch));
                        }
                        physical_memory_write(0x14876910ULL,
                                              adc2_stub,
                                              sizeof(adc2_stub));
                        physical_memory_write(0x1481f150ULL,
                                              &adc2_branch,
                                              sizeof(adc2_branch));
                    }
                    physical_memory_write(0x14876900ULL,
                                          adc_stub,
                                          sizeof(adc_stub));
                    physical_memory_write(0x1481f1d4ULL,
                                          &adc_branch,
                                          sizeof(adc_branch));
                }
            }
            /*
             * ICB config nullification: sbl1_hw_init's DDR
             * stage applies "/dev/icbcfg/boot" (0x148617a0);
             * its attach (0x1486072c) fetches devcfg
             * "icbcfg_info" and matches an entry against
             * chipinfo (id fields 0, name UNKNOWN under
             * QFPROM-zero + default CDT platform 8), finds
             * none, returns 2 -> error 16000002 sbl1_hw.c:731
             * "DDR not initialized" before DDR training
             * proper.  ICB entries are interconnect
             * bandwidth/clock votes, already nullified in
             * QEMU (GCC/RPMh ACK, RAM is trained DDR), so
             * stub attach to succeed with a zeroed entry:
             * the apply walkers (0x148617d8 tables at
             * entry+0x30/+0x38, vote count entry+0x1c) all
             * no-op on NULL/0.  Proper CDT/chip identity
             * would select the real entry; that remains
             * open.  HYJ1 exact first-word match required.
             */
            if (quirks_enabled("icb-nullify")) {
                static const uint32_t icb_stub[] = {
                    0x90000008, /* adrp x8, 0x14876000 */
                    0x91260108, /* add x8, x8, #0x980 */
                    0xf9000028, /* str x8, [x1] */
                    0x52800020, /* mov w0, #1 */
                    0xd65f03c0, /* ret */
                };
                static const uint32_t icb_entry[32] = { 0 };
                uint32_t icb_orig = 0, icb_branch = 0x14005885;

                physical_memory_read(0x1486072cULL, &icb_orig,
                                     sizeof(icb_orig));
                if (icb_orig == 0xd10143ffU) {
                    physical_memory_write(0x14876940ULL,
                                          icb_stub,
                                          sizeof(icb_stub));
                    physical_memory_write(0x14876980ULL,
                                          icb_entry,
                                          sizeof(icb_entry));
                    physical_memory_write(0x1486072cULL,
                                          &icb_branch,
                                          sizeof(icb_branch));
                    fprintf(stderr, "spmi: icbcfg attach "
                            "nullification installed\n");
                } else {
                    fprintf(stderr, "spmi: icbcfg attach "
                            "orig=%#010x, nullification "
                            "skipped\n", icb_orig);
                }
            }
            /*
             * DDR training nullification (labelled):
             * DSF training init at 0x1483bab0 (callback
             * table +0xb28) sweeps PHY delay/pattern
             * registers (PLL Pre-Cal and DCC Monitor
             * groups pass with the ACK surfaces below;
             * RCW pattern detection is the next abort).
             * QEMU RAM needs no training and there is no
             * DRAM PHY to measure, so stub the training
             * init to return; SBL1 wrapper still runs
             * its clock switches and end-of-training
             * logging, and SMEM/IMEM population after
             * training stays SBL1's.  HYJ1 exact
             * first-word match required.
             *
             * Stage 78: a bare ret left the DSF shared
             * struct (pointer global 0x148b8698) at its
             * minimum-density defaults, so SBL1's own
             * boot_populate_ram_partition_table
             * (0x1483834c) built a 2 GiB SMEM item 402
             * (banks 0x80000000+1 GiB, 0x100000000+
             * 1 GiB, available 2032 MiB) and ABL gave
             * the kernel a 2 GiB /memory on an 8 GiB
             * machine ("Memory: .../1810708K",
             * androidboot.dram_info=...,2G).  The stub
             * therefore also writes the per-channel
             * sizes DSF training would have measured
             * into that struct before returning:
             * rank0 sizes MiB u32[4] +0x30, rank1
             * +0x50 (field layout from the geometry
             * builders 0x1482e994/0x1482ea40 and the
             * partition struct builder 0x1483810c).
             * Bases (+0x80/+0xc0, observed 0 /
             * 0x40000000 at training entry) and the
             * +0x19 byte (observed 8, not the final
             * num_channels 4) are left alone: SBL1
             * code after training transforms them
             * into the 402 bank bases itself.  Bank split
             * is a design choice, not observed stock.
             * A 2 GiB rank0 + 6 GiB rank1 split was
             * tried first: SBL1's base transform put
             * rank1 at 0x180000000 (a 2 GiB hole at
             * 0x100000000) and ABL data-faulted at
             * FAR 0x2fd800000 in a reset loop.  All
             * RAM in rank0 (rank1 sizes zero, skipped
             * by the struct builder) yields contiguous
             * banks from 0x80000000.  Sizes derive from
             * ram_size; a RAM size that does not split
             * into whole MiB per channel keeps the
             * bare ret (and the 2 GiB default).
             * 603 density/manufacturer fields stay
             * zero, as before; HBB consumers are the
             * next surface if they bite.
             */
            if (quirks_enabled("ddr-geometry")) {
                uint32_t ddr_orig = 0, ddr_ret = 0xd65f03c0;
                uint64_t ram = MACHINE(qdev_get_machine())->ram_size;
                uint64_t rank0 = ram;
                uint64_t rank1 = 0;

                physical_memory_read(0x1483bab0ULL, &ddr_orig,
                                     sizeof(ddr_orig));
                if (ddr_orig == 0xd10383ffU &&
                    !(rank0 % (4 * MiB)) && !(rank1 % (4 * MiB))) {
                    /* Cave 0x14876a00 (BSS gap after the
                     * icb entry, before globals at
                     * 0x14877000); literals at +0x38. */
                    uint32_t ddr_stub[] = {
                        0xd0000208, /* adrp x8, 0x148b8000 */
                        0xf9434d08, /* ldr x8, [x8, #0x698] */
                        0xb4000168, /* cbz x8, done */
                        0x18000169, /* ldr w9, rank0_mib */
                        0x1800016a, /* ldr w10, rank1_mib */
                        0x9100c10e, /* add x14, x8, #0x30 */
                        0x9101410f, /* add x15, x8, #0x50 */
                        0x5280000d, /* mov w13, #0 */
                        0xb82d79c9, /* loop: str w9, [x14,x13,lsl2] */
                        0xb82d79ea, /* str w10, [x15,x13,lsl2] */
                        0x110005ad, /* add w13, w13, #1 */
                        0x710011bf, /* cmp w13, #4 */
                        0x54ffff81, /* b.ne loop */
                        0xd65f03c0, /* done: ret */
                        0, 0,       /* rank0_mib, rank1_mib */
                    };
                    uint32_t ddr_branch = 0x1400ebd4; /* b 0x14876a00 */

                    ddr_stub[14] = rank0 / (4 * MiB);
                    ddr_stub[15] = rank1 / (4 * MiB);
                    physical_memory_write(0x14876a00ULL, ddr_stub,
                                          sizeof(ddr_stub));
                    physical_memory_write(0x1483bab0ULL,
                                          &ddr_branch,
                                          sizeof(ddr_branch));
                    /*
                     * Warm boot (sec-data reset) takes the
                     * DDR training *restore* callback
                     * (table +0xb30, 0x1483be44), not init,
                     * and DSF sizes are back at the
                     * 256 MiB/channel defaults there --
                     * geometry written on the cold init
                     * path alone still produced a 2 GiB
                     * 402 (verified capture78c).  Wrap
                     * restore: run the original restore
                     * first (trampoline replays its
                     * prologue), then write the same
                     * sizes, preserving its return value.
                     * Cave 0x14876a40, literals at +0x4c.
                     */
                    {
                        uint32_t restore_stub[] = {
                            0xa9bf7bfd, /* stp x29,x30,[sp,#-0x10]! */
                            0x94000010, /* bl trampoline */
                            0xd0000208, /* adrp x8, 0x148b8000 */
                            0xf9434d08, /* ldr x8, [x8, #0x698] */
                            0xb4000168, /* cbz x8, done */
                            0x180001c9, /* ldr w9, rank0_mib */
                            0x180001ca, /* ldr w10, rank1_mib */
                            0x9100c10e, /* add x14, x8, #0x30 */
                            0x9101410f, /* add x15, x8, #0x50 */
                            0x5280000d, /* mov w13, #0 */
                            0xb82d79c9, /* loop: str w9,[x14,x13,lsl2] */
                            0xb82d79ea, /* str w10,[x15,x13,lsl2] */
                            0x110005ad, /* add w13, w13, #1 */
                            0x710011bf, /* cmp w13, #4 */
                            0x54ffff81, /* b.ne loop */
                            0xa8c17bfd, /* done: ldp x29,x30,[sp],#0x10 */
                            0xd65f03c0, /* ret */
                            0xa9be53f5, /* trampoline: stp x21,x20,[sp,#-0x20]! */
                            0x17ff14f0, /* b 0x1483be48 */
                            0, 0,       /* rank0_mib, rank1_mib */
                        };
                        uint32_t restore_orig = 0;
                        uint32_t restore_branch = 0x1400eaff;

                        restore_stub[19] = rank0 / (4 * MiB);
                        restore_stub[20] = rank1 / (4 * MiB);
                        physical_memory_read(0x1483be44ULL,
                                             &restore_orig,
                                             sizeof(restore_orig));
                        if (restore_orig == 0xa9be53f5U) {
                            physical_memory_write(0x14876a40ULL,
                                                  restore_stub,
                                                  sizeof(restore_stub));
                            physical_memory_write(0x1483be44ULL,
                                                  &restore_branch,
                                                  sizeof(restore_branch));
                        } else {
                            fprintf(stderr, "spmi: DDR restore "
                                    "orig=%#010x, geometry wrap "
                                    "skipped\n", restore_orig);
                        }
                    }
                    /*
                     * The geometry builders run before DDR
                     * training init (breakpoint-verified:
                     * 0x1482e994 hit with sizes still at
                     * defaults, training init not yet
                     * called), so sizes must also be
                     * written on entry to the 603-source
                     * builder 0x1482e994, before it copies
                     * DSF geometry into the globals the
                     * 402 partition struct is built from.
                     * Cave 0x14876a98, literals at +0x3c;
                     * trampoline replays the prologue.
                     */
                    {
                        uint32_t geom_stub[] = {
                            0xd0000208, /* adrp x8, 0x148b8000 */
                            0xf9434d08, /* ldr x8, [x8, #0x698] */
                            0xb4000168, /* cbz x8, orig */
                            0x18000189, /* ldr w9, rank0_mib */
                            0x1800018a, /* ldr w10, rank1_mib */
                            0x9100c10e, /* add x14, x8, #0x30 */
                            0x9101410f, /* add x15, x8, #0x50 */
                            0x5280000d, /* mov w13, #0 */
                            0xb82d79c9, /* loop: str w9,[x14,x13,lsl2] */
                            0xb82d79ea, /* str w10,[x15,x13,lsl2] */
                            0x110005ad, /* add w13, w13, #1 */
                            0x710011bf, /* cmp w13, #4 */
                            0x54ffff81, /* b.ne loop */
                            0xd103c3ff, /* orig: sub sp, sp, #0xf0 */
                            0x17fedfb2, /* b 0x1482e998 */
                            0, 0,       /* rank0_mib, rank1_mib */
                        };
                        uint32_t geom_orig = 0;
                        uint32_t geom_branch = 0x14012041;

                        geom_stub[15] = rank0 / (4 * MiB);
                        geom_stub[16] = rank1 / (4 * MiB);
                        physical_memory_read(0x1482e994ULL,
                                             &geom_orig,
                                             sizeof(geom_orig));
                        if (geom_orig == 0xd103c3ffU) {
                            physical_memory_write(0x14876a98ULL,
                                                  geom_stub,
                                                  sizeof(geom_stub));
                            physical_memory_write(0x1482e994ULL,
                                                  &geom_branch,
                                                  sizeof(geom_branch));
                        } else {
                            fprintf(stderr, "spmi: DDR geometry "
                                    "builder orig=%#010x, wrap "
                                    "skipped\n", geom_orig);
                        }
                    }
                    fprintf(stderr, "spmi: DDR training "
                            "nullification + geometry "
                            "(rank0 %" PRIu64 " MiB, rank1 %"
                            PRIu64 " MiB) installed\n",
                            rank0 / MiB, rank1 / MiB);
                } else if (ddr_orig == 0xd10383ffU) {
                    physical_memory_write(0x1483bab0ULL,
                                          &ddr_ret,
                                          sizeof(ddr_ret));
                    fprintf(stderr, "spmi: DDR training "
                            "nullification installed "
                            "(ram %" PRIu64 " does not split "
                            "per channel, geometry left "
                            "default)\n", ram);
                } else {
                    fprintf(stderr, "spmi: DDR training "
                            "orig=%#010x, nullification "
                            "skipped\n", ddr_orig);
                }
            }
            fprintf(stderr, "spmi: devcfg PMIC count "
                    "nullification installed "
                    "(prop 102/104/107/109/110/113/126/148/152)\n");
        } else {
            fprintf(stderr, "spmi: devcfg fetch "
                    "orig=%#010x, nullification "
                    "skipped\n", orig);
        }
    }
}


/*
 * Cryptobam descriptor DMA + CE hash, synchronous.
 *
 * TZ BAM submit (0x1c11a8ec) writes an 8-byte descriptor
 * {addr32, size16 | addr[35:32] << 16 | flags << 24} into
 * the pipe FIFO ring (base/size programmed by pipe init
 * 0x1c088114 at pipe+0x1381c/+0x13820, EE1 pipe regs at
 * +0x13000 + pipe * 0x1000) and rings the doorbell at
 * pipe+0x13818 with the new ring offset; completion is
 * polled as the current-offset register at pipe+0x13800
 * (0x1c11a140).  Descriptor addresses are TZ VAs for SRAM
 * buffers (link delta 0x73a580000) and physical for DRAM.
 * Flags observed: 0x0c command-descriptor array, 0xd0
 * final producer data, 0x00 non-final producer chunk
 * (keymaster segment 2: 3 x 65472-byte chunks, stage 50),
 * 0xc0 consumer data.  Direction is the pipe ctrl bit3
 * TZ programs at pipe init (producer pipe ctrl 0x22,
 * consumer pipe ctrl 0x2a in the stock trace), not a
 * descriptor flag: flags 0x00 chunks carry no flag bits.
 * Command descriptors
 * are 16 bytes {CE reg addr, value, -1, 0}; a value of -1
 * is a read-back slot.  Only the SHA-256/384 paths TZ boot
 * exercises are modelled: producer data is hashed, consumer
 * data receives the digest; other CE operations are
 * accept-and-complete with the digest buffer zeroed beyond
 * it.  Exact CE register semantics are unverified.
 */
static hwaddr sm8250_bam_addr(uint64_t addr)
{
    if (addr >= 0x700000000ULL && addr < 0x800000000ULL) {
        return addr - 0x73a580000ULL;
    }
    return addr;
}

/*
 * Descriptor addresses are CPU VAs passed unchanged to BAM
 * (TZ submit 0x1c11a8ec; CE cache hook 0x1c03d784 on the same
 * address).  SRAM VAs and identity DRAM are handled above;
 * low VAs are secure-app buffers (keymaster auth packed
 * buffer at a 2 MiB-aligned VA, stage 48) translated by the
 * crypto SMMU context bank sharing the app TTBR0_EL1 -- TZ's
 * SMMU HAL programs only global stream registers, never a CB
 * TTBR, in the whole stock trace.  Model that sharing
 * directly: walk the current CPU's TTBR0_EL1 (secure bank
 * first, then non-secure) with 4 KiB granule.  The doorbell
 * write runs on the submitting CPU, so its TTBR is the app's.
 * Untranslated addresses fall through unchanged and fail the
 * physical read loudly in the log, never silently.
 */
static hwaddr sm8250_bam_translate(uint64_t addr)
{
    CPUState *cs = current_cpu;
    int bank;

    addr = sm8250_bam_addr(addr);
    if (addr >= 0x80000000ULL || !cs) {
        return addr;
    }
    for (bank = 0; bank < 2; bank++) {
        ARMCPU *cpu = ARM_CPU(cs);
        CPUARMState *env = &cpu->env;
        uint64_t ttbr = bank ? env->cp15.ttbr0_ns
                             : env->cp15.ttbr0_s;
        uint64_t tcr = env->cp15.tcr_el[1];
        unsigned t0sz = tcr & 0x3f;
        unsigned va_bits = 64 - t0sz;
        int level;
        hwaddr table = ttbr & 0xfffffffff000ULL;

        if (!table || va_bits < 21 || va_bits > 48 ||
            ((tcr >> 14) & 3) != 0) {
            continue;
        }
        level = 4 - (int)((va_bits - 12 + 8) / 9);
        if (level < 0) {
            level = 0;
        }
        for (; level < 4; level++) {
            unsigned shift = 39 - 9 * level;
            unsigned idx = (addr >> shift) & 0x1ff;
            uint64_t entry = 0;

            if (address_space_read(&address_space_memory,
                                   table + idx * 8,
                                   MEMTXATTRS_UNSPECIFIED,
                                   &entry, 8)) {
                break;
            }
            entry = le64_to_cpu(entry);
            if ((entry & 3) == 1 && level < 3) {
                hwaddr pa = (entry & 0xfffffffff000ULL &
                             ~((1ULL << shift) - 1)) |
                            (addr & ((1ULL << shift) - 1));

                qemu_log_mask(LOG_UNIMP,
                              "cryptobam-xlate: va %#llx -> pa "
                              "%#llx bank %d ttbr %#llx block L%d\n",
                              (unsigned long long)addr,
                              (unsigned long long)pa, bank,
                              (unsigned long long)ttbr, level);
                return pa;
            }
            if ((entry & 3) != 3) {
                break;
            }
            table = entry & 0xfffffffff000ULL;
            if (level == 3) {
                hwaddr pa = table | (addr & 0xfff);

                qemu_log_mask(LOG_UNIMP,
                              "cryptobam-xlate: va %#llx -> pa "
                              "%#llx bank %d ttbr %#llx page\n",
                              (unsigned long long)addr,
                              (unsigned long long)pa, bank,
                              (unsigned long long)ttbr);
                return pa;
            }
        }
    }
    qemu_log_mask(LOG_UNIMP,
                  "cryptobam-xlate: va %#llx untranslated\n",
                  (unsigned long long)addr);
    return addr;
}

/* SHA-256 compression with guest-supplied IV (CE +0x310..). */
static void sm8250_sha256_block(uint32_t st[8], const uint8_t *p)
{
    static const uint32_t k[64] = {
        0x428a2f98,0x71374491,0xb5c0fbcf,0xe9b5dba5,0x3956c25b,0x59f111f1,
        0x923f82a4,0xab1c5ed5,0xd807aa98,0x12835b01,0x243185be,0x550c7dc3,
        0x72be5d74,0x80deb1fe,0x9bdc06a7,0xc19bf174,0xe49b69c1,0xefbe4786,
        0x0fc19dc6,0x240ca1cc,0x2de92c6f,0x4a7484aa,0x5cb0a9dc,0x76f988da,
        0x983e5152,0xa831c66d,0xb00327c8,0xbf597fc7,0xc6e00bf3,0xd5a79147,
        0x06ca6351,0x14292967,0x27b70a85,0x2e1b2138,0x4d2c6dfc,0x53380d13,
        0x650a7354,0x766a0abb,0x81c2c92e,0x92722c85,0xa2bfe8a1,0xa81a664b,
        0xc24b8b70,0xc76c51a3,0xd192e819,0xd6990624,0xf40e3585,0x106aa070,
        0x19a4c116,0x1e376c08,0x2748774c,0x34b0bcb5,0x391c0cb3,0x4ed8aa4a,
        0x5b9cca4f,0x682e6ff3,0x748f82ee,0x78a5636f,0x84c87814,0x8cc70208,
        0x90befffa,0xa4506ceb,0xbef9a3f7,0xc67178f2
    };
    uint32_t w[64], a,b,c,d,e,f,g,h;
    int i;
    for (i = 0; i < 16; i++) {
        w[i] = (p[i*4] << 24) | (p[i*4+1] << 16) |
               (p[i*4+2] << 8) | p[i*4+3];
    }
    for (i = 16; i < 64; i++) {
        uint32_t s0 = ((w[i-15] >> 7) | (w[i-15] << 25)) ^
                      ((w[i-15] >> 18) | (w[i-15] << 14)) ^
                      (w[i-15] >> 3);
        uint32_t s1 = ((w[i-2] >> 17) | (w[i-2] << 15)) ^
                      ((w[i-2] >> 19) | (w[i-2] << 13)) ^
                      (w[i-2] >> 10);
        w[i] = w[i-16] + s0 + w[i-7] + s1;
    }
    a=st[0]; b=st[1]; c=st[2]; d=st[3];
    e=st[4]; f=st[5]; g=st[6]; h=st[7];
    for (i = 0; i < 64; i++) {
        uint32_t s1 = ((e >> 6) | (e << 26)) ^ ((e >> 11) | (e << 21)) ^
                      ((e >> 25) | (e << 7));
        uint32_t ch = (e & f) ^ (~e & g);
        uint32_t t1 = h + s1 + ch + k[i] + w[i];
        uint32_t s0 = ((a >> 2) | (a << 30)) ^ ((a >> 13) | (a << 19)) ^
                      ((a >> 22) | (a << 10));
        uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
        uint32_t t2 = s0 + maj;
        h=g; g=f; f=e; e=d+t1; d=c; c=b; b=a; a=t1+t2;
    }
    st[0]+=a; st[1]+=b; st[2]+=c; st[3]+=d;
    st[4]+=e; st[5]+=f; st[6]+=g; st[7]+=h;
}

/* SHA-512-family compression (SHA-384 config 0x14401/0x24401). */
static void sm8250_sha512_block(uint64_t st[8], const uint8_t *p)
{
    static const uint64_t k[80] = {
        0x428a2f98d728ae22ULL,0x7137449123ef65cdULL,
        0xb5c0fbcfec4d3b2fULL,0xe9b5dba58189dbbcULL,
        0x3956c25bf348b538ULL,0x59f111f1b605d019ULL,
        0x923f82a4af194f9bULL,0xab1c5ed5da6d8118ULL,
        0xd807aa98a3030242ULL,0x12835b0145706fbeULL,
        0x243185be4ee4b28cULL,0x550c7dc3d5ffb4e2ULL,
        0x72be5d74f27b896fULL,0x80deb1fe3b1696b1ULL,
        0x9bdc06a725c71235ULL,0xc19bf174cf692694ULL,
        0xe49b69c19ef14ad2ULL,0xefbe4786384f25e3ULL,
        0x0fc19dc68b8cd5b5ULL,0x240ca1cc77ac9c65ULL,
        0x2de92c6f592b0275ULL,0x4a7484aa6ea6e483ULL,
        0x5cb0a9dcbd41fbd4ULL,0x76f988da831153b5ULL,
        0x983e5152ee66dfabULL,0xa831c66d2db43210ULL,
        0xb00327c898fb213fULL,0xbf597fc7beef0ee4ULL,
        0xc6e00bf33da88fc2ULL,0xd5a79147930aa725ULL,
        0x06ca6351e003826fULL,0x142929670a0e6e70ULL,
        0x27b70a8546d22ffcULL,0x2e1b21385c26c926ULL,
        0x4d2c6dfc5ac42aedULL,0x53380d139d95b3dfULL,
        0x650a73548baf63deULL,0x766a0abb3c77b2a8ULL,
        0x81c2c92e47edaee6ULL,0x92722c851482353bULL,
        0xa2bfe8a14cf10364ULL,0xa81a664bbc423001ULL,
        0xc24b8b70d0f89791ULL,0xc76c51a30654be30ULL,
        0xd192e819d6ef5218ULL,0xd69906245565a910ULL,
        0xf40e35855771202aULL,0x106aa07032bbd1b8ULL,
        0x19a4c116b8d2d0c8ULL,0x1e376c085141ab53ULL,
        0x2748774cdf8eeb99ULL,0x34b0bcb5e19b48a8ULL,
        0x391c0cb3c5c95a63ULL,0x4ed8aa4ae3418acbULL,
        0x5b9cca4f7763e373ULL,0x682e6ff3d6b2b8a3ULL,
        0x748f82ee5defb2fcULL,0x78a5636f43172f60ULL,
        0x84c87814a1f0ab72ULL,0x8cc702081a6439ecULL,
        0x90befffa23631e28ULL,0xa4506cebde82bde9ULL,
        0xbef9a3f7b2c67915ULL,0xc67178f2e372532bULL,
        0xca273eceea26619cULL,0xd186b8c721c0c207ULL,
        0xeada7dd6cde0eb1eULL,0xf57d4f7fee6ed178ULL,
        0x06f067aa72176fbaULL,0x0a637dc5a2c898a6ULL,
        0x113f9804bef90daeULL,0x1b710b35131c471bULL,
        0x28db77f523047d84ULL,0x32caab7b40c72493ULL,
        0x3c9ebe0a15c9bebcULL,0x431d67c49c100d4cULL,
        0x4cc5d4becb3e42b6ULL,0x597f299cfc657e2aULL,
        0x5fcb6fab3ad6faecULL,0x6c44198c4a475817ULL
    };
    uint64_t w[80], a,b,c,d,e,f,g,h;
    int i;

    for (i = 0; i < 16; i++) {
        w[i] = ldq_be_p(p + i * 8);
    }
    for (i = 16; i < 80; i++) {
        uint64_t s0 = ror64(w[i-15], 1) ^ ror64(w[i-15], 8) ^
                      (w[i-15] >> 7);
        uint64_t s1 = ror64(w[i-2], 19) ^ ror64(w[i-2], 61) ^
                      (w[i-2] >> 6);

        w[i] = w[i-16] + s0 + w[i-7] + s1;
    }
    a=st[0]; b=st[1]; c=st[2]; d=st[3];
    e=st[4]; f=st[5]; g=st[6]; h=st[7];
    for (i = 0; i < 80; i++) {
        uint64_t s1 = ror64(e, 14) ^ ror64(e, 18) ^ ror64(e, 41);
        uint64_t ch = (e & f) ^ (~e & g);
        uint64_t t1 = h + s1 + ch + k[i] + w[i];
        uint64_t s0 = ror64(a, 28) ^ ror64(a, 34) ^ ror64(a, 39);
        uint64_t maj = (a & b) ^ (a & c) ^ (b & c);
        uint64_t t2 = s0 + maj;

        h=g; g=f; f=e; e=d+t1; d=c; c=b; b=a; a=t1+t2;
    }
    st[0]+=a; st[1]+=b; st[2]+=c; st[3]+=d;
    st[4]+=e; st[5]+=f; st[6]+=g; st[7]+=h;
}

static void sm8250_cryptobam_doorbell(Sm8250AckState *s,
                                      unsigned pipe, uint32_t target)
{
    hwaddr pipe_base = 0x13000 + pipe * 0x1000;
    uint32_t *regs = s->regs;
    uint64_t fifo;
    uint32_t fifo_size, cur;
    unsigned guard = 0;

    if (!regs) {
        return;
    }
    fifo = regs[(pipe_base + 0x81c) / 4] |
           ((uint64_t)(regs[(pipe_base + 0x914) / 4] & 0xf) << 32);
    fifo_size = regs[(pipe_base + 0x820) / 4] & 0xffff;
    cur = regs[(pipe_base + 0x800) / 4] & 0xffff;
    target &= 0xffff;
    if (!fifo || !fifo_size) {
        regs[(pipe_base + 0x800) / 4] = target;
        return;
    }
    fifo = sm8250_bam_addr(fifo);
    while (cur != target && guard++ < 1024) {
        uint32_t desc[2];
        uint64_t addr;
        uint32_t len, flags;

        if (address_space_read(&address_space_memory, fifo + cur,
                               MEMTXATTRS_UNSPECIFIED, desc,
                               sizeof(desc))) {
            break;
        }
        addr = desc[0] | ((uint64_t)((desc[1] >> 16) & 0xf) << 32);
        len = desc[1] & 0xffff;
        flags = desc[1] >> 24;
        addr = sm8250_bam_translate(addr);
        qemu_log_mask(LOG_UNIMP,
                      "cryptobam-desc: pipe %u flags %#x len %u "
                      "addr %#llx config %#x raw %08x %08x\n",
                      pipe, flags, len, (unsigned long long)addr,
                      s->ce_config, desc[0], desc[1]);
        if (flags & 0x08) {
            /* Command-descriptor array. */
            uint32_t off;

            for (off = 0; off + 16 <= len; off += 16) {
                uint32_t cmd[4];

                if (address_space_read(&address_space_memory,
                                       addr + off,
                                       MEMTXATTRS_UNSPECIFIED, cmd,
                                       sizeof(cmd))) {
                    break;
                }
                /*
                 * Command addresses are CE-relative with the
                 * 0x100000 bit dropped (0x00dfa310 for CE
                 * +0x310; TZ trace), some at 0x00dfe100.
                 */
                if ((cmd[0] >= 0x00dfa000 && cmd[0] < 0x00e04000) ||
                    (cmd[0] >= 0x01dfa000 && cmd[0] < 0x01e04000)) {
                    hwaddr rel = cmd[0] - (cmd[0] >= 0x01dfa000 ?
                                           0x01dfa000 : 0x00dfa000);
                    hwaddr ce_off = 0x36000 + rel;

                    if (cmd[1] == 0xffffffffU) {
                        cmd[1] = regs[ce_off / 4];
                        address_space_write(&address_space_memory,
                                            addr + off + 4,
                                            MEMTXATTRS_UNSPECIFIED,
                                            &cmd[1], 4);
                    } else {
                        regs[ce_off / 4] = cmd[1];
                        if (rel == 0x300) {
                            s->ce_config = cmd[1];
                        }
                        if (rel >= 0x310 && rel < 0x350) {
                            unsigned iv = (rel - 0x310) / 4;

                            /* IV words are byte-swapped state. */
                            if (iv < 8) {
                                s->ce_state[iv] = bswap32(cmd[1]);
                            }
                            s->ce_state64[iv / 2] =
                                (s->ce_state64[iv / 2] &
                                 (iv & 1 ? 0xffffffff00000000ULL
                                         : 0xffffffffULL)) |
                                (iv & 1 ? bswap32(cmd[1])
                                        : (uint64_t)bswap32(cmd[1])
                                              << 32);
                            if (iv == 0 &&
                                (s->ce_state[0] == 0x6a09e667U ||
                                 (s->ce_state64[0] >> 32) ==
                                     0xcbbb9d5dU ||
                                 (s->ce_state64[0] >> 32) ==
                                     0x6a09e667U)) {
                                s->ce_total = 0;
                                if (s->ce_input) {
                                    g_byte_array_set_size(s->ce_input, 0);
                                }
                            }
                        }
                    }
                }
            }
        } else if (!(regs[pipe_base / 4] & 0x08)) {
            /*
             * Producer data: pipe ctrl bit3 clear (TZ sets
             * producer ctrl 0x22, consumer ctrl 0x2a).
             * Descriptor flags do not carry direction --
             * non-final producer chunks have flags 0x00
             * (stage 50: treating them as consumer dropped
             * 3 x 65472 bytes of keymaster segment 2 and
             * overwrote the segment buffer with the digest
             * buffer, so only the 16214-byte tail was hashed
             * and TZ rejected load-app on the mismatch).
             */
            g_autofree uint8_t *buf = g_malloc(len ? len : 1);

            if (!address_space_read(&address_space_memory, addr,
                                    MEMTXATTRS_UNSPECIFIED, buf,
                                    len)) {
                if (!s->ce_input) {
                    s->ce_input = g_byte_array_new();
                }
                g_byte_array_append(s->ce_input, buf, len);
                s->ce_total += len;
                qemu_log_mask(LOG_UNIMP,
                              "cryptobam-prod: addr %#llx len %u "
                              "head %02x%02x%02x%02x%02x%02x%02x%02x\n",
                              (unsigned long long)addr, len,
                              buf[0], len > 1 ? buf[1] : 0,
                              len > 2 ? buf[2] : 0,
                              len > 3 ? buf[3] : 0,
                              len > 4 ? buf[4] : 0,
                              len > 5 ? buf[5] : 0,
                              len > 6 ? buf[6] : 0,
                              len > 7 ? buf[7] : 0);
            }
        } else {
            /*
             * Consumer: compress producer data from the IV
             * state.  Config bits 17/16 are first/last:
             * 0x24201 first, 0x4201 middle, 0x14201 last,
             * 0x34201 single (TZ trace, stage 55: the abl
             * FV hash runs first/middle/middle/last over
             * 0x220000 bytes; treating bit17 as not-last
             * padded and reset at every middle chunk, so
             * PAS auth compared a wrong digest and returned
             * 7).  Not-last chunks emit the intermediate
             * state as byte-swapped words, which TZ feeds
             * back as the next IV; the last chunk pads with
             * the total length and emits the digest.
             */
            g_autofree uint8_t *buf = g_new0(uint8_t, len ? len : 1);
            uint32_t st[8];

            qemu_log_mask(LOG_UNIMP,
                          "cryptobam-ce: config %#x total %u "
                          "consumer %u\n",
                          s->ce_config, s->ce_total, len);
            unsigned i, full;

            if (s->ce_config & 0x400U) {
                /*
                 * SHA-384 (config 0x14401 last / 0x24401
                 * first / 0x4401 middle; keymaster segment/cert hashes are
                 * SHA-384): 128-byte blocks, state emitted as
                 * byte-swapped 32-bit words like SHA-256.
                 */
                uint64_t st64[8];

                memcpy(st64, s->ce_state64, sizeof(st64));
                if (!st64[0] && !st64[1]) {
                    static const uint64_t iv[8] = {
                        0xcbbb9d5dc1059ed8ULL,0x629a292a367cd507ULL,
                        0x9159015a3070dd17ULL,0x152fecd8f70e5939ULL,
                        0x67332667ffc00b31ULL,0x8eb44a8768581511ULL,
                        0xdb0c2e0d64f98fa7ULL,0x47b5481dbefa4fa4ULL
                    };

                    memcpy(st64, iv, sizeof(st64));
                }
                full = s->ce_input ? s->ce_input->len / 128 : 0;
                for (i = 0; i < full; i++) {
                    sm8250_sha512_block(st64,
                                        s->ce_input->data + i * 128);
                }
                if (!(s->ce_config & (1U << 16))) {
                    uint32_t out[16];

                    for (i = 0; i < 8; i++) {
                        out[2 * i] = bswap32(st64[i] >> 32);
                        out[2 * i + 1] = bswap32(st64[i]);
                    }
                    memcpy(buf, out, MIN(len, 64U));
                    memcpy(s->ce_state64, st64, sizeof(st64));
                    if (s->ce_input) {
                        g_byte_array_remove_range(s->ce_input, 0,
                                                  full * 128);
                    }
                } else {
                    uint8_t tail[256];
                    unsigned rem = s->ce_input ?
                        s->ce_input->len - full * 128 : 0;
                    unsigned pad = rem < 112 ? 112 - rem
                                             : 240 - rem;
                    uint64_t bits = s->ce_total * 8;

                    memset(tail, 0, sizeof(tail));
                    if (rem) {
                        memcpy(tail, s->ce_input->data + full * 128,
                               rem);
                    }
                    tail[rem] = 0x80;
                    for (i = 0; i < 8; i++) {
                        tail[rem + pad + 8 + i] =
                            bits >> (56 - i * 8);
                    }
                    sm8250_sha512_block(st64, tail);
                    if (rem + pad > 112) {
                        sm8250_sha512_block(st64, tail + 128);
                    }
                    for (i = 0; i < 6 && i * 8 < len; i++) {
                        stq_be_p(buf + i * 8, st64[i]);
                    }
                    qemu_log_mask(LOG_UNIMP,
                                  "cryptobam-sha384: %016llx%016llx"
                                  "%016llx%016llx%016llx%016llx\n",
                                  (unsigned long long)st64[0],
                                  (unsigned long long)st64[1],
                                  (unsigned long long)st64[2],
                                  (unsigned long long)st64[3],
                                  (unsigned long long)st64[4],
                                  (unsigned long long)st64[5]);
                    if (s->ce_input) {
                        g_byte_array_set_size(s->ce_input, 0);
                    }
                    s->ce_total = 0;
                }
                address_space_write(&address_space_memory, addr,
                                    MEMTXATTRS_UNSPECIFIED, buf, len);
                cur += 8;
                if (cur >= fifo_size) {
                    cur = 0;
                }
                continue;
            }
            memcpy(st, s->ce_state, sizeof(st));
            if (!st[0] && !st[1] && !st[2] && !st[3]) {
                /* Reset IV if TZ has not programmed one. */
                static const uint32_t iv[8] = {
                    0x6a09e667,0xbb67ae85,0x3c6ef372,0xa54ff53a,
                    0x510e527f,0x9b05688c,0x1f83d9ab,0x5be0cd19
                };

                memcpy(st, iv, sizeof(st));
            }
            full = s->ce_input ? s->ce_input->len / 64 : 0;
            for (i = 0; i < full; i++) {
                sm8250_sha256_block(st, s->ce_input->data + i * 64);
            }
            if (!(s->ce_config & (1U << 16))) {
                uint32_t out[8];

                for (i = 0; i < 8; i++) {
                    out[i] = bswap32(st[i]);
                }
                memcpy(buf, out, MIN(len, 32U));
                memcpy(s->ce_state, st, sizeof(st));
                if (s->ce_input) {
                    g_byte_array_remove_range(s->ce_input, 0, full * 64);
                }
            } else {
                uint8_t tail[128];
                unsigned rem = s->ce_input ?
                    s->ce_input->len - full * 64 : 0;
                unsigned pad = rem < 56 ? 56 - rem : 120 - rem;
                uint64_t bits = s->ce_total * 8;

                memset(tail, 0, sizeof(tail));
                if (rem) {
                    memcpy(tail, s->ce_input->data + full * 64, rem);
                }
                tail[rem] = 0x80;
                for (i = 0; i < 8; i++) {
                    tail[rem + pad + i] = bits >> (56 - i * 8);
                }
                sm8250_sha256_block(st, tail);
                if (rem + pad > 56) {
                    sm8250_sha256_block(st, tail + 64);
                }
                for (i = 0; i < 8 && i * 4 < len; i++) {
                    buf[i*4] = st[i] >> 24;
                    buf[i*4+1] = st[i] >> 16;
                    buf[i*4+2] = st[i] >> 8;
                    buf[i*4+3] = st[i];
                }
                memcpy(&regs[(0x36000 + 0x3000) / 4], buf,
                       MIN(len, 32U));
                if (s->ce_input) {
                    g_byte_array_set_size(s->ce_input, 0);
                }
                s->ce_total = 0;
            }
            address_space_write(&address_space_memory, addr,
                                MEMTXATTRS_UNSPECIFIED, buf, len);
        }
        cur += 8;
        if (cur >= fifo_size) {
            cur = 0;
        }
    }
    regs[(pipe_base + 0x800) / 4] = target;
    /*
     * Pipe status at +0x13028: TZ wait loop polls current
     * offset (0x1c088340) and 0x1c08836c, which returns
     * nonzero while status bit17 is clear; completion is
     * bit17 clear (busy while set), bit20 set.
     */
    regs[(pipe_base + 0x28) / 4] =
        (regs[(pipe_base + 0x28) / 4] & ~(1U << 17)) | (1U << 20);
    /*
     * CE status at +0x100: TZ status decode 0x1c043718
     * returns 0 only when (status & 0x302) == 2 (bit1
     * operation-done, error bits 8/9 clear); bit19 alone
     * takes the (status & 0x11) == 0 path and returns
     * 0x20000b, which the finalize wait loop at
     * 0x1c0459bc polls forever (sampled PC 0x1c043760,
     * x22 = 0x20000b, in the first SHA-256 chunk).
     * Synchronous DMA is complete at the doorbell, so
     * report done (bit1 + bit19) with error bits clear.
     */
    regs[(0x36000 + 0x100) / 4] =
        (regs[(0x36000 + 0x100) / 4] & ~0x300U) |
        (1U << 1) | (1U << 19);
}


/*
 * RPMh completion IRQs, SPI 3/4/5 for drv0/1/2 (DTB
 * interrupts; APSS drv2 is SPI 5 / INTID 37, kernel log
 * "HW IRQ 37 is NOT PENDING at GIC", stage 56): each level
 * follows its drv IRQ_STATUS; CMD_ENABLE sets a bit synchronously,
 * IRQ_CLEAR (w1c) drops it.  TZ/ABL poll IRQ_STATUS and do
 * not depend on the line; the kernel rpmh-rsc driver waits
 * for the IRQ and BUGs (rpmh-rsc.c:749) when it never comes.
 */
static void sm8250_rpmh_update_irq(Sm8250AckState *s)
{
    if (s->is_rpmh && s->regs) {
        unsigned drv;

        for (drv = 0; drv < 3; drv++) {
            if (s->irq[drv]) {
                qemu_set_irq(s->irq[drv],
                             s->regs[(drv * 0x10000 + 0xd04) / 4] != 0);
            }
        }
    }
}

/*
 * Adreno GMU HFI queue responder (stage 81).  The CM3
 * firmware is not emulated; this is the other side of
 * the HFI queues the KGSL driver builds in guest RAM
 * (Samsung drivers/gpu/msm/kgsl_hfi.c/.h): queue table
 * {version 0, size 54 dwords, qhdr0_offset 6,
 * qhdr_size 12, num_q 4, num_active_q 4}, qhdr[i]
 * 48 B at +24+i*48 (status, start_addr GMU VA, type,
 * queue_size 1024 dwords, ..., read_index +40,
 * write_index +44), queues 4 KiB each at
 * ALIGN(sizeof(table),16)=224 + i*4096.  Q0 is the
 * host->FW command queue, Q1 the FW->host message
 * queue.  On HOST2GMU_INTR_SET bit0 (hfi_queue_write)
 * each pending command is consumed (read_index
 * advanced, 4-dword aligned for HFI v2) and acked on
 * Q1 as {ACK hdr (type 1, id echo, size 8 dwords),
 * req hdr echo, result 0, data...}; FW_VER (id 1)
 * echoes supported_ver as the version, GET_VALUE
 * (id 12) returns zero data.  GMU2HOST_INTR_INFO
 * bit0 (HFI_IRQ_MSGQ_MASK) is set; the driver polls
 * it (poll_adreno_gmu_reg), clears via
 * GMU2HOST_INTR_CLR, then processes Q1.  DCVS/power
 * effects of the acked commands are nullified; the
 * GPU command processor is not modelled.
 *
 * The table's physical address is found by signature
 * scan of DRAM (page-aligned; hfi_mem is a page
 * allocation) and cached, revalidated per interrupt.
 * Firmware would DMA through the GMU SMMU CB; the
 * scan is a host-side shortcut with identical
 * guest-visible semantics, labelled as such.
 */
static hwaddr sm8250_gmu_hfi_tbl;

static bool sm8250_gmu_hfi_tbl_valid(hwaddr base)
{
    uint32_t hdr[6], q0[12];

    physical_memory_read(base, hdr, sizeof(hdr));
    if (hdr[0] != 0 || hdr[1] != 54 || hdr[2] != 6 ||
        hdr[3] != 12 || hdr[4] != 4 || hdr[5] != 4) {
        return false;
    }
    physical_memory_read(base + 24, q0, sizeof(q0));
    return q0[0] == 1 && q0[3] == 1024 &&
           q0[1] >= 0x60000000U && q0[1] < 0x80000000U;
}

static void sm8250_gmu_hfi_process(Sm8250AckState *s)
{
    hwaddr base = sm8250_gmu_hfi_tbl;
    int iter;

    if (!base || !sm8250_gmu_hfi_tbl_valid(base)) {
        base = 0;
        for (hwaddr pa = 0x80000000ULL; pa < 0x280000000ULL;
             pa += 0x1000) {
            if (sm8250_gmu_hfi_tbl_valid(pa)) {
                base = pa;
                break;
            }
        }
        sm8250_gmu_hfi_tbl = base;
        if (!base) {
            return;
        }
    }
    for (iter = 0; iter < 16; iter++) {
        uint32_t q0[12], q1[12], cmd[8], ack[8];
        uint32_t size, id, i, rd, wr;

        physical_memory_read(base + 24, q0, sizeof(q0));
        physical_memory_read(base + 24 + 48, q1, sizeof(q1));
        rd = q0[10];
        wr = q0[11];
        if (rd == wr || rd >= 1024 || wr >= 1024) {
            break;
        }
        physical_memory_read(base + 224 + rd * 4, cmd,
                             sizeof(cmd));
        size = (cmd[0] >> 8) & 0xff;
        id = cmd[0] & 0xff;
        /* BW_VOTE_TBL is 160 dwords; hdr size field is 8 bits. */
        if (!size) {
            break;
        }
        /* Consume: advance read_index, 4-dword aligned. */
        rd = ((rd + size + 3) & ~3U) % 1024;
        physical_memory_write(base + 24 + 40, &rd, 4);
        /* Ack on Q1. */
        memset(ack, 0, sizeof(ack));
        ack[0] = (1U << 16) | (8U << 8) | id;
        ack[1] = cmd[0];
        ack[2] = 0; /* result */
        if (id == 1) { /* FW_VER: echo supported_ver */
            ack[3] = cmd[1];
        }
        wr = q1[11] % 1024;
        for (i = 0; i < 8; i++) {
            physical_memory_write(base + 224 + 4096 +
                                  ((wr + i) % 1024) * 4,
                                  &ack[i], 4);
        }
        wr = (wr + 8) % 1024;
        physical_memory_write(base + 24 + 48 + 44, &wr, 4);
        /* GMU2HOST_INTR_INFO bit0: message queue. */
        g_hash_table_insert(s->sparse,
            GUINT_TO_POINTER((guint)(0x03d7e648 / 4)),
            GUINT_TO_POINTER(1U));
    }
}

/*
 * Adreno CP ringbuffer / PM4 completion model (stage 82).
 * The SQE microcode is not emulated; this is the other side
 * of the command processor at the level KGSL and Mesa
 * observe (Samsung drivers/gpu/msm/adreno_ringbuffer.c,
 * adreno_pm4types.h, a6xx_reg.h; dword register offsets
 * from GPU base 0x3d00000):
 *   CP_RB_BASE 0x800, CNTL 0x802, RPTR_ADDR 0x804,
 *   RPTR 0x806, WPTR 0x807, RBBM_INT_CLEAR_CMD 0x37,
 *   RBBM_INT_0_MASK 0x38, RBBM_INT_0_STATUS 0x201.
 * On a WPTR write the packets between RPTR and WPTR are
 * walked synchronously: CP_MEM_WRITE and CP_EVENT_WRITE
 * perform their memory writes (CACHE_FLUSH_TS event 4
 * without bit31 raises INT_0_STATUS bit20,
 * A6XX_INT_CP_CACHE_FLUSH_TS, on SPI 300 -- the fence
 * completion KGSL's dispatcher waits for), indirect
 * buffers are followed recursively, type4/type0 register
 * writes land in the GPU regfile, and everything else
 * (draws, state, ME_INIT, markers, yields, waits) is
 * consumed with no rendering effect: no pixels are
 * produced, which is labelled, not hidden.  RPTR and the
 * shadow RPTR in scratch (adreno_get_rptr reads the
 * shadow; adreno_isidle is shadow == wptr for every RB)
 * advance to WPTR.
 *
 * Packet/memory addresses are GPU VAs.  CP DMA goes
 * through the GPU SMMU (0x3da0000, CB aperture at
 * +0x8000, 8 CBs of 0x1000; arm-smmu-regs.h TTBR0 +0x20,
 * TTBCR +0x30), so translation walks the page tables the
 * kernel programmed into whichever CB maps the address.
 * Addresses already in DRAM that no CB maps are used
 * identity (bypass/qtest shape).  Untranslatable writes
 * are dropped and logged, never guessed.
 */
#define SM8250_GPU_RB_BASE      0x2000
#define SM8250_GPU_RB_CNTL      0x2008
#define SM8250_GPU_RB_RPTR_ADDR 0x2010
#define SM8250_GPU_RB_RPTR      0x2018
#define SM8250_GPU_RB_WPTR      0x201c
#define SM8250_GPU_INT_CLEAR    0x00dc
#define SM8250_GPU_INT_MASK     0x00e0
#define SM8250_GPU_INT_STATUS   0x0804

static bool sm8250_smmu_walk(uint64_t ttbr, uint32_t tcr,
                             uint64_t va, hwaddr *pa)
{
    int t0sz = tcr & 0x3f;
    int shift;
    uint64_t table = ttbr & 0x0000fffffffff000ULL;

    if (!table || t0sz < 16 || t0sz > 48 ||
        ((tcr >> 14) & 3) != 0) { /* 4 KiB granule only */
        return false;
    }
    /* io-pgtable arm_lpae levels: T0SZ 32 (CB51, run194)
     * is 3 levels from L1 shift 30, not 2 from shift 21:
     * desc chain top[0]->L2[0x100]->L3[4] for IOVA
     * 0x20004000. */
    shift = t0sz <= 16 ? 39 : t0sz <= 33 ? 30 :
            t0sz <= 42 ? 21 : 12;
    for (;; shift -= 9) {
        uint64_t desc;
        hwaddr entry = table + (((va >> shift) & 0x1ff) << 3);

        if (entry < 0x80000000ULL || entry >= 0x280000000ULL) {
            return false;
        }
        physical_memory_read(entry, &desc, sizeof(desc));
        if (getenv("R8Q_SMMU_WALK")) {
            error_report("sm8250-smmu: walk va=0x%" PRIx64
                         " ttbr=0x%" PRIx64 " tcr=0x%x shift=%d"
                         " entry=0x%" HWADDR_PRIx " desc=0x%" PRIx64,
                         va, ttbr, tcr, shift, entry, desc);
        }
        if (!(desc & 1)) {
            return false;
        }
        if (shift == 12) {
            if (!(desc & 2)) {
                return false;
            }
            *pa = (desc & 0x0000fffffffff000ULL) | (va & 0xfff);
            return true;
        }
        if (!(desc & 2)) { /* block descriptor: 2^shift bytes */
            uint64_t mask = (1ULL << shift) - 1;

            *pa = (desc & 0x0000fffffffff000ULL & ~mask) |
                  (va & mask);
            return true;
        }
        table = desc & 0x0000fffffffff000ULL;
    }
}

/*
 * Scan the enabled context banks at @cb_base (SMMUv2 CB
 * layout, arm-smmu-regs.h: SCTLR +0x00, TTBR0 +0x20,
 * TCR/TTBCR +0x30) for one whose guest-programmed page
 * tables map @va.  Content-driven: the stream-to-CB
 * assignment is the guest's (SMR/S2CR), so no CB index is
 * assumed.  Translation only: descriptor valid/type bits
 * are honoured, permissions/AF are not enforced and no
 * fault is raised (labelled; the ack SMMU has no fault
 * IRQ wiring yet).
 */
static bool sm8250_smmu_cb_translate(hwaddr cb_base, int num_cb,
                                     uint64_t va, hwaddr *pa)
{
    int cb;

    for (cb = 0; cb < num_cb; cb++) {
        hwaddr base = cb_base + cb * 0x1000;
        uint32_t lo, hi, tcr, sctlr;
        uint64_t ttbr;

        physical_memory_read(base, &sctlr, 4);
        if (!(sctlr & 1)) { /* CB SCTLR.M */
            continue;
        }
        physical_memory_read(base + 0x20, &lo, 4);
        physical_memory_read(base + 0x24, &hi, 4);
        physical_memory_read(base + 0x30, &tcr, 4);
        ttbr = lo | ((uint64_t)hi << 32);
        if (sm8250_smmu_walk(ttbr, tcr, va, pa)) {
            return true;
        }
    }
    return false;
}

static bool sm8250_gpu_translate(uint64_t va, hwaddr *pa)
{
    static const hwaddr cb_bases[] = { 0x03da8000, 0x03da4000 };
    int i;

    for (i = 0; i < ARRAY_SIZE(cb_bases); i++) {
        if (sm8250_smmu_cb_translate(cb_bases[i], 8, va, pa) &&
            *pa >= 0x80000000ULL && *pa < 0x280000000ULL) {
            return true;
        }
    }
    if (va >= 0x80000000ULL && va < 0x280000000ULL) {
        *pa = va;
        return true;
    }
    return false;
}

/*
 * Apps SMMU CB aperture: base 0x15000000 + reg_size/2
 * (arm-smmu.c cb_base, IDR1 NUMPAGENDXB 6), 96 CBs.
 * Run171: PCIe2/MHI DMA and MSI addresses are IOVAs in
 * the 0x20000000 aperture, so without this walk every
 * context read and MSI write faulted unmapped and the
 * guest never consumed M0/EE events.
 */
static bool sm8250_apps_smmu_translate_sids(uint64_t va, hwaddr *pa,
                                            const uint32_t *sids,
                                            int num_sids)
{
    /*
     * Stream-specific CB first (run176): scanning all CBs
     * matched CB5's low-VA mapping for the MSI doorbell
     * instead of PCIe2's CB51.  PCIe2 stream IDs
     * 0x1d00/0x1d01 (kona iommu-map; live SMR71 id 0x1d01
     * -> S2CR cbndx 51).  SMR: VALID bit31, MASK
     * bits30:16, ID bits14:0; S2CR CBNDX bits7:0
     * (arm-smmu-regs.h).  IOVA is the table VA directly
     * (run194 desc chain for 0x20004000); the earlier
     * aperture-offset form was an artefact of the wrong
     * starting level for T0SZ 32.
     */
    bool matched = false;
    int i, n;

    for (i = 0; i < num_sids; i++) {
        for (n = 0; n < 128; n++) {
            uint32_t smr, s2cr, mask, id;
            hwaddr cb_base;

            physical_memory_read(0x15000800 + n * 4, &smr, 4);
            if (!(smr & (1u << 31))) {
                continue;
            }
            mask = (smr >> 16) & 0x7fff;
            id = smr & 0x7fff;
            if ((sids[i] & ~mask) != id) {
                continue;
            }
            matched = true;
            physical_memory_read(0x15000c00 + n * 4, &s2cr, 4);
            cb_base = 0x15080000 + (s2cr & 0xff) * 0x1000;
            if (sm8250_smmu_cb_translate(cb_base, 1, va, pa)) {
                return true;
            }
        }
    }
    if (matched) {
        return false; /* stream CB is authoritative */
    }
    return sm8250_smmu_cb_translate(0x15080000, 96, va, pa);
}

bool sm8250_apps_smmu_translate(uint64_t va, hwaddr *pa)
{
    static const uint32_t sids[] = { 0x1d00, 0x1d01 };

    return sm8250_apps_smmu_translate_sids(va, pa, sids,
                                           ARRAY_SIZE(sids));
}

static bool sm8250_gpu_read32(uint64_t va, uint32_t *val)
{
    hwaddr pa;

    if (!sm8250_gpu_translate(va, &pa)) {
        return false;
    }
    physical_memory_read(pa, val, 4);
    return true;
}

static void sm8250_gpu_write32(uint64_t va, uint32_t val)
{
    hwaddr pa;

    if (!sm8250_gpu_translate(va, &pa)) {
        qemu_log_mask(LOG_UNIMP,
                      "sm8250-gpu: CP write to unmapped VA %#llx "
                      "dropped\n", (unsigned long long)va);
        if (getenv("R8Q_CP_DEBUG")) {
            fprintf(stderr, "r8q-cp: write unmapped VA %#llx "
                    "val=%u dropped\n",
                    (unsigned long long)va, val);
        }
        return;
    }
    physical_memory_write(pa, &val, 4);
}

static void sm8250_gpu_update_irq(Sm8250AckState *s)
{
    if (s->irq[0] && s->regs) {
        qemu_set_irq(s->irq[0],
                     (s->regs[SM8250_GPU_INT_STATUS / 4] &
                      s->regs[SM8250_GPU_INT_MASK / 4]) != 0);
    }
}

static void sm8250_cp_walk(Sm8250AckState *s, uint64_t base,
                           uint32_t dwords, int depth);

static void sm8250_cp_packet(Sm8250AckState *s, uint32_t hdr,
                             const uint32_t *p, uint32_t count,
                             int depth)
{
    uint32_t opcode;

    if ((hdr >> 28) == 4) { /* type4 register write */
        uint32_t reg = (hdr >> 8) & 0x7ffff;
        uint32_t i;

        for (i = 0; i < count && reg + i < s->size / 4; i++) {
            hwaddr off = (reg + i) * 4;

            if (off != SM8250_GPU_RB_WPTR &&
                off != SM8250_GPU_RB_RPTR &&
                off != SM8250_GPU_INT_STATUS) {
                s->regs[reg + i] = p[i];
            }
        }
        return;
    }
    if ((hdr >> 28) != 7) {
        if ((hdr >> 30) == 0) { /* type0 register write */
            uint32_t reg = hdr & 0x7fff;
            uint32_t i;

            for (i = 0; i < count && reg + i < s->size / 4; i++) {
                s->regs[reg + i] = p[i];
            }
        }
        return;
    }
    opcode = (hdr >> 16) & 0x7f;
    switch (opcode) {
    case 0x3d: /* CP_MEM_WRITE: addr lo/hi, values... */
        if (count >= 3) {
            uint64_t addr = p[0] | ((uint64_t)p[1] << 32);
            uint32_t i;

            for (i = 2; i < count; i++) {
                sm8250_gpu_write32(addr + (i - 2) * 4, p[i]);
            }
        }
        break;
    case 0x46: /* CP_EVENT_WRITE: event, addr lo/hi, value */
        if (count >= 4) {
            uint64_t addr = p[1] | ((uint64_t)p[2] << 32);

            if (getenv("R8Q_CP_DEBUG")) {
                fprintf(stderr, "r8q-cp: EVENT_WRITE ev=%#x "
                        "addr=%#llx val=%u\n", p[0],
                        (unsigned long long)addr, p[3]);
            }
            sm8250_gpu_write32(addr, p[3]);
            if ((p[0] & 0x7f) == 4 && !(p[0] >> 31)) {
                /* CACHE_FLUSH_TS, interrupt enabled. */
                s->regs[SM8250_GPU_INT_STATUS / 4] |= 1U << 20;
            }
        }
        break;
    case 0x56: /* CP_SET_PSEUDO_REGISTER: (id, addr lo/hi)* */
        {
            uint32_t i;

            for (i = 0; i + 2 < count; i += 3) {
                if (p[i] == 1) {
                    s->cp_save_addr = p[i + 1] |
                        ((uint64_t)p[i + 2] << 32);
                }
            }
        }
        break;
    case 0x62: /* CP_WHERE_AM_I: addr lo/hi (shadow rptr) */
        if (count >= 2) {
            uint64_t addr = p[0] | ((uint64_t)p[1] << 32);

            sm8250_gpu_write32(addr,
                               s->regs[SM8250_GPU_RB_WPTR / 4]);
        }
        break;
    case 0x3f: /* CP_INDIRECT_BUFFER_PFE */
    case 0x37: /* CP_INDIRECT_BUFFER_PFD */
    case 0x3a: /* CP_COND_INDIRECT_BUFFER_PFE */
    case 0x32: /* CP_COND_INDIRECT_BUFFER_PFD */
        if (count >= 3 && depth < 4 && p[2] && p[2] <= 0x100000) {
            uint64_t addr = p[0] | ((uint64_t)p[1] << 32);

            sm8250_cp_walk(s, addr, p[2], depth + 1);
        }
        break;
    default:
        /* Draws/state/ME_INIT/markers/yields/waits: consumed,
         * no rendering effect (labelled in the header). */
        break;
    }
}

static void sm8250_cp_walk(Sm8250AckState *s, uint64_t base,
                           uint32_t dwords, int depth)
{
    uint32_t pos = 0;
    int guard = 0;

    while (pos < dwords && guard++ < 0x200000) {
        uint32_t hdr, count, i;
        g_autofree uint32_t *payload = NULL;

        if (!sm8250_gpu_read32(base + pos * 4, &hdr)) {
            qemu_log_mask(LOG_UNIMP,
                          "sm8250-gpu: CP stream at unmapped VA "
                          "%#llx+%u stopped\n",
                          (unsigned long long)base, pos);
            return;
        }
        if ((hdr >> 28) == 7) {
            count = hdr & 0x3fff;
        } else if ((hdr >> 28) == 4) {
            count = hdr & 0x7f;
        } else if ((hdr >> 30) == 3) {
            count = ((hdr >> 16) & 0x3fff) + 1;
        } else if ((hdr >> 30) == 0) {
            count = ((hdr >> 16) & 0x3fff) + 1;
        } else {
            qemu_log_mask(LOG_UNIMP,
                          "sm8250-gpu: bad PM4 header %#x at "
                          "%#llx+%u stopped\n", hdr,
                          (unsigned long long)base, pos);
            return;
        }
        if (count > 65536 || pos + 1 + count > dwords) {
            qemu_log_mask(LOG_UNIMP,
                          "sm8250-gpu: PM4 packet %#x count %u "
                          "overruns stream %u at +%u stopped\n",
                          hdr, count, dwords, pos);
            return;
        }
        payload = g_new(uint32_t, count ? count : 1);
        for (i = 0; i < count; i++) {
            if (!sm8250_gpu_read32(base + (pos + 1 + i) * 4,
                                   &payload[i])) {
                payload[i] = 0;
            }
        }
        sm8250_cp_packet(s, hdr, payload, count, depth);
        pos += 1 + count;
    }
}

static void sm8250_cp_submit(Sm8250AckState *s, uint32_t wptr)
{
    uint64_t base = s->regs[SM8250_GPU_RB_BASE / 4] |
                    ((uint64_t)s->regs[SM8250_GPU_RB_BASE / 4 + 1]
                     << 32);
    uint64_t shadow = s->regs[SM8250_GPU_RB_RPTR_ADDR / 4] |
                      ((uint64_t)s->regs[SM8250_GPU_RB_RPTR_ADDR / 4 + 1]
                       << 32);
    uint32_t cntl = s->regs[SM8250_GPU_RB_CNTL / 4] & 0x3f;
    uint32_t rb_dwords = cntl ? 1U << (cntl + 1) : 8192;
    uint32_t rptr = s->regs[SM8250_GPU_RB_RPTR / 4] % rb_dwords;
    uint32_t span;

    if (!quirks_enabled("cp-pm4-executor")) {
        return; /* CP never executes: idle check fails truthfully */
    }
    wptr %= rb_dwords;
    span = (wptr + rb_dwords - rptr) % rb_dwords;
    if (getenv("R8Q_CP_DEBUG")) {
        fprintf(stderr, "r8q-cp: submit base=%#llx shadow=%#llx "
                "rptr=%u wptr=%u span=%u\n",
                (unsigned long long)base,
                (unsigned long long)shadow, rptr, wptr, span);
    }
    if (span && base) {
        if (rptr + span <= rb_dwords) {
            sm8250_cp_walk(s, base + rptr * 4, span, 0);
        } else {
            sm8250_cp_walk(s, base + rptr * 4,
                           rb_dwords - rptr, 0);
            sm8250_cp_walk(s, base, span - (rb_dwords - rptr), 0);
        }
    }
    s->regs[SM8250_GPU_RB_RPTR / 4] = wptr;
    if (shadow) {
        sm8250_gpu_write32(shadow, wptr);
    }
    sm8250_gpu_update_irq(s);
}

/*
 * CP preemption switch (stage 82): the kernel triggers a
 * ringbuffer switch by writing CP_CONTEXT_SWITCH_CNTL
 * (dword 0x8a0) bit0 after programming the restore record
 * address in CP_CONTEXT_SWITCH_PRIV_NON_SECURE_RESTORE_ADDR
 * (0x8a3/0x8a4); completion is the CP_SW interrupt (bit 8)
 * with CNTL bit0 clear (adreno_a6xx_preempt.c).  The CP
 * saves the outgoing RB state into the record named by
 * CP_SET_PSEUDO_REGISTER id 1 and restores the incoming
 * record {cntl +16, rptr +20, wptr +24, rptr_addr +32,
 * rbase +40} (struct a6xx_cp_preemption_record,
 * adreno_a6xx.h).  Without this the dispatcher submits to
 * a non-current RB, skips the inline WPTR write, and the
 * drawobj times out every 10 s (stock-observed).
 */
#define SM8250_GPU_CP_PREEMPT_CNTL 0x2280
#define SM8250_GPU_CP_RESTORE_LO   0x228c

static void sm8250_cp_preempt_switch(Sm8250AckState *s)
{
    uint64_t restore = s->regs[SM8250_GPU_CP_RESTORE_LO / 4] |
        ((uint64_t)s->regs[SM8250_GPU_CP_RESTORE_LO / 4 + 1] << 32);
    uint32_t cntl, rptr, wptr, lo, hi;

    if (s->cp_save_addr) {
        sm8250_gpu_write32(s->cp_save_addr + 16,
                           s->regs[SM8250_GPU_RB_CNTL / 4]);
        sm8250_gpu_write32(s->cp_save_addr + 20,
                           s->regs[SM8250_GPU_RB_RPTR / 4]);
        sm8250_gpu_write32(s->cp_save_addr + 24,
                           s->regs[SM8250_GPU_RB_WPTR / 4]);
        sm8250_gpu_write32(s->cp_save_addr + 32,
                           s->regs[SM8250_GPU_RB_RPTR_ADDR / 4]);
        sm8250_gpu_write32(s->cp_save_addr + 36,
                           s->regs[SM8250_GPU_RB_RPTR_ADDR / 4 + 1]);
        sm8250_gpu_write32(s->cp_save_addr + 40,
                           s->regs[SM8250_GPU_RB_BASE / 4]);
        sm8250_gpu_write32(s->cp_save_addr + 44,
                           s->regs[SM8250_GPU_RB_BASE / 4 + 1]);
    }
    if (restore &&
        sm8250_gpu_read32(restore + 16, &cntl) &&
        sm8250_gpu_read32(restore + 20, &rptr) &&
        sm8250_gpu_read32(restore + 24, &wptr) &&
        sm8250_gpu_read32(restore + 32, &lo) &&
        sm8250_gpu_read32(restore + 36, &hi)) {
        s->regs[SM8250_GPU_RB_CNTL / 4] = cntl;
        s->regs[SM8250_GPU_RB_RPTR / 4] = rptr;
        s->regs[SM8250_GPU_RB_RPTR_ADDR / 4] = lo;
        s->regs[SM8250_GPU_RB_RPTR_ADDR / 4 + 1] = hi;
        if (sm8250_gpu_read32(restore + 40, &lo) &&
            sm8250_gpu_read32(restore + 44, &hi)) {
            s->regs[SM8250_GPU_RB_BASE / 4] = lo;
            s->regs[SM8250_GPU_RB_BASE / 4 + 1] = hi;
        }
        s->cp_save_addr = restore;
        if (getenv("R8Q_CP_DEBUG")) {
            fprintf(stderr, "r8q-cp: preempt switch restore=%#llx "
                    "rptr=%u wptr=%u\n",
                    (unsigned long long)restore, rptr, wptr);
        }
        sm8250_cp_submit(s, wptr);
    }
    s->regs[SM8250_GPU_CP_PREEMPT_CNTL / 4] &= ~1U;
    s->regs[SM8250_GPU_INT_STATUS / 4] |= 1U << 8; /* CP_SW */
    sm8250_gpu_update_irq(s);
}

static void sm8250_ack_write(void *opaque, hwaddr offset, uint64_t val,
                             unsigned size)
{
    Sm8250AckState *s = opaque;
    const char *strict_kind = sm8250_ack_strict_kind(s);

    sm8250_prof_access(s, offset, true);

    if (!strcmp(s->name, "sm8250-apss-pdc") &&
        offset >= 0x20000 && offset < 0x20400) {
        /* OS DRV window: IRQ_ENABLE_BANK +0x10, IRQ_i_CFG
         * +0x110+i*4 (mainline qcom-pdc).  Trace writes so
         * wake-GPIO enable/type for PDC82/84 is observed,
         * not assumed. */
        error_report("sm8250-pdc: write off=0x%" HWADDR_PRIx
                     " val=0x%" PRIx64, offset - 0x20000, val);
    }
    if (s->is_catchall &&
        !sm8250_catchall_special_write(offset, size)) {
        sm8250_sparse_store(s, offset, val, size);
        return;
    }
    if (strict_kind) {
        /*
         * Validation only; spmi:status-error injection is
         * consumed/logged here but has no guest-visible NAK yet
         * (status error bits are not modelled -- spec GAP S7).
         */
        r8q_strict_ack_access(s->name, strict_kind, offset, size,
                              true, val);
    }
    if (offset == 0x700 && !strcmp(s->name, "sm8250-qce")) {
        /*
         * qup_uart@0xa90000 GENI TX FIFO: SBL1 writes 4 ASCII
         * bytes LE per write.  Capture to stderr line-buffered
         * instead of forcing "-d unimp" decoding (which logs
         * every FIFO write and throttles stock boot); the rest
         * of the window stays an ACK register file (FIFO-space
         * read at +0xe24, ones mask).  No RX/IRQ model yet.
         */
        static char line[512];
        static unsigned len;
        unsigned i;

        for (i = 0; i < size && i < 4; i++) {
            char c = (val >> (8 * i)) & 0xff;

            if (!c) {
                continue;
            }
            if (len < sizeof(line) - 1) {
                line[len++] = c;
            }
            if (c == '\n' || len == sizeof(line) - 1) {
                line[len] = '\0';
                fputs(line, stderr);
                len = 0;
            }
        }
    } else if (!strstr(s->name, "spmi") &&
               !strstr(s->name, "mmio-ack")) {
        qemu_log_mask(LOG_UNIMP, "%s@%#llx: write %#06" HWADDR_PRIx
                      " <- %#010" PRIx64 "\n", s->name,
                      (unsigned long long)s->ack_base, offset, val);
    }
    if (size == 4 && !strcmp(s->name, "sm8250-ddrss") &&
        offset == 0x68 && s->regs) {
        /*
         * DDRSS mailbox command at 0x09050068: low byte is
         * the target DDR frequency index (observed 2..13,
         * three encodings 0x0901/0x0909/0x0911 in the high
         * halfword, one triple per switch).  SBL1 training
         * aborts (DDR_ABORT, ddr_external_api.c:427) when
         * the DSF shared-struct byte at 0x09060f3d is
         * unchanged after a switch request -- including
         * repeat switches to the same index on later
         * channels, so on hardware that byte cannot be a
         * plain current-index copy; it changes per switch
         * (response counter/toggle, exact encoding
         * unverified).  Model that side effect: increment
         * it once per switch triple.
         */
        if ((val >> 16) == 0x0901) {
            uint32_t *freq = &s->regs[0x10f3c / 4];

            *freq = (*freq & ~0xff00U) |
                    ((((*freq >> 8) & 0xff) + 1) << 8);
        }
    }
    if (size == 4 && s->is_rpmh && offset < 0x40000 &&
        (offset & 0xffff) == 0xd08 && s->regs) {
        /*
         * RSC IRQ_CLEAR at drv base + 0xd08 (TZ 0x1c0a90ec
         * writes 1 << tcs): write-1-to-clear over
         * IRQ_STATUS at +0xd04, itself write-only (reads
         * back 0 via the regfile slot never being stored
         * to by this path; generic store below would
         * otherwise leave the clear mask readable).
         */
        s->regs[(offset - 4) / 4] &= ~(uint32_t)val;
        s->regs[offset / 4] = 0;
        sm8250_rpmh_update_irq(s);
        return;
    }
    if (size == 4 && s->is_rpmh && offset < 0x40000 && s->regs &&
        (offset & 0xffff) >= 0xd00 &&
        ((offset & 0xffff) - 0xd00) % 0x2a0 == 0x14 &&
        (val & (1U << 24))) {
        /*
         * TCS CONTROL at drv base + 0xd00 + tcs * 0x2a0
         * + 0x14, AMC trigger bit24 (kernel rpmh-rsc.c
         * RSC_DRV_CONTROL / TCS_AMC_MODE_TRIGGER;
         * CMD_ENABLE is +0x1c, STATUS +0x18, commands
         * at +0x30 + cmd * 0x14: MSGID/ADDR/DATA/
         * STATUS/RESP_DATA).  TZ programs the rail
         * commands, clears IRQ_STATUS via IRQ_CLEAR,
         * sets CONTROL trigger and polls IRQ_STATUS
         * bit tcs at +0xd04 (PC link 0x1c0a90d0); the
         * kernel triggers the same way and its ISR
         * then checks each enabled command's
         * CMD_STATUS ISSUED (bit8) / COMPL (bit16).
         * Completing on the CONTROL write without
         * CMD_STATUS (stage 43-56, mislabelled
         * CMD_ENABLE and gated on the TCS+0 word)
         * made every kernel request "Incomplete"
         * (err=-5, probe199).  QEMU TCS commands
         * complete synchronously on trigger (rail
         * effects nullified): set ISSUED|COMPL for
         * CMD_ENABLE-enabled commands, record write
         * values so read commands return them in
         * RESP_DATA, and report completion in
         * IRQ_STATUS; IRQ_CLEAR above clears it.
         * Setup CMD_ENABLE writes without trigger
         * (TZ TCS setup) must not complete.
         */
        unsigned tcs = ((offset & 0xffff) - 0xd00) / 0x2a0;
        hwaddr tcs_base = (offset & ~0xffffU) + 0xd00 + tcs * 0x2a0;
        uint32_t enable = s->regs[(tcs_base + 0x1c) / 4];
        unsigned cmd;

        if (tcs < ((offset >> 16) == 2 ? 8U : 4U) && enable) {
            for (cmd = 0; cmd < 16; cmd++) {
                hwaddr cbase = tcs_base + 0x30 + cmd * 0x14;
                uint32_t msgid, addr, data;
                unsigned slot;

                if (!(enable & (1U << cmd))) {
                    continue;
                }
                msgid = s->regs[cbase / 4];
                addr = s->regs[(cbase + 4) / 4];
                data = s->regs[(cbase + 8) / 4];
                slot = (addr >> 4) & 0x3ff;
                while (s->rpmh_addr[slot] &&
                       s->rpmh_addr[slot] != addr) {
                    slot = (slot + 1) & 0x3ff;
                }
                if (msgid & (1U << 16)) { /* CMD_MSGID_WRITE */
                    s->rpmh_addr[slot] = addr;
                    s->rpmh_data[slot] = data;
                } else {
                    s->regs[(cbase + 0x10) / 4] =
                        s->rpmh_addr[slot] == addr ?
                        s->rpmh_data[slot] : 0;
                }
                s->regs[(cbase + 0xc) / 4] =
                    (1U << 8) | (1U << 16);
            }
            s->regs[((offset & ~0xffffU) + 0xd04) / 4] |= 1U << tcs;
            sm8250_rpmh_update_irq(s);
        }
    }
    if (size == 4 && s->is_rpmh && offset < 0x40000 && s->regs &&
        (offset & 0xffff) >= 0xd30 &&
        (((offset & 0xffff) - 0xd30) % 0x2a0) % 0x14 == 0 &&
        ((offset & 0xffff) - 0xd30) % 0x2a0 < 16 * 0x14) {
        /*
         * New command MSGID: clear its CMD_STATUS so a
         * reused TCS does not report the previous
         * request's completion before trigger.
         */
        s->regs[(offset + 0xc) / 4] = 0;
    }
    if (size == 4 && !strcmp(s->name, "sm8250-pimem") &&
        offset >= 0x78 && offset <= 0x80 && !(offset & 3) &&
        s->regs) {
        /*
         * Pimem init command completion: XBL_SEC (SMC from
         * SBL1 "Pimem init cmd, entry", handler 0x146a0b1c)
         * programs 0x50 PRNG bytes into the key registers at
         * +0x04/+0x14/+0x1000c, sets ctrl +0x78 bit0, polls
         * status +0x98 bit0 clear (busy), then sets ctrl
         * bit1 and polls status bit0 set (done) at
         * 0x146a0d18.  The catch-all regfile never set it, so
         * boot hung there with PRNG reads last.  There is no
         * persistent-memory encryption engine to run in
         * QEMU (RAM is plain), so complete the command
         * synchronously: status bit0 reads set after the
         * bit1 command write, clear before it, and the
         * error field (+0x98 & 0x1fff, checked on entry)
         * stays clear apart from the done bit.
         *
         * Regions 1/2 (ctrl +0x7c/+0x80, status +0x9c/+0xa0):
         * TZ 0x1c061b40 (region argument 1 or 2) raises ctrl
         * bit1 at 0x1c062084 and polls status bit0 set at
         * 0x1c0620ac (stage-45 stop: region 1, 1 MiB, polled
         * +0x9c forever).  Edge semantics: bit0 rising clears
         * status (XBL_SEC busy poll), bit1 rising sets it;
         * both rising in one write is unobserved, bit1 wins.
         */
        uint32_t prev = s->regs[offset / 4];
        uint32_t *status = &s->regs[(offset + 0x20) / 4];

        if ((val & 1U) && !(prev & 1U)) {
            *status &= ~1U;
        }
        if ((val & 2U) && !(prev & 2U)) {
            *status |= 1U;
        }
    }
    if (!strcmp(s->name, "sm8250-reset") && offset == 0) {
        /*
         * SoC reset trigger at 0x0c264000 (APCS region, near
         * the secure watchdog at 0x0c230000 and QTimer at
         * 0x0c220000; exact block name unverified).  Three
         * independent stock sites write 0 here and then
         * dead-loop waiting for the reset: TZ sec-data
         * completion 0x1c0f7aa4 (after PMIC reset sequence
         * 0x1c0985d4(1), stage 34 stop), TZ fatal
         * 0x1c0c7754, and XBL_SEC fatal 0x1468a14c.  Model
         * the write as a guest system reset: the PBL stub
         * reset handler re-enters XBL_SEC, MMIO regfiles
         * and UFS contents persist (warm reset), so state
         * sec-data provisioned before requesting the reset
         * is visible to the next boot like hardware.
         */
        info_report("r8q: guest SoC reset requested via "
                    "0x0c264000");
        sm8250_snapshot_retained();
        qemu_system_reset_request(SHUTDOWN_CAUSE_GUEST_RESET);
        return;
    }
    if (size == 4 && !strcmp(s->name, "sm8250-llcc") &&
        (offset & 0xffff) == 0x8020 && s->regs) {
        /* Command determines the +0x8070 state readback. */
        s->regs[(offset + 0x50) / 4] = val;
    }
    if (size == 4 && s->is_spmi_arbiter && offset >= 0x900 &&
        offset < 0x900 + 512 * 4 && (offset & 3) == 0) {
        sm8250_spmi_map[(offset - 0x900) / 4] = val;
    }
    if (size == 4 && s->is_spmi_ee &&
        ((val >> 27) == 1 || (val >> 27) == 13 ||
         (val >> 27) == 15) &&
        (offset & 0x7f) == 0 && offset / 0x80 < 512) {
        /* Observer read: EXT_READL(1)/EXT_READ(13)/READ(15)
         * opcodes (kernel fmt_cmd_v2); SBL1 uses 1. */
        unsigned ch = offset / 0x80;
        unsigned addr = (val >> 4) & 0xff;
        unsigned len = (val & 0xf) + 1;
        uint32_t data = 0;
        sm8250_devcfg_counts_install();
        unsigned i;

        if (addr == 0x4c && len == 4 &&
            ((sm8250_spmi_map[ch] >> 8) & 0xff) == 0x70) {
            unsigned slave = (sm8250_spmi_map[ch] >> 16) & 0xf;

            data = sm8250_pbs_ram[slave]
                   [sm8250_pbs_ptr[slave]++ & 8191];
            if (s->regs && (offset + 0x18) / 4 < s->size / 4) {
                s->regs[(offset + 0x18) / 4] = data;
            }
        } else for (i = 0; i < len && i < 8; i++) {
            if (i == 4) {
                if (s->regs && (offset + 0x18) / 4 < s->size / 4) {
                    s->regs[(offset + 0x18) / 4] = data;
                }
                data = 0;
            }
            data |= (uint32_t)*sm8250_pmic_reg(ch, addr + i)
                    << (8 * (i & 3));
        }
        if (s->regs && (offset + 0x18 + (len > 4 ? 4 : 0)) / 4 <
                        s->size / 4) {
            s->regs[(offset + 0x18 + (len > 4 ? 4 : 0)) / 4] = data;
        }
        qemu_log_mask(LOG_UNIMP,
                      "spmi-rd slave=%u periph=%02x addr=%02x len=%u\n",
                      (sm8250_spmi_map[ch] >> 16) & 0xf,
                      (sm8250_spmi_map[ch] >> 8) & 0xff, addr, len);
        sm8250_spmi_gpio_trace(ch, false, addr, len, data);
        if (addr == 0 && len == 7) {
            /* SBL1 PM peripheral scan read (devcfg prop131 bitmap). */
            uint32_t map = sm8250_spmi_map[ch];
            uint8_t *r = sm8250_pmic_reg(ch, 0);
            fprintf(stderr,
                "spmi-scan ch=%u slave=%u periph=%02x "
                "b0=%02x b1=%02x type=%02x subtype=%02x\n",
                ch, (map >> 16) & 0xf, (map >> 8) & 0xff,
                r[0], r[1], r[4], r[5]);
        }
    }
    if (size == 4 && s->is_spmi_apid &&
        quirks_enabled("spmi-arbiter-irq") &&
        ((offset & 0xffff) == 0x100 || (offset & 0xffff) == 0x108) &&
        offset / 0x10000 < 512) {
        unsigned ch = offset / 0x10000;

        if ((offset & 0xffff) == 0x100) {
            sm8250_spmi_acc_enable[ch] = val & 1;
            sm8250_spmi_irq_recompute(s, ch);
        } else {
            sm8250_spmi_irq_status[ch] &= ~val;
            sm8250_spmi_irq_line(s);
        }
    }
    if (size == 4 && s->is_spmi_apid &&
        ((val & (1U << 26)) || (val >> 27) == 0 ||
         (val >> 27) == 2 || (val >> 27) == 14) &&
        (offset & 0xffff) == 0 && offset / 0x10000 < 512) {
        /* RW write: EXT_WRITEL(0)/EXT_WRITE(2)/WRITE(14)
         * opcodes (kernel fmt_cmd_v2); SBL1 sets bit26
         * with opcode 0.  Read opcodes never write. */
        unsigned ch = offset / 0x10000;
        unsigned addr = (val >> 4) & 0xff;
        unsigned len = (val & 0xf) + 1;
        uint32_t data = s->regs ? s->regs[(offset + 0x10) / 4] :
            GPOINTER_TO_UINT(g_hash_table_lookup(
                s->sparse,
                GUINT_TO_POINTER((guint)((offset + 0x10) / 4))));
        unsigned i;
        uint32_t data0 = data;

        if (((sm8250_spmi_map[ch] >> 8) & 0xff) == 0x70 &&
            addr >= 0x40 && addr <= 0x42) {
            sm8250_pbs_ptr[(sm8250_spmi_map[ch] >> 16) & 0xf] = 0;
        }
        if (addr == 0x48 && len == 4 &&
            ((sm8250_spmi_map[ch] >> 8) & 0xff) == 0x70) {
            unsigned slave = (sm8250_spmi_map[ch] >> 16) & 0xf;

            sm8250_pbs_ram[slave][sm8250_pbs_ptr[slave]++ & 8191] =
                data;
        } else for (i = 0; i < len && i < 8; i++) {
            if (i == 4) {
                data = s->regs ? s->regs[(offset + 0x14) / 4] :
                    GPOINTER_TO_UINT(g_hash_table_lookup(
                        s->sparse,
                        GUINT_TO_POINTER((guint)((offset + 0x14) / 4))));
            }
            if (((sm8250_spmi_map[ch] >> 16) & 0xf) == 0 &&
                ((sm8250_spmi_map[ch] >> 8) & 0xff) == 0x08 &&
                addr + i == 0x8c) {
                continue; /* PON status, see preset above */
            }
            if (((sm8250_spmi_map[ch] >> 16) & 0xf) == 0 &&
                ((sm8250_spmi_map[ch] >> 8) & 0xff) == 0xc1 &&
                (addr + i == 0x08 || addr + i == 0x40)) {
                continue; /* GPIO1 LP5 strap, see preset above */
            }
            {
                uint8_t byte = (data >> (8 * (i & 3))) & 0xff;
                uint8_t *reg = sm8250_pmic_reg(ch, addr + i);

                if (quirks_enabled("spmi-arbiter-irq") &&
                    addr + i == 0x15) {
                    *reg |= byte; /* EN_SET */
                } else if (quirks_enabled("spmi-arbiter-irq") &&
                           addr + i == 0x16) {
                    *sm8250_pmic_reg(ch, 0x15) &= ~byte;
                    *reg = 0; /* EN_CLR */
                } else if (quirks_enabled("spmi-arbiter-irq") &&
                           addr + i == 0x14) {
                    *sm8250_pmic_reg(ch, 0x18) &= ~byte;
                    *reg = 0; /* LATCHED_CLR */
                } else {
                    *reg = byte;
                }
            }
        }
        qemu_log_mask(LOG_UNIMP,
                      "spmi-wr slave=%u periph=%02x addr=%02x len=%u\n",
                      (sm8250_spmi_map[ch] >> 16) & 0xf,
                      (sm8250_spmi_map[ch] >> 8) & 0xff, addr, len);
        sm8250_spmi_gpio_trace(ch, true, addr, len, data0);
        if (quirks_enabled("spmi-arbiter-irq") &&
            addr < 0x19 && addr + len > 0x14) {
            sm8250_spmi_irq_recompute(s, ch);
        }
    }
    if (s->regs && offset / 4 < s->size / 4) {
        if (size == 8) {
            s->regs[offset / 4] = val;
            if (offset / 4 + 1 < s->size / 4) {
                s->regs[offset / 4 + 1] = val >> 32;
            }
        } else if (size == 4) {
            s->regs[offset / 4] = val;
            if (s->self_clear_bit0 &&
                !(s->is_gcc && (sm8250_gcc_gdscr(offset) ||
                                sm8250_gcc_branch_cbcr(offset) ||
                                offset == 0x4 || offset == 0x1c004 ||
                                offset == 0x76004 || offset == 0x1004))) {
                /* GCC PLL update trigger bit0 self-clears;
                 * GDSCR SW_COLLAPSE and camera AXI CBCR
                 * enable bit0 must stick (stage 67); PLL L_VAL
                 * is data, not a trigger (41 at 0x76004). */
                s->regs[offset / 4] &= ~1U;
            }
            if ((!strcmp(s->name, "sm8250-camcc") &&
                 sm8250_camcc_rcg_cmd(offset)) ||
                (!strcmp(s->name, "sm8250-videocc") &&
                 sm8250_videocc_rcg_cmd(offset)) ||
                (!strcmp(s->name, "sm8250-npucc") &&
                 sm8250_npucc_rcg_cmd(offset)) ||
                (!strcmp(s->name, "sm8250-gpucc") &&
                 offset == 0x1120)) {
                /* RCG2 CMD_UPDATE completes synchronously. */
                s->regs[offset / 4] &= ~1U;
            }
            if (!strcmp(s->name, "sm8250-npucc") &&
                (offset == 0x1060 || offset == 0x1400)) {
                /*
                 * NPUCC RCG CMD update bits (stage 55
                 * probe191/192: ClockDxe root-clock helper
                 * 0x9b375f78 sets bit0 at +0x1060, descriptor
                 * 0x9b3913c8, then polls it clear unbounded
                 * at 0x9b375fb0; descriptor table also lists
                 * +0x1400 with the same RCG vtable
                 * 0x9b3958f0).  Update completes
                 * synchronously, like DISPCC RCG CMDs; these
                 * offsets are exempt from CBCR CLK_OFF
                 * semantics in ack_read.
                 */
                s->regs[offset / 4] &= ~1U;
            }
            if (!strcmp(s->name, "sm8250-dispcc") &&
                offset != 0 && offset != 0x38 &&
                offset != 0x1000 && offset != 0x1038 &&
                offset != 0x2080 && offset != 0x3000 &&
                offset != 0x10000) {
                /*
                 * DISPCC RCG CMD update bits (probe163/166):
                 * DXE root-clock helper 0x9b375f78 sets bit0
                 * then polls it clear unbounded (tbnz at
                 * 0x9b375fb0), observed at +0x22c0/+0x22bc
                 * and next at +0x20f8.  Update completes
                 * synchronously in QEMU, like GCC.  Branch
                 * CBCR enable bit0 must stick (CLK_OFF
                 * semantics in ack_read) and PLL MODE bit0
                 * is the PLL output enable (stage 52), so
                 * the observed CBCR and PLL MODE offsets
                 * are exempt; other DISPCC registers follow
                 * the GCC self-clear rule.
                 */
                s->regs[offset / 4] &= ~1U;
            }
            if (s->is_rpmh && (offset & 0xfff) == 0x28 && (val & 1)) {
                /*
                 * RPMh TCS trigger: accept-and-complete, set
                 * completion bit29 in the TCS status register
                 * SBL1 polls (observed at 0x18280000).
                 */
                s->regs[(offset & ~0xfffull) / 4] |= 1U << 29;
            }
        } else {
            uint32_t mask = (1u << (size * 8)) - 1;
            int shift = (offset & 3) * 8;

            s->regs[offset / 4] = (s->regs[offset / 4] &
                                   ~(mask << shift)) |
                                  ((uint32_t)val << shift);
        }
    } else if (s->sparse) {
        /*
         * Catch-all window: sparse register file so stock code
         * that writes a control register and verifies readback
         * (e.g. XBL_SEC SMMU/xPU config at 0x1dc1010) succeeds
         * for blocks not yet promoted to a named ACK model.
         */
        sm8250_sparse_store(s, offset, val, size);
    }
    if (size == 4 && s->sparse && s->is_catchall &&
        (offset == 0x0af21c08 || offset == 0x0af21c14 ||
         offset == 0x0af21eb4 ||
         (offset >= 0x0af21c30 && offset < 0x0af21d70 &&
          (offset - 0x0af21c30) % 0x14 == 0) ||
         (offset >= 0x0af21ed0 && offset < 0x0af21f10 &&
          (offset - 0x0af21ed0) % 0x14 == 0))) {
        /*
         * Display RPMh RSC completion (disp_rsc af20000,
         * tcs-offset 0x1c00, sleep TCS0 / wake TCS1, SPI 129):
         * the wake vote at bootanim (TCS1 CONTROL af21eb4
         * trigger 0x1010000, CMD_ENABLE 7) waited for a
         * completion IRQ that never came; rpmh_rsc_debug
         * BUGged on the timeout and panic spun in
         * msm_trigger_wdog_bite udelay at guest t~336
         * (stage 91 host diagnosis).  Complete synchronously
         * like the APSS RSC: CMD_STATUS ISSUED|COMPL for
         * CMD_ENABLE-enabled commands, IRQ_STATUS
         * (af21c04) bit per TCS, level on SPI 129;
         * IRQ_CLEAR (af21c08) is write-1-to-clear.  A new
         * command MSGID clears its CMD_STATUS so a reused
         * TCS cannot report stale completion.  Rail effects
         * nullified; no active TCS in DT config.
         */
        uint32_t status = GPOINTER_TO_UINT(g_hash_table_lookup(
            s->sparse, GUINT_TO_POINTER(0x0af21c04 / 4)));

        if (offset == 0x0af21c08) {
            status &= ~(uint32_t)val;
            sm8250_sparse_store(s, 0x0af21c04, status, 4);
            sm8250_sparse_store(s, offset, 0, 4);
        } else if (offset == 0x0af21c14 || offset == 0x0af21eb4) {
            if (val & (1U << 24)) {
                unsigned tcs = offset == 0x0af21eb4 ? 1 : 0;
                uint32_t enable = GPOINTER_TO_UINT(
                    g_hash_table_lookup(
                        s->sparse,
                        GUINT_TO_POINTER((offset + 8) / 4)));
                unsigned cmd;

                for (cmd = 0; cmd < 16; cmd++) {
                    if (enable & (1U << cmd)) {
                        sm8250_sparse_store(
                            s, offset + 0x1c + cmd * 0x14 + 0xc,
                            (1U << 8) | (1U << 16), 4);
                    }
                }
                if (enable) {
                    status |= 1U << tcs;
                    sm8250_sparse_store(s, 0x0af21c04, status, 4);
                }
            }
        } else {
            sm8250_sparse_store(s, offset + 0xc, 0, 4);
        }
        if (s->irq[0]) {
            qemu_set_irq(s->irq[0], status != 0);
        }
    }
    if (size == 4 && s->sparse &&
        !strcmp(s->name, "sm8250-mmio-ack") &&
        (offset == 0x03d7e000 || offset == 0x03d7e618 ||
         offset == 0x03d7e650 || offset == 0x03d7e644)) {
        /*
         * Adreno GMU (CM3) boot/HFI handshake, stage 81.
         * KGSL register offsets are dword indices from the
         * GPU base 0x3d00000 (a6xx_reg.h, Samsung
         * drivers/gpu/msm): CM3_SYSRESET 0x1f800 ->
         * 0x3d7e000, CM3_FW_INIT_RESULT 0x1f81c ->
         * 0x3d7e070, HFI_CTRL_STATUS 0x1f980 ->
         * 0x3d7e600, HFI_CTRL_INIT 0x1f986 -> 0x3d7e618,
         * HOST2GMU_INTR_SET 0x1f994 -> 0x3d7e650.  The
         * GMU window (kona-gpu.dtsi gmu@3d6a000) is in
         * the catch-all, so keyed by absolute address;
         * no new ack device (snapshot vmstate compat).
         * The CM3 core/firmware is not emulated: the
         * other side of the handshake completes
         * synchronously, exactly the bits the driver
         * polls (adreno_a6xx_gmu.c): SYSRESET=0 (bring
         * out of reset) -> FW_INIT_RESULT 0x100 (mask
         * 0x1ff; guest clears it to 0 before start, so
         * a stale value cannot fake a boot), SYSRESET=1
         * -> result 0; HFI_CTRL_INIT=1 ->
         * HFI_CTRL_STATUS bit0; cooperative-reset
         * HOST2GMU_INTR_SET bit17 -> FW_INIT_RESULT
         * bit11 (0x800 snapshot-ready).  HFI queue
         * messages, DCVS/power effects and the GPU
         * command processor are NOT modelled here;
         * whatever polls next is the next exact stop.
         */
        if (offset == 0x03d7e000) {
            g_hash_table_insert(s->sparse,
                GUINT_TO_POINTER((guint)(0x03d7e070 / 4)),
                GUINT_TO_POINTER(val ? 0U : 0x100U));
        } else if (offset == 0x03d7e618 && (val & 1U)) {
            g_hash_table_insert(s->sparse,
                GUINT_TO_POINTER((guint)(0x03d7e600 / 4)),
                GUINT_TO_POINTER(1U));
        } else if (offset == 0x03d7e650 && (val & (1U << 17))) {
            guint key = (guint)(0x03d7e070 / 4);
            uint32_t cur = GPOINTER_TO_UINT(g_hash_table_lookup(
                               s->sparse, GUINT_TO_POINTER(key)));

            g_hash_table_insert(s->sparse, GUINT_TO_POINTER(key),
                GUINT_TO_POINTER(cur | 0x800U));
        } else if (offset == 0x03d7e650 && (val & 1U)) {
            /* HOST2GMU HFI command queue doorbell. */
            if (quirks_enabled("gmu-hfi-responder")) {
                sm8250_gmu_hfi_process(s);
            }
        }
        if (offset == 0x03d7e650 && val) {
            /*
             * OOB requests (a6xx_gmu_oob_set, non-legacy):
             * req r sets HOST2GMU bit30-2r, FW acks in
             * GMU2HOST_INTR_INFO bit31-r (oob_gpu r=0:
             * set 0x40000000, check 0x80000000).  Clear
             * requests are odd bits 31-2r, no ack polled.
             * Power effect (GX rail on) nullified.
             */
            guint info_key = (guint)(0x03d7e648 / 4);
            uint32_t info = GPOINTER_TO_UINT(g_hash_table_lookup(
                                s->sparse,
                                GUINT_TO_POINTER(info_key)));
            int r;

            for (r = 0; r < 6; r++) {
                if (val & (1U << (30 - 2 * r))) {
                    info |= 1U << (31 - r);
                }
            }
            g_hash_table_insert(s->sparse,
                                GUINT_TO_POINTER(info_key),
                                GUINT_TO_POINTER(info));
        }
        if (offset == 0x03d7e644 && val) {
            /* GMU2HOST_INTR_CLR: written bits clear INFO. */
            guint info_key = (guint)(0x03d7e648 / 4);
            uint32_t info = GPOINTER_TO_UINT(g_hash_table_lookup(
                                s->sparse,
                                GUINT_TO_POINTER(info_key)));

            g_hash_table_insert(s->sparse,
                                GUINT_TO_POINTER(info_key),
                                GUINT_TO_POINTER(info & ~(uint32_t)val));
        }
    }
    if (size == 4 && offset == 0 &&
        !strcmp(s->name, "sm8250-tcsr-scratch") && s->regs &&
        sm8250_scratch_bit4_pending && !(val & 0x30U)) {
        /*
         * SBL1 dload_check consumption write (0x14817ecc
         * clears bits 0x30): re-present bit4 for the TZ
         * sec-data gate (0x1c0d2754 tests scratch & 0x10
         * via 0x14690724).  TZ sets bit4 before requesting
         * the sec-data reset (0x1c04b510 via 0x14690704)
         * and XBL_SEC has a re-set path (0x1469eb68), but
         * the exact stock setter/timing after SBL1 is
         * unverified; presenting bit4 from reset instead
         * makes SBL1 take the s2 DDR path and
         * boot_clock_init_rpm faults on the null clock
         * table pointer (stage 39/40 probes), while
         * presenting it at TZ entry lets fresh TZ init
         * complete to HYP.  Labelled model, not silicon
         * truth.
         */
        s->regs[0] |= 0x10U;
        sm8250_scratch_bit4_pending = false;
    }
    if (size == 4 && !strcmp(s->name, "sm8250-cryptobam") &&
        offset >= 0x13818 && offset < 0x13818 + 8 * 0x1000 &&
        ((offset - 0x13818) & 0xfff) == 0) {
        sm8250_cryptobam_doorbell(s, (offset - 0x13818) / 0x1000,
                                  val);
    }
    if (size == 4 && s->regs && !strcmp(s->name, "sm8250-gpu")) {
        /* CP submission / RBBM interrupt control (stage 82,
         * see sm8250_cp_submit).  INT_CLEAR_CMD is w1c on
         * INT_0_STATUS; the IRQ line follows status & mask. */
        if (offset == SM8250_GPU_RB_WPTR) {
            sm8250_cp_submit(s, val);
        } else if (offset == SM8250_GPU_CP_PREEMPT_CNTL &&
                   (val & 1)) {
            sm8250_cp_preempt_switch(s);
        } else if (offset == SM8250_GPU_INT_CLEAR) {
            s->regs[SM8250_GPU_INT_STATUS / 4] &= ~(uint32_t)val;
            sm8250_gpu_update_irq(s);
        } else if (offset == SM8250_GPU_INT_MASK) {
            sm8250_gpu_update_irq(s);
        }
    }
}

/*
 * The TLMM xPU shares the TLMM base (0x0f000000): TZ
 * programs its regions secure, the kernel drives GPIO
 * non-secure, same addresses (pins 0-7 under the xPU
 * window).  Decode by security state when the TLMM model
 * is present (cam/esoc quirks); without it, and for secure
 * accesses, the xPU ACK behaves exactly as before.
 */
static Sm8250TlmmState *sm8250_tlmm_dev;

static bool sm8250_ack_tlmm_ns(Sm8250AckState *s, MemTxAttrs attrs)
{
    return s->tlmm_xpu && !attrs.secure && sm8250_tlmm_dev;
}

static void sm8250_ack_trace_first(Sm8250AckState *s, bool write,
                                   hwaddr offset, uint64_t val)
{
    unsigned idx = offset / 4;
    uint64_t *bits = write ? s->trace_wr : s->trace_rd;

    if (!s->trace_first || !bits || idx >= s->size / 4) {
        return;
    }
    if (!(bits[idx / 64] & (1ULL << (idx % 64)))) {
        bits[idx / 64] |= 1ULL << (idx % 64);
        error_report("%s: first %s off=0x%" HWADDR_PRIx
                     " val=0x%" PRIx64,
                     s->name, write ? "write" : "read", offset, val);
    }
}

static MemTxResult sm8250_ack_read_attrs(void *opaque, hwaddr offset,
                                         uint64_t *data, unsigned size,
                                         MemTxAttrs attrs)
{
    Sm8250AckState *s = opaque;

    if (sm8250_ack_tlmm_ns(s, attrs)) {
        *data = sm8250_tlmm_mmio_read(sm8250_tlmm_dev, offset, size);
        return MEMTX_OK;
    }
    *data = sm8250_ack_read(opaque, offset, size);
    sm8250_ack_trace_first(s, false, offset, *data);
    if (s->trace_pc && current_cpu) {
        error_report("%s: pc-read pc=0x%" PRIx64
                     " secure=%d off=0x%" HWADDR_PRIx
                     " val=0x%" PRIx64,
                     s->name, ARM_CPU(current_cpu)->env.pc,
                     attrs.secure, offset, *data);
    }
    return MEMTX_OK;
}

static MemTxResult sm8250_ack_write_attrs(void *opaque, hwaddr offset,
                                          uint64_t data, unsigned size,
                                          MemTxAttrs attrs)
{
    Sm8250AckState *s = opaque;

    if (sm8250_ack_tlmm_ns(s, attrs)) {
        sm8250_tlmm_mmio_write(sm8250_tlmm_dev, offset, data, size);
        return MEMTX_OK;
    }
    sm8250_ack_trace_first(s, true, offset, data);
    if (s->trace_pc && current_cpu) {
        error_report("%s: pc-write pc=0x%" PRIx64
                     " secure=%d off=0x%" HWADDR_PRIx
                     " val=0x%" PRIx64,
                     s->name, ARM_CPU(current_cpu)->env.pc,
                     attrs.secure, offset, data);
    }
    sm8250_ack_write(opaque, offset, data, size);
    if (s->corr_mirror && s->regs && size == 4 &&
        offset < 0x2000 && offset + 0x4000 < s->size) {
        /*
         * QFPROM corrected region (+0x4000) mirrors raw fuse
         * rows with ECC on silicon; the ack regfile kept them
         * independent, so TZ sec-data blows (raw 0x1d8 =
         * 0x1800000, run250) read back 0 at corrected 0x41d8
         * where the TZ app checks them.  Blow-only OR.
         */
        s->regs[(offset + 0x4000) / 4] |= (uint32_t)data;
    }
    return MEMTX_OK;
}

static const MemoryRegionOps sm8250_ack_ops = {
    /* Attrs variants only: plain .read/.write would shadow
     * them in dispatch and lose the TLMM secure/NS split. */
    .read_with_attrs = sm8250_ack_read_attrs,
    .write_with_attrs = sm8250_ack_write_attrs,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 8 },
    .impl = { .min_access_size = 1, .max_access_size = 4 },
};

/*
 * Warm-reset retained state: TZ EL3 resume init expects
 * SRAM state fresh init registered (fn pointers
 * 0x1468d120/128, initialised byte 0x1468e3d0), and SBL1
 * XBL on reset, clobbering it.  Snapshot at the reset
 * trigger, restore from the PBL stub reset handler after
 * its reload.  Region from stock ELF segment maps:
 * tz.mbn SRAM segments 0x14680000..0x14693a00 only.
 * Restoring the wider 0x14680000..0x146b3000 window
 * (stage 36) also clobbered the PBL stub's fresh
 * XBL_SEC reload (code 0x1469b000, data 0x146aa000,
 * page tables 0x14698000) with post-TZ state; warm
 * XBL_SEC then took an EL3 sync exception reading the
 * APDP buffer at 0x80633e00 in its hash-verify SMC
 * (0x1469ccdc, fatal 5 at 0x1469c6fc) and reset again
 * (stage 37).  On hardware PBL reloads XBL_SEC fresh
 * while TZ SRAM is retained.  (SBL1 data/BSS restore
 * was tried and exception-loops second boot; SBL1
 * re-derives its state, stage 36.)
 */
static bool sm8250_warm_reset;
static uint8_t sm8250_retained_tz[0x18000];
/* DSF shared struct SRAM 0x09060000..0x09070000 (see ack reset). */
static uint8_t sm8250_retained_dsf[0x10000];

bool sm8250_warm_reset_pending(void)
{
    return sm8250_warm_reset;
}

void sm8250_restore_retained(void)
{
    if (!sm8250_warm_reset) {
        return;
    }
    physical_memory_write(0x14680000ULL, sm8250_retained_tz,
                          sizeof(sm8250_retained_tz));
}

static void sm8250_snapshot_retained(void)
{
    physical_memory_read(0x14680000ULL, sm8250_retained_tz,
                         sizeof(sm8250_retained_tz));
    physical_memory_read(0x09060000ULL, sm8250_retained_dsf,
                         sizeof(sm8250_retained_dsf));
    /*
     * Boot shared-info s2/s3 flag at SRAM 0x146bf01c:
     * SBL1 boot_dload_check (0x148181b8) on the warm
     * path (TCSR scratch bits 0x30 consumed by
     * 0x14817ecc, storage init skipped) reaches the
     * gate at 0x1481826c and enters boot_init_for_dload
     * (fn ptr 0x14816b94, tail-branches to XBLRamDump
     * 0x8063e000, never returns) unless shared-info
     * +0x1c == 1, logging "boot_dload_check : s2 (warm
     * reset) / s3 reset enabled" on the other path.
     * Cold boot bypasses the gate via the warm-magic
     * check at 0x146bf65c (0x1481a938) failing.  SBL1
     * shared-info init (0x14838078) memsets the struct
     * to 0xff only when its magic at +0 is absent, so
     * +0x1c is retained SRAM state whose setter is
     * outside SBL1 (PBL/TZ; exact setter unverified) --
     * observed 0xffffffff on both boots, hence dload
     * on the sec-data warm reset.  A guest-requested
     * warm reset is the s2/s3 case, so record the flag
     * at the reset trigger; cold boot is unchanged.
     * The DAL/PON byte path after the gate (PMIC
     * 0x88d bit0 via 0x148277d0) then records
     * shared+0x24 and returns normally either way.
     */
    {
        uint32_t s2_s3 = 1;

        physical_memory_write(0x146bf01cULL, &s2_s3,
                              sizeof(s2_s3));
    }
    sm8250_warm_reset = true;
}

static void sm8250_ack_apply_presets(Sm8250AckState *s)
{
    s->prng_state = 0x9e3779b9;
    if (s->regs && s->is_spmi_arbiter) {
        /*
         * PMIC arbiter version at cnfg+0: SM8250 is a v5
         * arbiter (APID map at +0x900, RW channels at
         * APID*0x10000, observer reads at APID*0x80 --
         * the layout SBL1 already uses).  Reading 0 made
         * the stock kernel log "PMIC arbiter version v1
         * (0x0)" and take the v1 path (single channel at
         * cnfg+0x800, sid in cmd word), so every kernel
         * SPMI transaction timed out status 0x0
         * (probe203: rtc/power-on/gpio/pwm probes -110,
         * irqchip transaction 34 failing).  Minimal v5
         * value the kernel decode accepts
         * (VERSION_V5_MIN); exact silicon minor bits
         * unverified.  Guest writes replace it.
         */
        s->regs[0] = 0x50000000U;
    }
    if (s->regs && s->name && !strcmp(s->name, "sm8250-ufs-ice")) {
        /*
         * ICE version at +0x08 (crypto-qti-ice-regs.h
         * ICE_REGS_VERSION, major<<24 | minor<<16 | step):
         * crypto_qti_init_crypto -> ice_check_version rejects
         * major < 3 (ICE_CORE_CURRENT_MAJOR_VERSION) with
         * -ENODEV, failing ufshcd probe.  Preset 3.1.0; exact
         * silicon minor/step unverified (fuse-setting check
         * at +0x10 reads 0 = not blown, correct either way).
         * Guest writes replace it.
         */
        s->regs[0x08 / 4] = (3U << 24) | (1U << 16);
    }
    if (s->regs && s->name && !strcmp(s->name, "sm8250-pimem")) {
        /*
         * Pimem protected-range end, PBL-configured on
         * hardware (PBL is stubbed here): TZ pimem init
         * (0x1c061894, DALCFG "pimem" struct {base
         * 0x610000, IRQs 0xfb/0xfa}) maps two ranges
         * identity in 0x1c062360 -- range A start from
         * +0x28/+0x2c, end from +0x30/+0x34, size
         * (end + 1 - start) >> 10 KiB; range B start
         * +0x38/+0x48, size +0x58 & 0x7f00000.  XBL_SEC
         * pimem init (0x146a0b1c) programs A start
         * 0x80e00000, B start 0x82000000 and B size
         * 0x400000, but never A end; TZ's own region
         * table carries A as {0x80e00000, 0x1200000} and
         * B as {0x82000000, 0x400000}, so A end-exclusive
         * is 0x82000000.  Reading 0 made the map size
         * wrap and TZ dead-looped with error 0x700225.
         * Preset only; guest writes replace it.
         */
        s->regs[0x34 / 4] = 0x82000000U;
    }
    if (s->regs && s->name && !strcmp(s->name, "sm8250-apcs") &&
        sm8250_warm_reset_pending()) {
        /*
         * APCS reset-status at 0x0c2f0000: TZ EL3 entry
         * (tz.mbn 0x14680020) calls 0x146849a8, which
         * takes the resume-init path 0x146846c0 only
         * when ([+0x00] >> 4) & 7, [+0x20] & 0x67 and
         * [+0x24] & 0xf == 6 all hold; resume init sets
         * TCSR scratch 0x01fd3000 bit4 (0x14684a08, when
         * scratch reads zero), and TZ gate 0x1c0d2754
         * then skips sec-data provisioning.  With these
         * reading zero (catch-all) every boot took the
         * fresh-init path, sec-data re-provisioned and
         * requested reset forever (stage 35 loop).
         * Presetting them at cold boot instead faults:
         * resume init calls retained fn pointers at
         * 0x1468d120/128 that only fresh init registers
         * (verified stage 36, EL3 exception loop
         * 0x14684810).  So preset only after a guest
         * warm reset, with retained SRAM restored (see
         * sm8250_restore_retained).  SBL1 writes 0xf to
         * +0x20 itself (0x14817130), satisfying the
         * middle term.  +0x04 bit1 is the DDR-retained
         * (ALT_ARES) term SBL1's warm DDR path keys on:
         * with scratch bits 0x30 set, 0x1483082c skips
         * the DCB-context allocation at 0xb000000 only
         * when [+0x04] bit1 is set and 0x0c2a0458 bit0
         * is clear, and 0x1482f220 then takes the
         * retained-DDR path (0x1482f50c, cafebabe
         * cookie) instead of re-reading the DCB file
         * into the never-allocated buffer -- reading
         * zero here made the second boot assert in the
         * partition read (0x1482ffd8, error 0xb, null
         * buffer; partition table itself initialises
         * fine, stage 37).  Minimal values the stock
         * decode accepts; exact silicon reset values
         * unverified.  Guest writes replace them.
         */
        /*
         * Correction (stage 40): do NOT preset the
         * resume-decode terms +0x00/+0x24.  Resume init
         * 0x14684888 calls retained fn pointer
         * [0x14684998] (from 0x1468d128, registered only
         * by fresh init 0x14680584); XBL_SEC/SBL1 reload
         * tz.mbn on the warm boot, so it reads 0 and EL3
         * exception-loops at 0x14684810 (ELR/FAR 0,
         * ESR 0x02000000, context at 0x1468e280).
         * The sec-data warm reset takes fresh TZ init;
         * sec-data is skipped via scratch bit4 at the
         * gate, not via resume init.  Only +0x04 bit1
         * (DDR-retained term) is preset.
         */
        s->regs[0x04 / 4] = 0x2U;
    }
}

static void sm8250_ack_reset(DeviceState *dev)
{
    Sm8250AckState *s = SM8250_ACK(dev);

    /*
     * Warm SoC reset (TZ sec-data completion writes the
     * reset trigger at 0x0c264000 and expects a fresh
     * boot): MMIO blocks return to reset state, so clear
     * the register files and reapply presets.  Without
     * this the second boot inherits first-boot clock/
     * SPMI/UFS-adjacent state and SBL1 exception-loops.
     * QFPROM fuse state is the exception: fuses are
     * permanent, and TZ sec-data provisioning blows
     * rollback fuses (1c0f6e80 sets its reset-required
     * flag only when the fuse write at 1c064894 returns
     * success) before requesting this reset.  Clearing
     * the fuse regs here made every boot re-provision
     * and reset again.  TCSR scratch 0x01fd3000 is
     * retained across warm reset like QFPROM: bit4 is
     * the warm-resume flag SBL1 0x14817ecc consumes
     * (clears bits 0x30, skips storage init) and TZ
     * EL3 resume init re-sets (0x14684a08) so the
     * sec-data gate 0x1c0d2754 skips provisioning.
     * It must read zero at SBL1 time on a cold boot,
     * so only the guest warm reset sets it (preset
     * below); exact setter on hardware unverified.
     */
    if (s->regs && strcmp(s->name, "sm8250-qfprom") &&
        strcmp(s->name, "sm8250-tcsr-scratch")) {
        memset(s->regs, 0, (size_t)s->size);
    }
    if (s->regs && !strcmp(s->name, "sm8250-ddrss") &&
        sm8250_warm_reset_pending()) {
        /*
         * DSF shared struct at 0x09060000 (window +0x10000)
         * is retained SRAM: warm DDR init takes the SDI
         * recover path (0x1482f50c) without re-reading the
         * DCB, then the DDR remapper (0x1482fcd0) derives
         * channel sizes/type from this struct via
         * 0x148b84f0/0x148b85c0.  Clearing it made the
         * remapper fail ("Can't find a matching entry in
         * the DDR remapper table", total/type zero vs cold
         * 0x800/3) and SBL1 reset again at APDP load
         * (stage 37).  Control half (+0..0xffff) still
         * resets.  Snapshot is the regfile itself: the
         * memset above already ran, so restore from the
         * snapshot taken at the reset trigger.
         */
        memcpy(&s->regs[0x10000 / 4], sm8250_retained_dsf,
               sizeof(sm8250_retained_dsf));
    }
    if (s->regs && !strcmp(s->name, "sm8250-tcsr-scratch") &&
        sm8250_warm_reset_pending()) {
        /*
         * Scratch bits 0x30 must read clear at SBL1 time
         * on the sec-data warm reset (stage 39,
         * correcting stages 36-38): presetting bit5 made
         * SBL1 take the s2/s3 DDR-self-refresh path --
         * sbl1_ddr_init skipped the cold-only clock
         * table setup (0x1482f794, via 0x14839718) that
         * sets the table pointer at 0x148b86a0 from the
         * DSF struct, BSS having been cleared by SBL1
         * startup (0x14816868), so boot_clock_init_rpm
         * data-aborted (ELR 0x1482e360, ESR 0x96000007)
         * into boot_error_handler error 4 line 877.
         * The sec-data reset is not an s2 resume: SBL1
         * re-runs its cold sequence, and TZ resume init
         * (0x146846c0) sets bit4 itself at TZ entry so
         * the sec-data gate skips provisioning.  XBL_SEC
         * 0x1469eba0 conversion to bit5 happens on the
         * guest's own schedule, not as a preset.
         */
        s->regs[0] &= ~0x30U;
        sm8250_scratch_bit4_pending = true;
    }
    if (s->sparse) {
        /*
         * Only on a guest-requested warm reset, not the
         * initial device reset (which runs more than
         * once): bit4 already set at cold boot makes
         * SBL1 take its warm DDR path and hang.
         */
        g_hash_table_remove_all(s->sparse);
    }
    if (s->is_spmi_arbiter) {
        memset(sm8250_spmi_map, 0, sizeof(sm8250_spmi_map));
        /*
         * PMIC model state back to presets: first-boot
         * SPMI writes (PBS/ADC/regulator config) otherwise
         * make the second boot fail DAL_AdcDeviceAttach
         * and hard-reset with DDR not initialized.  The
         * real PMIC keeps some state across a SoC warm
         * reset, but our presets are placeholders for its
         * register map, not verified retention values.
         */
        sm8250_pmic_init_done = false;
        sm8250_pmic_init();
        /*
         * The devcfg/ADC/ICB nullification stubs patch
         * SBL1 code in RAM; the PBL stub reloads XBL on
         * warm reset, restoring the original code, so
         * they must be installed again on the next boot
         * (without this pm_driver_init returns 0x40 from
         * the un-stubbed ADC attach and hard-resets).
         */
        sm8250_devcfg_counts_installed = false;
        memset(sm8250_pbs_ptr, 0, sizeof(sm8250_pbs_ptr));
    }
    if (s->ce_input) {
        g_byte_array_set_size(s->ce_input, 0);
    }
    memset(s->ce_state, 0, sizeof(s->ce_state));
    s->ce_config = 0;
    s->ce_total = 0;
    sm8250_ack_apply_presets(s);
}

static void sm8250_ack_realize(DeviceState *dev, Error **errp)
{
    Sm8250AckState *s = SM8250_ACK(dev);

    s->is_catchall = s->name && !strcmp(s->name, "sm8250-mmio-ack");
    if (s->trace_first) {
        unsigned words = (s->size / 4 + 63) / 64;

        s->trace_rd = g_new0(uint64_t, words);
        s->trace_wr = g_new0(uint64_t, words);
    }
    /* Catch-all windows get a sparse register file instead. */
    s->regs = s->size <= 0x1000000 ? g_new0(uint32_t, s->size / 4) : NULL;
    if (!s->regs) {
        s->sparse = g_hash_table_new(g_direct_hash, g_direct_equal);
    }
    sm8250_ack_apply_presets(s);
    memory_region_init_io(&s->iomem, OBJECT(dev), &sm8250_ack_ops, s,
                          s->name, s->size);
    sysbus_init_mmio(SYS_BUS_DEVICE(dev), &s->iomem);
    sysbus_init_irq(SYS_BUS_DEVICE(dev), &s->irq[0]);
    sysbus_init_irq(SYS_BUS_DEVICE(dev), &s->irq[1]);
    sysbus_init_irq(SYS_BUS_DEVICE(dev), &s->irq[2]);
    if (s->is_spmi_apid) {
        qdev_init_gpio_in_named(dev, sm8250_max77705_int_n,
                                "max77705-int-n", 1);
    }
}

/*
 * ACK vmstate (stage 63).  Samsung kernel source is the spec
 * for why this state must survive a kernel-entry snapshot:
 * drivers/spmi/spmi-pmic-arb.c pmic_arb_read_apid_map_v5()
 * reads the APID->PPID map at core+0x900 and ownership at
 * cnfg+0x700 (kona.dtsi spmi@c440000: core 0xc440000,
 * cnfg 0xc40a000) once at probe; SBL1/TZ programmed that map
 * long before kernel entry, so a resume that resets ack
 * models to presets gives the kernel an empty map and every
 * SPMI transaction fails -ENODEV in
 * pmic_arb_ppid_to_apid_v5().  Same for GDSCR SW_COLLAPSE
 * state (drivers/clk/qcom/gdsc-regulator.c polls PWR_ON
 * BIT(31) after clearing SW_COLLAPSE BIT(0); ufs_phy_gdsc
 * reg 0x177004 in kona.dtsi) and the PMIC register file.
 * Serialize regs/sparse verbatim; the arbiter instance also
 * carries the global SPMI map + PMIC/PBS state.
 */
static int sm8250_ack_vm_custom_put(QEMUFile *f, void *pv, size_t size,
                                    const VMStateField *field,
                                    JSONWriter *vmdesc)
{
    Sm8250AckState *s = (Sm8250AckState *)((char *)pv - field->offset);
    GHashTableIter iter;
    gpointer key, val;
    uint32_t n = s->sparse ? g_hash_table_size(s->sparse) : 0;

    qemu_put_be32(f, n);
    if (s->sparse) {
        g_hash_table_iter_init(&iter, s->sparse);
        while (g_hash_table_iter_next(&iter, &key, &val)) {
            qemu_put_be32(f, GPOINTER_TO_UINT(key));
            qemu_put_be32(f, GPOINTER_TO_UINT(val));
        }
    }
    qemu_put_be32(f, s->is_spmi_arbiter ? 1 : 0);
    if (s->is_spmi_arbiter) {
        qemu_put_buffer(f, (const uint8_t *)sm8250_spmi_map,
                        sizeof(sm8250_spmi_map));
        qemu_put_buffer(f, (const uint8_t *)sm8250_pmic_regs,
                        sizeof(sm8250_pmic_regs));
        qemu_put_buffer(f, (const uint8_t *)sm8250_pbs_ram,
                        sizeof(sm8250_pbs_ram));
        qemu_put_buffer(f, (const uint8_t *)sm8250_pbs_ptr,
                        sizeof(sm8250_pbs_ptr));
        qemu_put_be32(f, sm8250_pmic_init_done ? 1 : 0);
    }
    return 0;
}

static int sm8250_ack_vm_custom_get(QEMUFile *f, void *pv, size_t size,
                                    const VMStateField *field)
{
    Sm8250AckState *s = (Sm8250AckState *)((char *)pv - field->offset);
    uint32_t n = qemu_get_be32(f);
    uint32_t i;

    if (s->sparse) {
        g_hash_table_remove_all(s->sparse);
    }
    for (i = 0; i < n; i++) {
        uint32_t k = qemu_get_be32(f);
        uint32_t v = qemu_get_be32(f);

        if (!s->sparse) {
            return -EINVAL;
        }
        g_hash_table_insert(s->sparse, GUINT_TO_POINTER(k),
                            GUINT_TO_POINTER(v));
    }
    if (qemu_get_be32(f)) {
        if (!s->is_spmi_arbiter) {
            return -EINVAL;
        }
        qemu_get_buffer(f, (uint8_t *)sm8250_spmi_map,
                        sizeof(sm8250_spmi_map));
        qemu_get_buffer(f, (uint8_t *)sm8250_pmic_regs,
                        sizeof(sm8250_pmic_regs));
        qemu_get_buffer(f, (uint8_t *)sm8250_pbs_ram,
                        sizeof(sm8250_pbs_ram));
        qemu_get_buffer(f, (uint8_t *)sm8250_pbs_ptr,
                        sizeof(sm8250_pbs_ptr));
        sm8250_pmic_init_done = qemu_get_be32(f) != 0;
        if (quirks_enabled("pm8150l-gpio-identity")) {
            /* Resume-only: identity over restored regs. */
            sm8250_pm8150l_gpio_identity();
        }
        if (quirks_enabled("spmi-arbiter-irq")) {
            /* Snapshot predates quirk: QPNPINT regs reset. */
            unsigned sl, pe;

            for (sl = 0; sl < 16; sl++) {
                for (pe = 0; pe < 256; pe++) {
                    sm8250_pmic_regs[sl][pe][0x10] = 0;
                    sm8250_pmic_regs[sl][pe][0x14] = 0;
                    sm8250_pmic_regs[sl][pe][0x15] = 0;
                    sm8250_pmic_regs[sl][pe][0x16] = 0;
                    sm8250_pmic_regs[sl][pe][0x18] = 0;
                }
            }
            memset(sm8250_spmi_acc_enable, 0,
                   sizeof(sm8250_spmi_acc_enable));
            memset(sm8250_spmi_irq_status, 0,
                   sizeof(sm8250_spmi_irq_status));
        }
    }
    return 0;
}

static const VMStateInfo vmstate_info_sm8250_ack_custom = {
    .name = "sm8250-ack-custom",
    .get = sm8250_ack_vm_custom_get,
    .put = sm8250_ack_vm_custom_put,
};

static int sm8250_ack_pre_save(void *opaque)
{
    Sm8250AckState *s = opaque;

    s->vm_nregs = s->regs ? s->size / 4 : 0;
    return 0;
}

static int sm8250_ack_post_load(void *opaque, int version_id)
{
    Sm8250AckState *s = opaque;

    if (s->vm_nregs != (s->regs ? s->size / 4 : 0)) {
        return -EINVAL;
    }
    return 0;
}

static const VMStateDescription vmstate_sm8250_ack = {
    .name = TYPE_SM8250_ACK,
    .version_id = 1,
    .minimum_version_id = 1,
    .pre_save = sm8250_ack_pre_save,
    .post_load = sm8250_ack_post_load,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32(size, Sm8250AckState),
        VMSTATE_UINT32(prng_state, Sm8250AckState),
        VMSTATE_UINT32_ARRAY(rpmh_addr, Sm8250AckState, 1024),
        VMSTATE_UINT32_ARRAY(rpmh_data, Sm8250AckState, 1024),
        VMSTATE_UINT32_ARRAY(ce_state, Sm8250AckState, 8),
        VMSTATE_UINT32(ce_config, Sm8250AckState),
        VMSTATE_UINT32(vm_nregs, Sm8250AckState),
        VMSTATE_VARRAY_UINT32(regs, Sm8250AckState, vm_nregs, 1,
                              vmstate_info_uint32, uint32_t),
        {
            .name = "custom",
            .version_id = 1,
            .field_exists = NULL,
            .size = sizeof(uint32_t),
            .info = &vmstate_info_sm8250_ack_custom,
            .flags = VMS_SINGLE,
            .offset = offsetof(Sm8250AckState, vm_custom),
        },
        VMSTATE_END_OF_LIST()
    }
};

static const Property sm8250_ack_properties[] = {
    DEFINE_PROP_UINT32("size", Sm8250AckState, size, 0x1000),
    DEFINE_PROP_UINT32("ones", Sm8250AckState, ones, 0),
    DEFINE_PROP_BOOL("prng", Sm8250AckState, is_prng, false),
    DEFINE_PROP_BOOL("smmu-idr", Sm8250AckState, smmu_idr, false),
    DEFINE_PROP_BOOL("xpu", Sm8250AckState, is_xpu, false),
    DEFINE_PROP_BOOL("tlmm-xpu", Sm8250AckState, tlmm_xpu, false),
    DEFINE_PROP_UINT32("xpu-regions", Sm8250AckState,
                       xpu_regions, 0),
    DEFINE_PROP_UINT32("xpu-type", Sm8250AckState, xpu_type, 0),
    DEFINE_PROP_UINT32("xpu-mode", Sm8250AckState, xpu_mode, 0),
    DEFINE_PROP_BOOL("tz-smmu", Sm8250AckState, tz_smmu, false),
    DEFINE_PROP_BOOL("hyp-smmu", Sm8250AckState, hyp_smmu, false),
    DEFINE_PROP_UINT32("numsmrg", Sm8250AckState, numsmrg, 0),
    DEFINE_PROP_UINT32("numpagendxb", Sm8250AckState, numpagendxb, 0),
    DEFINE_PROP_UINT32("numcb", Sm8250AckState, numcb, 96),
    DEFINE_PROP_BOOL("timer", Sm8250AckState, is_timer, false),
    DEFINE_PROP_BOOL("self-clear-bit0", Sm8250AckState,
                     self_clear_bit0, false),
    DEFINE_PROP_BOOL("rpmh", Sm8250AckState, is_rpmh, false),
    DEFINE_PROP_BOOL("gcc", Sm8250AckState, is_gcc, false),
    DEFINE_PROP_BOOL("trace-first", Sm8250AckState,
                     trace_first, false),
    DEFINE_PROP_BOOL("trace-pc", Sm8250AckState,
                     trace_pc, false),
    DEFINE_PROP_BOOL("corr-mirror", Sm8250AckState,
                     corr_mirror, false),
    DEFINE_PROP_BOOL("spmi-ee", Sm8250AckState, is_spmi_ee, false),
    DEFINE_PROP_BOOL("spmi-apid", Sm8250AckState, is_spmi_apid, false),
    DEFINE_PROP_BOOL("spmi-arbiter", Sm8250AckState,
                     is_spmi_arbiter, false),
    DEFINE_PROP_STRING("ack-name", Sm8250AckState, name),
    DEFINE_PROP_UINT64("ack-base", Sm8250AckState, ack_base, 0),
};

static void sm8250_ack_class_init(ObjectClass *oc, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(oc);

    dc->realize = sm8250_ack_realize;
    dc->vmsd = &vmstate_sm8250_ack;
    device_class_set_legacy_reset(dc, sm8250_ack_reset);
    dc->desc = "SM8250 ACK register-file stub";
    dc->user_creatable = false;
    device_class_set_props(dc, sm8250_ack_properties);
}

static const TypeInfo sm8250_ack_info = {
    .name = TYPE_SM8250_ACK,
    .parent = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(Sm8250AckState),
    .class_init = sm8250_ack_class_init,
};

/*
 * DWC3 device-mode core (usb0, 0x0a600000, SPI 0x85), behind
 * the dwc3-gadget-core quirk.  Register semantics follow the
 * mainline dwc3 driver (drivers/usb/dwc3/core.h, gadget.c:
 * GSNPSID/GHWPARAMS identity, self-clearing soft resets,
 * GEVNT event ring, DEPCMD/DGCMD completion, DCTL RUN_STOP
 * with DSTS DCNRD/DEVCTRLHLT) and the Qualcomm wrapper layout
 * the stock dwc3-msm glue uses (QSCRATCH at +0xf8800).
 * Exact silicon identity values (revision, endpoint/resource
 * counts, FIFO depths) are unverified; they are the smallest
 * values satisfying the driver's probe/bind paths, including
 * the stock conn_gadget ep5in/ep3out allocation.
 *
 * No host peer is modelled under dwc3-gadget-core alone:
 * pullup succeeds, transfers stay active, and no
 * connect/reset/setup events are generated.  That is the
 * truthful no-cable state.  The dwc3-virtual-host quirk
 * (below) adds the virtual cable/host peer.  Host (xHCI)
 * mode registers are a plain regfile.
 */
#define TYPE_SM8250_DWC3 "sm8250-dwc3"
OBJECT_DECLARE_SIMPLE_TYPE(Sm8250Dwc3State, SM8250_DWC3)

#define DWC3_REG_SIZE      0x10000 /* xHCI + globals + device */
#define DWC3_QSCRATCH_BASE 0xf8800
#define DWC3_QSCRATCH_SIZE 0x800
#define DWC3_NUM_EPS       32

/*
 * Virtual-host bridge (dwc3-virtual-host quirk, implies the
 * gadget core): a packet-level USB host peer on a chardev
 * (e.g. -chardev socket,id=usb0,path=...,server=on,wait=off
 * -global sm8250-dwc3.chardev=usb0), so a bridge daemon can
 * enumerate the guest gadget and carry bulk traffic for
 * adb/mtp/Odin.  Protocol: contrib/r8q/USB-SENSORS-KEYS.md.
 * Without the quirk, or with no peer attached, behaviour is
 * exactly the no-cable core above.  Labelled simplifications
 * (not silicon): one host packet completes the TRB(s) it
 * touches, OUT data arriving before a TRB is queued is held
 * (NAK-retry equivalent, bounded per endpoint), IN polls
 * with no TRB queued reply NAK for the bridge to retry, and
 * the negotiated speed is the bridge's choice (HS default),
 * not a PHY measurement.
 */
#define DWC3_VH_PEND_SIZE 16384
#define DWC3_VH_MAX_PAYLOAD 65536

typedef struct Sm8250Dwc3VhEp {
    uint64_t trb_addr; /* current TRB in guest DMA */
    uint32_t trb_off; /* bytes consumed in current TRB */
    /* Sum of CHN TRB sizes retired in the current OUT chain
     * (not migrated: a snapshot mid-chain loses it and the
     * alignment-extra check below simply misses once). */
    uint32_t chain_bytes;
    uint32_t pend_len; /* held OUT bytes, no TRB yet */
    /* DEPCFG maxpacket, 0 = uncaptured (not migrated, as
     * chain_bytes: a snapshot loses it and the speed-bulk
     * fallback below applies until the guest re-DEPCFGs). */
    uint16_t maxpacket;
    uint8_t active;
    uint8_t stalled;
    /* Held-token/boundary mark: 1 = SETUP (ep0), 2 = status
     * stage (ep0/ep1) or bulk ZLP (ep >= 2, pend_len 0),
     * 3 = bulk ZLP behind held bytes (ep >= 2), 4 = held
     * bulk bytes ending in a short packet (ep >= 2), 5 =
     * held ep0 remainder beyond a completed CONTROL_DATA
     * TRB (excess past the guest request, not data awaiting
     * its TRB). */
    uint8_t pend_setup;
    uint8_t pend[DWC3_VH_PEND_SIZE];
} Sm8250Dwc3VhEp;

struct Sm8250Dwc3State {
    SysBusDevice parent_obj;
    MemoryRegion iomem;
    qemu_irq irq;
    CharFrontend chr;
    uint32_t regs[DWC3_REG_SIZE / 4];
    uint32_t qscratch[DWC3_QSCRATCH_SIZE / 4];
    uint32_t ep_par[DWC3_NUM_EPS * 3];
    uint32_t ep_cmd[DWC3_NUM_EPS];
    uint32_t ep_active;
    uint32_t gevnt_count;
    uint32_t gevnt_pos;
    /* Virtual-host state; vmstate subsection, quirk only. */
    bool vh_enabled;
    bool vh_connected;
    qemu_irq cable_attach; /* to MAX77705 VBUS/CC model */
    bool vh_pullup_known; /* peer told current RUN_STOP state */
    bool vh_pullup_sent;
    /* First-touch write trace (virtual-host only, not migrated):
     * guest pullup is_on=1 with no DCTL write means the msm
     * glue defers or writes elsewhere; name every offset once. */
    uint8_t vh_wr_seen[DWC3_REG_SIZE / 32];
    uint8_t vh_qs_seen[DWC3_QSCRATCH_SIZE / 32];
    uint8_t vh_attached;
    uint8_t vh_announced; /* mask of device events sent */
    uint8_t vh_speed; /* DSTS CONNECTSPD code */
    /* Live cable state saved across snapshot load (not
     * migrated): a peer that ATTACHes before the load
     * completes must not be clobbered by the snapshot's
     * vh_attached (run226: attach, post_load, attached=0,
     * SETUP not-attached forever). */
    uint8_t vh_live_attached;
    uint8_t vh_live_speed;
    Sm8250Dwc3VhEp vh_ep[DWC3_NUM_EPS];
    uint8_t vh_rx[16 + DWC3_VH_MAX_PAYLOAD];
    uint32_t vh_rx_len;
};

enum {
    DWC3_GCTL        = 0xc110,
    DWC3_GSTS        = 0xc118,
    DWC3_GSNPSID     = 0xc120,
    DWC3_GHWPARAMS0  = 0xc140,
    DWC3_GHWPARAMS1  = 0xc144,
    DWC3_GHWPARAMS3  = 0xc14c,
    DWC3_GHWPARAMS7  = 0xc15c,
    DWC3_GUSB2PHYCFG = 0xc200,
    DWC3_GUSB3PIPECTL = 0xc2c0,
    DWC3_GTXFIFOSIZ  = 0xc300,
    DWC3_GRXFIFOSIZ  = 0xc380,
    DWC3_GEVNTADRLO  = 0xc400,
    DWC3_GEVNTADRHI  = 0xc404,
    DWC3_GEVNTSIZ    = 0xc408,
    DWC3_GEVNTCOUNT  = 0xc40c,
    DWC3_DCFG        = 0xc700,
    DWC3_DCTL        = 0xc704,
    DWC3_DEVTEN      = 0xc708,
    DWC3_DSTS        = 0xc70c,
    DWC3_DGCMDPAR    = 0xc710,
    DWC3_DGCMD       = 0xc714,
    DWC3_DALEPENA    = 0xc720,
    DWC3_DEP_BASE    = 0xc800,
};

#define DWC3_GCTL_CORESOFTRESET BIT(11)
#define DWC3_GCTL_PRTCAP_MASK   (3U << 12)
#define DWC3_PHYSOFTRST         BIT(31)
#define DWC3_GEVNTSIZ_INTMASK   BIT(31)
#define DWC3_DCTL_RUN_STOP      BIT(31)
#define DWC3_DCTL_CSFTRST       BIT(30)
#define DWC3_DEVTEN_CMDCMPLTEN  BIT(10)
#define DWC3_DSTS_DCNRD         BIT(29)
#define DWC3_DSTS_DEVCTRLHLT    BIT(22)
#define DWC3_DSTS_RXFIFOEMPTY   BIT(17)
#define DWC3_DSTS_SS_DIS        (4U << 18)
#define DWC3_CMDIOC             BIT(8)
#define DWC3_DEPCMD_STARTTRANSFER 6
#define DWC3_DEPCMD_ENDTRANSFER   8
#define DWC3_DEPCMD_DEPSTARTCFG   9
#define DWC3_DEPCMD_SETTRANSFRESOURCE 2
#define DWC3_DEPCMD_GETEPSTATE    3
#define DWC3_QSCRATCH_PWR_EVNT_STAT 0x58
/* Device events (DEVTEN bit == event type), mainline core.h. */
#define DWC3_DEVT_DISCONNECT 0
#define DWC3_DEVT_USBRESET   1
#define DWC3_DEVT_CONNDONE   2
/* Endpoint events. */
#define DWC3_DEPEVT_XFERCOMPLETE 1
#define DWC3_DEPEVT_XFERNOTREADY 3
/* core.h DEPEVT_STATUS_*: within XferComplete, SHORT/IOC/LST;
 * within XferNotReady on control eps, the phase in bits [1:0]. */
#define DWC3_DEPEVT_STATUS_SHORT BIT(1)
#define DWC3_DEPEVT_STATUS_IOC   BIT(2)
#define DWC3_DEPEVT_STATUS_LST   BIT(3)
#define DWC3_DEPEVT_STATUS_CONTROL_SETUP 0
#define DWC3_DEPEVT_STATUS_CONTROL_DATA 1
#define DWC3_DEPEVT_STATUS_CONTROL_STATUS 2
/* TRB size word: length [23:0], trbsts [31:28] (core.h
 * struct dwc3_trb); SETUP_PENDING marks a TRB the core
 * ignored because a SETUP packet superseded it. */
#define DWC3_TRBSTS_SETUP_PENDING (2U << 28)
#define DWC3_TRBCTL_CONTROL_SETUP 2
#define DWC3_TRBCTL_CONTROL_STATUS2 3
#define DWC3_TRBCTL_CONTROL_STATUS3 4
#define DWC3_TRBCTL_CONTROL_DATA 5
/* TRB ctrl bits/types (mainline core.h). */
#define DWC3_TRB_HWO  BIT(0)
#define DWC3_TRB_LST  BIT(1)
#define DWC3_TRB_CHN  BIT(2)
#define DWC3_TRB_CSP  BIT(3) /* continue on short packet */
/* core.h DWC3_TRB_CTRL_*: TRBCTL is bits [9:4], so ISP/IOC
 * sit above it.  The model previously read them one bit low
 * (9/10): a bulk IOC-only TRB (BIT(11)) never evented, and
 * EP0/short_not_ok ISP (BIT(10)) evented as IOC with no
 * SHORT status. */
#define DWC3_TRB_ISP  BIT(10) /* interrupt on short packet */
#define DWC3_TRB_IOC  BIT(11) /* interrupt on complete */
#define DWC3_TRB_TYPE(ctrl) (((ctrl) >> 4) & 0xf)
#define DWC3_TRB_LINK 8
#define DWC3_DSTS_CONNECTSPD_MASK 0x7
#define DWC3_DSTS_SPEED_HS 1


/*
 * DWC3 DMA addresses are IOVAs, not PAs (run227: GEVNTADR
 * 0xeffff000, guest evt buf dma 0xefffe000; DRAM starts at
 * 0x80000000, so physical writes there were lost and the
 * guest never saw USBRESET/CONNDONE, never queued EP0).
 * Translate through the apps SMMU context banks the guest
 * programmed; DRAM-range addresses stay identity for
 * snapshots/qtests that program PAs directly.  Chunked at
 * page boundaries; unmapped chunks are dropped truthfully
 * (read as zero) rather than written to MMIO.
 */
static bool sm8250_dwc3_dma_translate(uint64_t va, hwaddr *pa)
{
    /*
     * Stream-specific CB first: sm8250.dtsi usb_1_dwc3
     * iommus = <&apps_smmu 0x0 0x0>.  Run231 evidence:
     * GEVNTADR 0xeffff000 sits inside the DRAM range, so
     * the old identity shortcut wrote USBRESET/CONNDONE
     * to PA 0xeffff000 while the guest buffer lives at
     * the SMMU-mapped PA; guest acked GEVNTCOUNT=12 but
     * read no valid event and never queued EP0.  SMMU
     * translation is authoritative whenever it maps;
     * identity is only the no-CB fallback for qtests
     * programming PAs directly.
     */
    static const uint32_t sids[] = { 0x0 };

    if (sm8250_apps_smmu_translate_sids(va, pa, sids,
                                        ARRAY_SIZE(sids)) &&
        *pa >= 0x80000000ULL && *pa < 0x280000000ULL) {
        return true;
    }
    if (va >= 0x80000000ULL && va < 0x280000000ULL) {
        *pa = va;
        return true;
    }
    return false;
}

static void sm8250_dwc3_dma_rw(uint64_t va, void *buf,
                               uint32_t len, bool write)
{
    uint8_t *p = buf;

    while (len) {
        hwaddr pa;
        uint32_t chunk = MIN(len, 0x1000 - (va & 0xfff));

        if (sm8250_dwc3_dma_translate(va, &pa)) {
            static int dbg;

            if (dbg < 40) {
                dbg++;
                error_report("sm8250-dwc3: dma %s iova=0x%" PRIx64
                             " pa=0x%" HWADDR_PRIx,
                             write ? "wr" : "rd", va, pa);
            }
            if (write) {
                physical_memory_write(pa, p, chunk);
            } else {
                physical_memory_read(pa, p, chunk);
            }
        } else if (!write) {
            memset(p, 0, chunk);
        } else {
            error_report("sm8250-dwc3: DMA write unmapped "
                         "iova=0x%" PRIx64, va);
        }
        va += chunk;
        p += chunk;
        len -= chunk;
    }
}

static void sm8250_dwc3_update_irq(Sm8250Dwc3State *s)
{
    bool level = s->gevnt_count &&
        !(s->regs[DWC3_GEVNTSIZ / 4] & DWC3_GEVNTSIZ_INTMASK);
    static int dbg;

    if (dbg < 40) {
        dbg++;
        error_report("sm8250-dwc3: irq level=%d count=%u siz=0x%x",
                     level, s->gevnt_count,
                     s->regs[DWC3_GEVNTSIZ / 4]);
    }
    qemu_set_irq(s->irq, level);
}

static void sm8250_dwc3_push_event(Sm8250Dwc3State *s, uint32_t event)
{
    uint64_t addr = s->regs[DWC3_GEVNTADRLO / 4] |
        ((uint64_t)s->regs[DWC3_GEVNTADRHI / 4] << 32);
    uint32_t size = s->regs[DWC3_GEVNTSIZ / 4] & 0xffff;
    uint32_t le = cpu_to_le32(event);

    if (!addr || size < 4 || s->gevnt_count + 4 > size) {
        return;
    }
    sm8250_dwc3_dma_rw(addr + s->gevnt_pos, &le, 4, true);
    s->gevnt_pos = (s->gevnt_pos + 4) % size;
    s->gevnt_count += 4;
    sm8250_dwc3_update_irq(s);
}

/* Virtual-host bridge protocol (see USB-SENSORS-KEYS.md). */
enum {
    VH_OP_ATTACH = 1, /* flags = DSTS speed code */
    VH_OP_DETACH = 2,
    VH_OP_RESET = 3,
    VH_OP_SETUP = 4, /* payload: 8-byte setup packet */
    VH_OP_DATA_OUT = 5, /* ep = USB OUT address, payload data */
    VH_OP_DATA_IN_REQ = 6, /* ep = USB IN address, payload u32 wanted */
    VH_OP_REPLY = 0x81, /* flags = status, payload = IN data */
    VH_OP_EVENT = 0x82, /* flags = VH_EV_* */
};
enum {
    VH_OK = 0,
    VH_NAK = 1, /* no TRB queued; bridge retries */
    VH_STALL = 2,
    VH_NOT_ATTACHED = 3, /* no cable or guest pullup down */
    VH_OVERFLOW = 4,
    VH_BAD = 5,
    VH_QUEUED = 6, /* held until the guest queues a TRB */
};
enum { VH_EV_PULLUP_ON = 1, VH_EV_PULLUP_OFF = 2 };
#define VH_MAGIC 0x48563852U /* "R8VH" little-endian */
#define VH_VERSION 1
#define VH_HDR_SIZE 16

static bool sm8250_dwc3_vh_run_stop(Sm8250Dwc3State *s)
{
    return s->regs[DWC3_DCTL / 4] & DWC3_DCTL_RUN_STOP;
}

static void sm8250_dwc3_vh_send(Sm8250Dwc3State *s, uint8_t op,
                                uint8_t ep, uint8_t flags,
                                uint32_t seq, const uint8_t *payload,
                                uint32_t len)
{
    uint8_t hdr[VH_HDR_SIZE];
    uint32_t le;

    if (!s->vh_connected) {
        return;
    }
    le = cpu_to_le32(VH_MAGIC);
    memcpy(hdr, &le, 4);
    hdr[4] = VH_VERSION;
    hdr[5] = op;
    hdr[6] = ep;
    hdr[7] = flags;
    le = cpu_to_le32(len);
    memcpy(hdr + 8, &le, 4);
    le = cpu_to_le32(seq);
    memcpy(hdr + 12, &le, 4);
    qemu_chr_fe_write_all(&s->chr, hdr, VH_HDR_SIZE);
    if (len) {
        qemu_chr_fe_write_all(&s->chr, payload, len);
    }
}

/*
 * Pullup is state, not just an edge: a peer that connected
 * before snapshot load (RUN_STOP restored in post_load, no
 * DCTL write), or a guest rewriting RUN_STOP with the same
 * value, must still learn the state.  Send on any sync point
 * where actual != last-sent; never duplicate.
 */
static void sm8250_dwc3_vh_sync_pullup(Sm8250Dwc3State *s)
{
    bool run = sm8250_dwc3_vh_run_stop(s);

    if (!s->vh_enabled || !s->vh_connected ||
        (s->vh_pullup_known && s->vh_pullup_sent == run)) {
        return;
    }
    sm8250_dwc3_vh_send(s, VH_OP_EVENT, 0,
                        run ? VH_EV_PULLUP_ON : VH_EV_PULLUP_OFF,
                        0, NULL, 0);
    s->vh_pullup_known = true;
    s->vh_pullup_sent = run;
    error_report("sm8250-dwc3: pullup %s frame to peer",
                 run ? "on" : "off");
}

static void sm8250_dwc3_vh_push_dev_event(Sm8250Dwc3State *s,
                                          unsigned devt)
{
    if (s->regs[DWC3_DEVTEN / 4] & BIT(devt)) {
        error_report("sm8250-dwc3: dev event %u DEVTEN=0x%x",
                     devt, s->regs[DWC3_DEVTEN / 4]);
        sm8250_dwc3_push_event(s, 1U | (devt << 8));
    }
}

static void sm8250_dwc3_vh_push_ep_event(Sm8250Dwc3State *s,
                                         unsigned ep, unsigned ev,
                                         unsigned status)
{
    sm8250_dwc3_push_event(s, (ep << 1) | (ev << 6) |
                           (status << 12) | ((ep + 1) << 16));
}

/* XferComplete status carries the completed TRB's IOC/LST
 * (core.h DEPEVT_STATUS_IOC/LST; guest reclaim in
 * dwc3_gadget_ep_reclaim_completed_trb keys on them). */
static uint32_t sm8250_dwc3_vh_event_status(uint32_t ctrl)
{
    uint32_t status = 0;

    if (ctrl & DWC3_TRB_IOC) {
        status |= DWC3_DEPEVT_STATUS_IOC;
    }
    if (ctrl & DWC3_TRB_LST) {
        status |= DWC3_DEPEVT_STATUS_LST;
    }
    return status;
}

static void sm8250_dwc3_vh_clear_transfers(Sm8250Dwc3State *s)
{
    memset(s->vh_ep, 0, sizeof(s->vh_ep));
    s->ep_active = 0;
}

static void sm8250_dwc3_vh_maybe_announce(Sm8250Dwc3State *s)
{
    static const unsigned evts[2] = {
        DWC3_DEVT_USBRESET, DWC3_DEVT_CONNDONE
    };
    int i;

    if (!s->vh_enabled || !s->vh_attached ||
        !sm8250_dwc3_vh_run_stop(s)) {
        return;
    }
    for (i = 0; i < 2; i++) {
        if (!(s->vh_announced & BIT(evts[i])) &&
            (s->regs[DWC3_DEVTEN / 4] & BIT(evts[i]))) {
            error_report("sm8250-dwc3: announce dev event %u "
                         "DEVTEN=0x%x GEVNTADR=0x%x",
                         evts[i], s->regs[DWC3_DEVTEN / 4],
                         s->regs[DWC3_GEVNTADRLO / 4]);
            sm8250_dwc3_push_event(s, 1U | (evts[i] << 8));
            s->vh_announced |= BIT(evts[i]);
        }
    }
}

static void sm8250_dwc3_vh_detach(Sm8250Dwc3State *s)
{
    if (s->vh_attached && s->vh_announced &&
        sm8250_dwc3_vh_run_stop(s)) {
        sm8250_dwc3_vh_push_dev_event(s, DWC3_DEVT_DISCONNECT);
    }
    s->vh_attached = 0;
    s->vh_announced = 0;
    sm8250_dwc3_vh_clear_transfers(s);
    if (s->cable_attach) {
        qemu_set_irq(s->cable_attach, 0);
    }
}

typedef struct {
    uint64_t buf;
    uint32_t size;
    uint32_t ctrl;
} Sm8250Dwc3Trb;

static bool sm8250_dwc3_vh_trb_load(Sm8250Dwc3State *s,
                                    unsigned ep,
                                    Sm8250Dwc3Trb *trb)
{
    Sm8250Dwc3VhEp *e = &s->vh_ep[ep];
    int hops;

    for (hops = 0; hops < 8; hops++) {
        uint32_t raw[4];

        if (!e->active || !e->trb_addr) {
            return false;
        }
        sm8250_dwc3_dma_rw(e->trb_addr, raw, sizeof(raw), false);
        {
            static int dbg;

            if (dbg < 40) {
                dbg++;
                error_report("sm8250-dwc3: trb ep%u addr=0x%" PRIx64
                             " buf=0x%x%08x size=0x%x ctrl=0x%x",
                             ep, e->trb_addr, raw[1], raw[0],
                             raw[2], raw[3]);
            }
        }
        trb->buf = le32_to_cpu(raw[0]) |
                   ((uint64_t)le32_to_cpu(raw[1]) << 32);
        trb->size = le32_to_cpu(raw[2]) & 0xffffffU;
        trb->ctrl = le32_to_cpu(raw[3]);
        if (!(trb->ctrl & DWC3_TRB_HWO)) {
            e->active = 0;
            s->ep_active &= ~BIT(ep);
            return false;
        }
        if (DWC3_TRB_TYPE(trb->ctrl) != DWC3_TRB_LINK) {
            return true;
        }
        e->trb_addr = trb->buf;
        e->trb_off = 0;
    }
    return false;
}

/* Clear HWO, report remaining bytes, advance along the chain. */
static void sm8250_dwc3_vh_trb_complete(Sm8250Dwc3State *s,
                                        unsigned ep,
                                        const Sm8250Dwc3Trb *trb,
                                        uint32_t remaining)
{
    Sm8250Dwc3VhEp *e = &s->vh_ep[ep];
    uint32_t raw[2] = {
        cpu_to_le32(remaining),
        cpu_to_le32(trb->ctrl & ~DWC3_TRB_HWO),
    };

    sm8250_dwc3_dma_rw(e->trb_addr + 8, raw, sizeof(raw), true);
    if ((trb->ctrl & DWC3_TRB_CHN) || ep >= 2) {
        /*
         * Ring endpoints (bulk/interrupt, ep >= 2): a fully
         * consumed non-CHN TRB is one queued request, not the
         * end of the ring.  The guest queues the next request
         * in the following slot and issues UPDATETRANSFER
         * (no TRB address in PAR0/PAR1), expecting hardware
         * to walk on; deactivating here NAKed/held every
         * pipelined MTP/adb packet after the first request.
         * Advance and let trb_load stop at the first
         * HWO-clear slot (or follow the LINK TRB), keeping
         * trb_addr as the UPDATETRANSFER resume point.
         * EP0 keeps deactivate-on-complete: its TRB is a
         * single reused slot, not a ring, and the guest
         * START_TRANSFERs every stage with an explicit
         * address, so walking past it would read stale DMA.
         */
        e->trb_addr += 16;
        e->trb_off = 0;
    } else {
        e->active = 0;
        s->ep_active &= ~BIT(ep);
    }
}

/* Endpoint maxpacket: DEPCFG capture, else the speed's
 * bulk maxpacket (labelled fallback: an interrupt
 * endpoint that never DEPCFGed, or a snapshot that lost
 * the capture, is judged as bulk).  0 = low speed. */
static uint32_t sm8250_dwc3_vh_maxpacket(Sm8250Dwc3State *s,
                                         unsigned ep)
{
    static const uint32_t bulk_maxp[4] = {
        1024, 512, 64, 0 /* SS, HS, FS, LS */
    };

    return s->vh_ep[ep].maxpacket ? s->vh_ep[ep].maxpacket :
           bulk_maxp[s->vh_speed & 3];
}

/* A bulk packet ending short of maxpacket ends its
 * transfer on the wire. */
static bool sm8250_dwc3_vh_short_end(Sm8250Dwc3State *s,
                                     unsigned ep, uint32_t len)
{
    uint32_t maxp = sm8250_dwc3_vh_maxpacket(s, ep);

    return ep >= 2 && maxp && len % maxp;
}

static bool sm8250_dwc3_vh_pend(Sm8250Dwc3State *s, unsigned ep,
                                const uint8_t *data, uint32_t len,
                                bool setup, bool short_end)
{
    Sm8250Dwc3VhEp *e = &s->vh_ep[ep];

    if (setup) {
        if (len > DWC3_VH_PEND_SIZE) {
            return false;
        }
        memcpy(e->pend, data, len);
        e->pend_len = len;
        e->pend_setup = 1;
        return true;
    }
    if (e->pend_setup || len > DWC3_VH_PEND_SIZE - e->pend_len) {
        return false;
    }
    if (!len && ep >= 2) {
        /* Held bulk ZLP: pend_len alone cannot represent it,
         * so it was accepted (QUEUED) and held nowhere --
         * START drained nothing and the TRB stayed HWO
         * awaiting a packet the host believed delivered.
         * pend_setup=2 marks it, as for a held status stage;
         * vh_start/CLEARSTALL drain it as a short packet.
         * Behind held bytes it needs its own mark (3): the
         * bytes drain short only when the TRB is larger
         * than pend_len, and on an exact fill the unmarked
         * ZLP -- a separate zero-length transfer -- was
         * silently dropped, leaving the next request HWO. */
        e->pend_setup = e->pend_len ? 3 : 2;
        return true;
    }
    memcpy(e->pend + e->pend_len, data, len);
    e->pend_len += len;
    if (short_end) {
        /* Held bytes ending in a short packet: the
         * transfer boundary behind them must survive
         * holding, or the next packet coalesces into
         * pend and two host transfers merge into one
         * request (held 4 + 4 exactly filling an 8-byte
         * TRB completed as one 8-byte request, where the
         * first short packet should have completed it
         * at 4).  pend_setup=4 marks it, as 3 marks a
         * ZLP behind held bytes; packets behind NAK
         * until the drain, and a re-held remainder
         * keeps the mark.  short_end is judged on the
         * whole packet, not a held remainder of it. */
        e->pend_setup = 4;
    }
    return true;
}

/*
 * Retire one ep0/ep1 TRB superseded by a SETUP packet:
 * buffer untouched, HWO cleared, remaining bytes kept,
 * trbsts=SETUP_PENDING, and XferComplete for it.  The
 * complete is load-bearing: mainline ep0.c
 * dwc3_ep0_complete_data/status key on trbsts (giveback
 * -ECONNRESET / out_start), and dwc3_ep0_xfernotready has
 * no CONTROL_SETUP case at all, so the old silent retire
 * plus XferNotReady(CONTROL_SETUP) left the guest BUSY
 * awaiting a completion that never came and the held
 * SETUP never drained.
 */
static void sm8250_dwc3_vh_retire_setup_pending(
    Sm8250Dwc3State *s, unsigned ep, const Sm8250Dwc3Trb *trb,
    uint32_t remaining)
{
    Sm8250Dwc3VhEp *e = &s->vh_ep[ep];
    uint32_t raw[2], status;

    raw[0] = cpu_to_le32(remaining |
                         DWC3_TRBSTS_SETUP_PENDING);
    raw[1] = cpu_to_le32(trb->ctrl & ~DWC3_TRB_HWO);
    sm8250_dwc3_dma_rw(e->trb_addr + 8, raw, sizeof(raw),
                       true);
    e->active = 0;
    e->trb_off = 0;
    e->chain_bytes = 0;
    s->ep_active &= ~BIT(ep);
    status = sm8250_dwc3_vh_event_status(trb->ctrl);
    if (remaining) {
        status |= DWC3_DEPEVT_STATUS_SHORT;
    }
    sm8250_dwc3_vh_push_ep_event(s, ep,
                                 DWC3_DEPEVT_XFERCOMPLETE,
                                 status);
}

/*
 * SETUP superseding queued ep0/ep1 TRBs.  Returns true
 * when a CONTROL_SETUP TRB is queued on ep0 and may take
 * the packet directly.  *nrdy_ep is the endpoint for the
 * XferNotReady(CONTROL_STATUS) the caller raises after
 * holding the packet, or -1 for none: after a data TRB
 * completes SETUP_PENDING, ep0.c sets ep0_next_event=
 * NRDY_STATUS and the core expects a CONTROL_STATUS TRB
 * (which completes right away, then out_start); with no
 * TRB queued the guest may likewise await NRDY_STATUS
 * (two-stage status is IN, hence ep1; other states ignore
 * it or accept either endpoint in complete_status).  A
 * superseded status TRB needs none (complete_status
 * out_starts directly), and neither does a direct SETUP
 * landing (inspect_setup drives the new transfer).
 */
static bool sm8250_dwc3_vh_setup_supersede(Sm8250Dwc3State *s,
                                           int *nrdy_ep)
{
    bool setup_trb = false, retired = false;
    int data_ep = -1;
    unsigned ep;

    for (ep = 0; ep <= 1; ep++) {
        Sm8250Dwc3VhEp *e = &s->vh_ep[ep];
        Sm8250Dwc3Trb trb;
        uint32_t remaining;

        if (!sm8250_dwc3_vh_trb_load(s, ep, &trb)) {
            continue;
        }
        if (ep == 0 &&
            DWC3_TRB_TYPE(trb.ctrl) == DWC3_TRBCTL_CONTROL_SETUP) {
            setup_trb = true;
            continue;
        }
        remaining = trb.size > e->trb_off ?
                    trb.size - e->trb_off : 0;
        if (DWC3_TRB_TYPE(trb.ctrl) ==
            DWC3_TRBCTL_CONTROL_DATA) {
            data_ep = ep;
        }
        retired = true;
        sm8250_dwc3_vh_retire_setup_pending(s, ep, &trb,
                                            remaining);
    }
    if (setup_trb) {
        *nrdy_ep = -1;
    } else if (data_ep >= 0) {
        *nrdy_ep = data_ep ^ 1;
    } else if (!retired) {
        *nrdy_ep = 1;
    } else {
        *nrdy_ep = -1;
    }
    return setup_trb;
}

/*
 * Early status token against an active opposite-direction
 * CONTROL_DATA TRB (host ends the data stage before the TRB
 * is exhausted): retire the data TRB first, remaining bytes
 * kept, and only then let the caller raise
 * XferNotReady(CONTROL_STATUS).  Mainline ep0.c ignores
 * NRDY(STATUS) unless ep0_next_event is NRDY_STATUS, which
 * dwc3_ep0_complete_data sets on the data XferComplete (and
 * inspect_setup sets for two-stage transfers); NRDY alone
 * left the data TRB live to serve stale bytes and, on ep0,
 * the held status then NAKed the next SETUP forever.
 * A chained alignment/zero extra TRB is not walked into:
 * complete_data clears its HWO itself.
 */
static void sm8250_dwc3_vh_early_status(Sm8250Dwc3State *s,
                                        unsigned status_ep)
{
    unsigned ep = status_ep ^ 1;
    Sm8250Dwc3VhEp *e = &s->vh_ep[ep];
    Sm8250Dwc3Trb trb;
    uint32_t remaining, status;

    if (!e->pend_setup || e->pend_setup == 5) {
        /* Held data of the abandoned stage, or excess
         * remainder (5) past a completed DATA TRB: moving
         * to status ends the data stage either way, and
         * left held the excess leaked into the next
         * transfer's DATA TRB.  Held SETUP/status (1/2)
         * is not this stage's to drop. */
        e->pend_len = 0;
        if (e->pend_setup == 5) {
            e->pend_setup = 0;
        }
    }
    if (!sm8250_dwc3_vh_trb_load(s, ep, &trb) ||
        DWC3_TRB_TYPE(trb.ctrl) != DWC3_TRBCTL_CONTROL_DATA) {
        return;
    }
    remaining = trb.size > e->trb_off ? trb.size - e->trb_off : 0;
    status = sm8250_dwc3_vh_event_status(trb.ctrl);
    if (remaining) {
        status |= DWC3_DEPEVT_STATUS_SHORT;
    }
    sm8250_dwc3_vh_trb_complete(s, ep, &trb, remaining);
    e->active = 0;
    e->trb_off = 0;
    e->chain_bytes = 0;
    s->ep_active &= ~BIT(ep);
    sm8250_dwc3_vh_push_ep_event(s, ep, DWC3_DEPEVT_XFERCOMPLETE,
                                 status);
}

static uint8_t sm8250_dwc3_vh_deliver_out(Sm8250Dwc3State *s,
                                          unsigned ep,
                                          const uint8_t *data,
                                          uint32_t len, bool setup)
{
    Sm8250Dwc3VhEp *e = &s->vh_ep[ep];
    Sm8250Dwc3Trb trb;
    bool event = false;
    uint32_t event_status = 0;
    uint32_t done = 0;

    if (e->stalled && !setup) {
        return VH_STALL;
    }
    if (ep >= 2 && e->pend_setup >= 2 && !setup) {
        /* Packet behind a held bulk transfer boundary: a
         * ZLP (alone, 2, or behind held bytes, 3) or held
         * bytes ending in a short packet (4).  Coalescing
         * it into pend would erase the boundary and merge
         * two host transfers into one request.  With a
         * TRB already loadable (snapshot-carried active
         * state; START/CLEARSTALL drain on their own)
         * deliver the held transfer first, then this
         * packet in order; otherwise NAK for the peer to
         * retry after the drain. */
        Sm8250Dwc3Trb held_trb;
        uint8_t held_status;
        uint32_t held_len = e->pend_len;
        uint8_t *held = NULL;
        bool zlp = e->pend_setup <= 3;
        bool short_end = e->pend_setup == 4;

        if (!sm8250_dwc3_vh_trb_load(s, ep, &held_trb)) {
            if (!len && short_end) {
                /* A ZLP behind held short-ending bytes is
                 * the next transfer, and mark 3 already
                 * encodes exactly that boundary: hold it
                 * QUEUED like a ZLP behind full packets
                 * (stage172), only data packets NAK. */
                e->pend_setup = 3;
                return VH_QUEUED;
            }
            return VH_NAK;
        }
        if (held_len) {
            held = g_malloc(held_len);
            memcpy(held, e->pend, held_len);
        }
        e->pend_len = 0;
        e->pend_setup = 0;
        held_status = held_len ?
            sm8250_dwc3_vh_deliver_out(s, ep, held, held_len,
                                       false) : VH_OK;
        if (held_status == VH_OK && zlp) {
            held_status = sm8250_dwc3_vh_deliver_out(s, ep,
                                                     data, 0,
                                                     false);
        } else if (e->pend_len) {
            /* Boundary behind the re-held remainder; the
             * ZLP mark wins over the short mark the
             * remainder may have taken in vh_pend, or the
             * ZLP behind it would be lost. */
            e->pend_setup = zlp ? 3 : short_end ? 4 :
                            e->pend_setup;
        }
        g_free(held);
        if (e->pend_len || e->pend_setup) {
            /* Held transfer still owns the endpoint (a
             * re-held remainder or ZLP); this packet retries
             * behind it, never ahead of it, and is not
             * itself held. */
            return VH_NAK;
        }
        if (held_status != VH_OK) {
            return held_status;
        }
    }
    if (ep == 0 && e->pend_setup &&
        !(setup && e->pend_setup == 5)) {
        /* Held SETUP (1) or status stage (2) owns EP0 until the
         * guest queues its TRB and START_TRANSFER drains it.
         * A following SETUP must NAK (peer retries), never
         * overwrite the held packet or land in the status TRB.
         * A status retry still retires a data TRB the guest
         * queued after the first token, without repeating
         * XferNotReady(STATUS).  Excess remainder (5) owns
         * no stage: data behind it NAKs, but a superseding
         * SETUP falls through and clears it, as it clears
         * held data awaiting its TRB. */
        if (e->pend_setup == 2 && !setup && !len) {
            sm8250_dwc3_vh_early_status(s, ep);
        }
        return VH_NAK;
    }
    if (ep == 0 && !setup && len &&
        s->vh_ep[1].pend_setup == 2) {
        /* Data OUT behind a held status IN token: the host
         * has already moved to the status stage and the
         * guest was told so (NRDY(STATUS) on ep1), so this
         * packet owns no stage.  Held QUEUED, the status
         * retry dropped it in early_status, or it leaked
         * into the next transfer's DATA TRB when the status
         * TRB was queued first.  NAK, mirror of data behind
         * a held status OUT stage above; the peer retries
         * after status, and a superseding SETUP is
         * unaffected. */
        return VH_NAK;
    }
    if (setup && ep == 0) {
        int nrdy_ep;

        if (!sm8250_dwc3_vh_setup_supersede(s, &nrdy_ep)) {
            /*
             * SETUP superseding an active ep0/ep1 data or
             * status TRB (or none queued): the packet must
             * not land in the data/status buffer, where the
             * guest would give it back as transfer data and
             * wait for a status stage the host has
             * abandoned.  The superseded TRB already
             * completed SETUP_PENDING above; hold the
             * packet and raise XferNotReady(CONTROL_STATUS)
             * where ep0.c awaits it (see setup_supersede),
             * never CONTROL_SETUP, which it ignores.  The
             * status TRB the guest then STARTs retires
             * SETUP_PENDING in vh_start, complete_status
             * out_starts, and that SETUP TRB drains this.
             */
            if (!sm8250_dwc3_vh_pend(s, ep, data, len,
                                     true, false)) {
                return VH_OVERFLOW;
            }
            if (nrdy_ep >= 0) {
                sm8250_dwc3_vh_push_ep_event(
                    s, nrdy_ep, DWC3_DEPEVT_XFERNOTREADY,
                    DWC3_DEPEVT_STATUS_CONTROL_STATUS);
            }
            return VH_QUEUED;
        }
    }
    if (setup && ep == 0) {
        /* SETUP landing directly in a queued CONTROL_SETUP
         * TRB supersedes held control data exactly as the
         * held-SETUP path above does by overwriting it:
         * wrong-direction or abandoned-stage OUT bytes held
         * on ep0 (pend_setup=0) otherwise survive the new
         * transfer and drain into its first CONTROL_DATA
         * TRB on START, ahead of the host's real data.
         * Held ep1 status is cleared by the SETUP dispatch;
         * held ep1 bytes cannot arrive on the wire (IN
         * endpoint) but a snapshot could carry them.  Excess
         * remainder (5) likewise dies with its mark, or the
         * mark alone NAKed every following packet. */
        e->pend_len = 0;
        if (e->pend_setup == 5) {
            e->pend_setup = 0;
        }
        s->vh_ep[1].pend_len = 0;
    }
    if (!sm8250_dwc3_vh_trb_load(s, ep, &trb)) {
        if (!setup && !len && ep == 0) {
            /* Status stage arrived before its TRB: the guest
             * queues that TRB only on XferNotReady(CONTROL_STATUS).
             * pend_setup=2 marks the held zero-length status.
             * Any held data-stage bytes belong to a data stage
             * the host has abandoned by moving to status: drop
             * them, or the status START drains them into the
             * zero-length status TRB and the remainder into the
             * next SETUP buffer. */
            e->pend_len = 0;
            e->pend_setup = 2;
            sm8250_dwc3_vh_early_status(s, ep);
            sm8250_dwc3_vh_push_ep_event(
                s, ep, DWC3_DEPEVT_XFERNOTREADY,
                DWC3_DEPEVT_STATUS_CONTROL_STATUS);
            return VH_QUEUED;
        }
        if (!sm8250_dwc3_vh_pend(s, ep, data, len, setup,
                                 sm8250_dwc3_vh_short_end(s, ep,
                                                          len))) {
            return VH_OVERFLOW;
        }
        if (setup) {
            /* As above: no NRDY(CONTROL_SETUP) in ep0.c. */
            sm8250_dwc3_vh_push_ep_event(
                s, 1, DWC3_DEPEVT_XFERNOTREADY,
                DWC3_DEPEVT_STATUS_CONTROL_STATUS);
        }
        /* Data stage before its TRB (ep0 OUT here, ep1 IN in
         * deliver_in): deliberately no XferNotReady(DATA).
         * Mainline dwc3_ep0_xfernotready ignores DATA in the
         * expected direction (the data TRB is started right
         * away when the gadget queues its request, not on
         * NRDY) and stall-and-restarts on the wrong direction;
         * this model does not track ep0_expect_in, so emitting
         * it could only be ignored or wrongly stall.  Held
         * bytes (OUT) / NAK-retry (IN) is the dedupe: repeated
         * tokens queue no events, and the guest's own START
         * drains the held data into its CONTROL_DATA TRB. */
        return VH_QUEUED;
    }
    if (ep == 0 && !setup &&
        (DWC3_TRB_TYPE(trb.ctrl) ==
             DWC3_TRBCTL_CONTROL_SETUP ||
         (len && DWC3_TRB_TYPE(trb.ctrl) !=
                     DWC3_TRBCTL_CONTROL_DATA))) {
        /* Packet against a queued SETUP TRB, or a data
         * packet against a STATUS TRB: it must not land in
         * that buffer or complete that stage.  A zero-length
         * packet is no exception for SETUP: completing the
         * CONTROL_SETUP TRB with remaining 8 makes mainline
         * ep0.c dwc3_ep0_xfer_complete dispatch
         * EP0_SETUP_PHASE to inspect_setup, which re-reads
         * the stale setup buffer and re-executes the
         * previous request.  A ZLP against DATA (short data
         * stage) or STATUS (status stage) still completes
         * below.  NAK; the peer retries or supersedes with
         * SETUP. */
        return VH_NAK;
    }
    for (;;) {
        uint32_t cap = trb.size > e->trb_off ?
                       trb.size - e->trb_off : 0;
        uint32_t take = MIN(cap, len - done);
        bool short_pkt = done + take >= len && take < cap;

        if (take) {
            sm8250_dwc3_dma_rw(trb.buf + e->trb_off,
                               (void *)(data + done), take, true);
        }
        e->trb_off += take;
        done += take;
        /*
         * XferComplete grouping (mainline dwc3_prepare_one_trb:
         * IOC only on the terminal/non-chained TRB, ISP only
         * for short_not_ok; EP0 sets IOC+LST+ISP): retiring a
         * chained TRB is not a transfer completion.  Eventing
         * on every retired TRB let guest cleanup reclaim a
         * request whose chain was still live (first-TRB HWO
         * clear), after which the next packet landed in the
         * freed chain remainder.  One grouped event per packet
         * when any retired TRB asked for it; a packet spanning
         * pipelined requests still completes them all in the
         * guest's cleanup walk.
         */
        if ((trb.ctrl & DWC3_TRB_IOC) ||
            (short_pkt && (trb.ctrl & DWC3_TRB_ISP))) {
            event = true;
        }
        event_status |= sm8250_dwc3_vh_event_status(trb.ctrl);
        if (short_pkt && (trb.ctrl & DWC3_TRB_ISP)) {
            /* short_not_ok: the guest keys its -EREMOTEIO
             * giveback on DEPEVT_STATUS_SHORT; an ISP event
             * with status 0 reads as a plain completion and
             * the short transfer is silently accepted. */
            event_status |= DWC3_DEPEVT_STATUS_SHORT;
        }
        sm8250_dwc3_vh_trb_complete(s, ep, &trb, cap - take);
        if (trb.ctrl & DWC3_TRB_CHN) {
            e->chain_bytes += trb.size;
        } else {
            e->chain_bytes = 0;
        }
        if (ep < 2 && done >= len && take == cap && cap &&
            (trb.ctrl & DWC3_TRB_CHN) &&
            DWC3_TRB_TYPE(trb.ctrl) ==
                DWC3_TRBCTL_CONTROL_DATA && e->trb_addr) {
            /*
             * EP0 chained extra TRB (mainline ep0.c
             * __dwc3_ep0_do_control_data): an unaligned OUT
             * request is data TRB CHN|ISP plus a bounce extra
             * of maxpacket - rem, and an aligned zero-flag
             * request is data CHN|ISP plus a maxpacket extra,
             * both terminal CONTROL_DATA IOC|LST|ISP, no CSP.
             * A host data stage of exactly the request length
             * fills the data TRB and ends the transfer short
             * of the descriptor: hardware XferCompletes and
             * leaves the extra pending HWO for
             * dwc3_ep0_complete_data to clear by hand (its
             * ep0_bounced / aligned-zero branch).  The model
             * evented nothing (the chained TRB has no IOC and
             * the packet is not short against it), so the
             * guest never left the data phase, its status
             * stage was ignored as NRDY-before-complete, and
             * the extra stayed live for a later SETUP to
             * retire as a second completion.  Recognise the
             * extra by shape, complete SHORT with its IOC/LST
             * status, leave its HWO/remaining untouched for
             * the guest clear, and deactivate: EP0 has no
             * ring to advance into.
             */
            uint32_t raw[4];
            uint32_t ctrl;

            sm8250_dwc3_dma_rw(e->trb_addr, raw, sizeof(raw),
                               false);
            ctrl = le32_to_cpu(raw[3]);
            if ((ctrl & DWC3_TRB_HWO) &&
                !(ctrl & DWC3_TRB_CHN) &&
                (ctrl & DWC3_TRB_IOC) &&
                DWC3_TRB_TYPE(ctrl) ==
                    DWC3_TRBCTL_CONTROL_DATA) {
                event = true;
                event_status |= DWC3_DEPEVT_STATUS_SHORT |
                    sm8250_dwc3_vh_event_status(ctrl);
                e->active = 0;
                e->trb_off = 0;
                e->chain_bytes = 0;
                s->ep_active &= ~BIT(ep);
                break;
            }
        }
        if (done >= len && take == cap && ep >= 2 &&
            (trb.ctrl & DWC3_TRB_CHN) &&
            (trb.ctrl & DWC3_TRB_CSP)) {
            /*
             * OUT alignment extra TRB: an unaligned request
             * (length % maxpacket != 0) is prepared as data
             * TRB(s) CHN|CSP plus a terminal bounce TRB of
             * maxpacket - rem, IOC|CSP, so the descriptor is
             * maxpacket-aligned (dwc3_prepare_one_trb_linear
             * / _sg, req->unaligned).  A host transfer of
             * exactly the request length fills the data TRB
             * and ends in a short packet: hardware completes
             * with XferComplete(SHORT) and leaves the extra
             * TRB pending HWO for the guest to clear by hand
             * (dwc3_gadget_ep_reclaim_completed_trb).  The
             * model instead left the extra live with no
             * event, so the request never completed and the
             * next host packet landed in the bounce buffer.
             * Recognise the extra by its exact size equation
             * against the endpoint maxpacket captured from
             * DEPCFG (below), falling back to the speed's
             * bulk maxpacket when uncaptured (labelled: an
             * interrupt endpoint that never DEPCFGed, or a
             * snapshot that lost the capture, simply misses).
             * Leave HWO/remaining untouched for the
             * guest clear, but advance the ring past it: the
             * next packet belongs to the next request.
             */
            uint32_t maxp = sm8250_dwc3_vh_maxpacket(s, ep);
            uint32_t raw[4];

            if (maxp && e->active && e->trb_addr &&
                e->chain_bytes % maxp) {
                sm8250_dwc3_dma_rw(e->trb_addr, raw,
                                   sizeof(raw), false);
                if ((le32_to_cpu(raw[3]) & DWC3_TRB_HWO) &&
                    !(le32_to_cpu(raw[3]) & DWC3_TRB_CHN) &&
                    (le32_to_cpu(raw[3]) & DWC3_TRB_IOC) &&
                    (le32_to_cpu(raw[3]) & DWC3_TRB_CSP) &&
                    (le32_to_cpu(raw[2]) & 0xffffffU) ==
                        maxp - e->chain_bytes % maxp) {
                    event = true;
                    event_status |= DWC3_DEPEVT_STATUS_SHORT |
                                    DWC3_DEPEVT_STATUS_IOC;
                    e->trb_addr += 16;
                    e->chain_bytes = 0;
                    break;
                }
            }
        }
        if (short_pkt && (trb.ctrl & DWC3_TRB_CHN) &&
            !(trb.ctrl & DWC3_TRB_CSP)) {
            /*
             * Short packet ends a chain without CSP (mainline
             * sets CSP on non-stream OUT, so this is the
             * stream-capable shape): skip the rest of the
             * chain, retiring each TRB untouched (remaining =
             * full size, so guest actual stays exact), and
             * stop at the next request.  Leaving the chain
             * live merged the next host transfer into this
             * request's remainder.  With CSP the chain stays
             * live and the next packet continues it, above.
             */
            event = true;
            event_status |= DWC3_DEPEVT_STATUS_SHORT;
            e->chain_bytes = 0;
            while (sm8250_dwc3_vh_trb_load(s, ep, &trb)) {
                bool chained = trb.ctrl & DWC3_TRB_CHN;

                event_status |=
                    sm8250_dwc3_vh_event_status(trb.ctrl);
                sm8250_dwc3_vh_trb_complete(s, ep, &trb,
                                            trb.size);
                if (!chained) {
                    break;
                }
            }
            break;
        }
        if (done >= len ||
            !sm8250_dwc3_vh_trb_load(s, ep, &trb)) {
            break;
        }
    }
    if (event) {
        sm8250_dwc3_vh_push_ep_event(s, ep,
                                     DWC3_DEPEVT_XFERCOMPLETE,
                                     event_status);
    }
    if (done < len) {
        /* Packet outran the TRB chain; hold the remainder.
         * On ep0 the DATA TRB already completed, so this is
         * excess past the guest request, not data awaiting
         * its TRB: unmarked it blocked NRDY(STATUS) behind
         * the held-data guard in deliver_in, and the guest
         * queues no second DATA TRB (complete_data awaits
         * NRDY_STATUS), so enumeration deadlocked on the
         * status retry.  pend_setup=5 marks it; status,
         * a superseding SETUP and ENDTRANSFER drop it, a
         * further DATA START before status still drains it
         * in order. */
        if (!sm8250_dwc3_vh_pend(s, ep, data + done, len - done,
                                 false,
                                 sm8250_dwc3_vh_short_end(s, ep,
                                                          len))) {
            return VH_OVERFLOW;
        }
        if (ep == 0) {
            e->pend_setup = 5;
        }
        return VH_QUEUED;
    }
    return VH_OK;
}

static uint8_t sm8250_dwc3_vh_deliver_in(Sm8250Dwc3State *s,
                                         unsigned ep, uint32_t wanted,
                                         uint8_t *out,
                                         uint32_t *out_len)
{
    Sm8250Dwc3VhEp *e = &s->vh_ep[ep];
    Sm8250Dwc3Trb trb;
    bool event = false;
    uint32_t event_status = 0;

    *out_len = 0;
    if (e->stalled) {
        return VH_STALL;
    }
    if (!sm8250_dwc3_vh_trb_load(s, ep, &trb)) {
        if (ep == 1 && !wanted && !e->pend_setup &&
            s->vh_ep[0].pend_len && !s->vh_ep[0].pend_setup) {
            /*
             * Status IN token behind held control OUT data:
             * the peer was told QUEUED for the data stage, so
             * moving to status is legitimate host behaviour
             * (usb-peer control_out), not an abandoned stage.
             * Raising NRDY(STATUS) here dropped the held
             * bytes in early_status and retired the DATA TRB
             * the guest queued next empty, silently losing
             * the transfer data.  NAK with no event and no
             * dedupe mark; the peer retries, the guest's
             * DATA START drains the held bytes, and only
             * then does the retry raise NRDY(STATUS).  A
             * guest that never queues data leaves the peer
             * retrying bounded, and a superseding SETUP
             * still clears the held bytes.
             */
            return VH_NAK;
        }
        if (ep == 1 && !wanted && !e->pend_setup) {
            /*
             * Status IN token before its TRB: mirror of the
             * held status OUT stage.  Two-stage transfers
             * (SET_ADDRESS/SET_CONFIG, wLength 0) and
             * control-write completion queue the status TRB
             * only on XferNotReady(CONTROL_STATUS) on ep1
             * (dwc3 ep0.c: ep0_next_event=NRDY_STATUS), so a
             * silent NAK stalls enumeration forever; the
             * peer retries NAK and then collects the ZLP.
             * pend_setup=2 dedupes NRDY across those retries
             * (and delayed-status queueing) until delivered.
             */
            e->pend_setup = 2;
            sm8250_dwc3_vh_early_status(s, ep);
            sm8250_dwc3_vh_push_ep_event(
                s, ep, DWC3_DEPEVT_XFERNOTREADY,
                DWC3_DEPEVT_STATUS_CONTROL_STATUS);
        } else if (ep == 1 && !wanted && e->pend_setup == 2) {
            /* Status retry: retire a data TRB queued after
             * the first token, no repeated NRDY(STATUS). */
            sm8250_dwc3_vh_early_status(s, ep);
        }
        /* Data IN poll before its TRB (wanted > 0): silent
         * NAK, no XferNotReady(DATA), for the reason in
         * deliver_out; the retry after the guest queues its
         * CONTROL_DATA TRB collects the data. */
        return VH_NAK;
    }
    if (ep == 1 && wanted &&
        (DWC3_TRB_TYPE(trb.ctrl) ==
             DWC3_TRBCTL_CONTROL_STATUS2 ||
         DWC3_TRB_TYPE(trb.ctrl) ==
             DWC3_TRBCTL_CONTROL_STATUS3)) {
        /* Data IN poll against a queued status TRB: serving
         * it completed the status stage as a zero-length
         * data packet, so the guest left the status phase
         * (complete_status out_start) while the host, told
         * the data stage ended short, still owed a status
         * OUT token that then hit the SETUP TRB.  NAK, as
         * deliver_out does for the mirror mismatch; the
         * status token (wanted == 0) completes it below,
         * and a held status token stays held for it. */
        return VH_NAK;
    }
    if (!wanted &&
        DWC3_TRB_TYPE(trb.ctrl) !=
            DWC3_TRBCTL_CONTROL_STATUS2 &&
        DWC3_TRB_TYPE(trb.ctrl) !=
            DWC3_TRBCTL_CONTROL_STATUS3 &&
        trb.size > e->trb_off) {
        /* Status token (wanted == 0 encodes the control
         * status stage) against a data TRB with bytes
         * unsent: a bulk NORMAL TRB, or CONTROL_DATA on
         * ep1 during a control-read data stage.  Serving
         * it below completed the TRB with its full
         * remaining bytes and an IOC event, so the guest
         * gave the request back as zero bytes sent and
         * the data was silently lost, the mirror of the
         * data poll against a STATUS TRB above.  NAK with
         * the TRB and any held status dedupe untouched;
         * a real poll (wanted > 0) still serves the data,
         * and a zero-size DATA TRB still completes as a
         * ZLP below. */
        return VH_NAK;
    }
    e->pend_setup = 0; /* TRB present: held status token served */
    /* Snapshot-only held OUT bytes on this IN endpoint
     * likewise die here: left held, the next vh_start
     * drained them as OUT data into an IN TRB. */
    e->pend_len = 0;
    if (!wanted) { /* status stage */
        uint32_t cap = trb.size > e->trb_off ?
                       trb.size - e->trb_off : 0;

        if (ep == 1 && s->vh_ep[0].pend_setup == 5) {
            /* Status TRB queued without NRDY first: excess
             * remainder (5) dies at status exactly as in
             * early_status, or it leaked into the next
             * transfer's DATA TRB. */
            s->vh_ep[0].pend_len = 0;
            s->vh_ep[0].pend_setup = 0;
        }
        sm8250_dwc3_vh_trb_complete(s, ep, &trb, cap);
        if (trb.ctrl & DWC3_TRB_IOC) {
            sm8250_dwc3_vh_push_ep_event(
                s, ep, DWC3_DEPEVT_XFERCOMPLETE,
                sm8250_dwc3_vh_event_status(trb.ctrl));
        }
        return VH_OK;
    }
    while (*out_len < wanted) {
        uint32_t cap = trb.size > e->trb_off ?
                       trb.size - e->trb_off : 0;
        uint32_t take = MIN(cap, wanted - *out_len);

        if (take) {
            sm8250_dwc3_dma_rw(trb.buf + e->trb_off,
                               out + *out_len, take, false);
        }
        e->trb_off += take;
        *out_len += take;
        if (e->trb_off < trb.size) {
            break; /* partial TRB; offset persists */
        }
        /* IOC-only grouping, as in deliver_out. */
        if (trb.ctrl & DWC3_TRB_IOC) {
            event = true;
        }
        event_status |= sm8250_dwc3_vh_event_status(trb.ctrl);
        sm8250_dwc3_vh_trb_complete(s, ep, &trb, 0);
        if (!trb.size || (trb.ctrl & DWC3_TRB_LST)) {
            /*
             * Transfer termination, not a merge point.  An
             * exact-maxpacket-multiple IN request with the
             * zero flag gets a chained zero-length extra TRB
             * (dwc3_needs_extra_trb/dwc3_prepare_last_sg:
             * data TRB CHN, extra TRB size 0 terminal IOC);
             * LST marks the last TRB of a stream transfer
             * (only stream_capable && is_last in
             * __dwc3_prepare_one_trb).  Walking into the next
             * queued request in the same poll swallowed the
             * ZLP/stream end: a host poll that exactly
             * consumed the data then got the next transfer's
             * bytes instead of the terminating ZLP.  Stop
             * here; the next poll serves the next request.
             */
            break;
        }
        if (!sm8250_dwc3_vh_trb_load(s, ep, &trb)) {
            break;
        }
    }
    if (event) {
        sm8250_dwc3_vh_push_ep_event(s, ep,
                                     DWC3_DEPEVT_XFERCOMPLETE,
                                     event_status);
    }
    return VH_OK;
}

/* START_TRANSFER/UPDATETRANSFER: adopt TRB chain, drain held OUT. */
static void sm8250_dwc3_vh_start(Sm8250Dwc3State *s, unsigned ep,
                                 uint64_t trb_addr)
{
    Sm8250Dwc3VhEp *e = &s->vh_ep[ep];

    if (!(e->active && e->trb_addr == trb_addr && e->trb_off)) {
        e->trb_addr = trb_addr;
        e->trb_off = 0;
    }
    e->active = 1;
    s->ep_active |= BIT(ep);
    if (ep >= 3 && (ep & 1) && (e->pend_len || e->pend_setup)) {
        /* Snapshot-only held OUT bytes/ZLP on a bulk IN
         * endpoint (the wire rejects DATA_OUT to an IN
         * address, and ENDTRANSFER already clears it):
         * without this guard the drain below delivered it
         * as OUT data into the IN TRB just STARTed.  Drop
         * it; the TRB stays active for the IN poll. */
        e->pend_len = 0;
        e->pend_setup = 0;
        return;
    }
    if (ep < 2 && s->vh_ep[0].pend_setup == 1) {
        /* Held SETUP pending in the FIFO: a data/status TRB
         * STARTed now (gadget queued its request after the
         * SETUP arrived, or the status TRB ep0.c queues on
         * NRDY(STATUS)) completes right away SETUP_PENDING
         * without touching the wire, per the databook
         * sequence ep0.c's queue comment describes.  A data
         * retire re-raises NRDY(STATUS) for the status TRB;
         * a status retire lets complete_status out_start
         * the SETUP TRB that drains the held packet.  The
         * chained extra TRB is not walked into:
         * complete_data clears its HWO itself. */
        Sm8250Dwc3Trb trb;

        if (sm8250_dwc3_vh_trb_load(s, ep, &trb) &&
            (DWC3_TRB_TYPE(trb.ctrl) ==
                 DWC3_TRBCTL_CONTROL_DATA ||
             DWC3_TRB_TYPE(trb.ctrl) ==
                 DWC3_TRBCTL_CONTROL_STATUS2 ||
             DWC3_TRB_TYPE(trb.ctrl) ==
                 DWC3_TRBCTL_CONTROL_STATUS3)) {
            bool data = DWC3_TRB_TYPE(trb.ctrl) ==
                        DWC3_TRBCTL_CONTROL_DATA;
            uint32_t remaining = trb.size > e->trb_off ?
                                 trb.size - e->trb_off : 0;

            sm8250_dwc3_vh_retire_setup_pending(s, ep, &trb,
                                                remaining);
            if (data) {
                sm8250_dwc3_vh_push_ep_event(
                    s, ep ^ 1, DWC3_DEPEVT_XFERNOTREADY,
                    DWC3_DEPEVT_STATUS_CONTROL_STATUS);
            }
            return;
        }
    }
    if (ep == 1 && e->pend_setup == 2 && !e->pend_len) {
        /*
         * Held status IN token, not held OUT data: draining
         * it here would complete the status TRB as an OUT
         * packet and the peer's NAK-retry poll would then
         * find no TRB.  Keep pend_setup until deliver_in
         * serves the retry against this TRB.
         */
        return;
    }
    if (ep < 2 && (e->pend_len || e->pend_setup)) {
        /* Drain a held control packet only into the TRB type
         * for its stage: held SETUP into CONTROL_SETUP, held
         * status into CONTROL_STATUS2/3, held data into
         * CONTROL_DATA.  Draining into whatever the guest
         * STARTed next put stale data bytes in the SETUP
         * buffer after an abandoned data stage.  On mismatch
         * the packet stays held for the correct START;
         * ENDTRANSFER/DEPSTARTCFG below clear stale held
         * data/status, and a held SETUP survives both. */
        uint32_t ctrl = 0;
        unsigned type;

        sm8250_dwc3_dma_rw(trb_addr + 12, &ctrl, sizeof(ctrl),
                           false);
        ctrl = le32_to_cpu(ctrl);
        type = DWC3_TRB_TYPE(ctrl);
        if (ep == 0 && e->pend_setup == 2 &&
            (ctrl & DWC3_TRB_HWO) &&
            type == DWC3_TRBCTL_CONTROL_SETUP) {
            /*
             * Guest restarted into the SETUP phase with a
             * status OUT token held (mainline ep0.c
             * dwc3_ep0_stall_and_restart: delayed_status
             * cleared, SETSTALL ep0, out_start; likewise
             * complete_req out_start): the status stage is
             * abandoned, and the NAKed token owns nothing.
             * Keeping it NAKed every following SETUP behind
             * a stage no status TRB would ever drain, since
             * the guest now awaits SETUP, not status.  A
             * DATA/status START keeps the held token for
             * its stage, as below.
             */
            e->pend_setup = 0;
            e->pend_len = 0;
            return;
        }
        if (!(ctrl & DWC3_TRB_HWO) ||
            (e->pend_setup == 1 &&
             type != DWC3_TRBCTL_CONTROL_SETUP) ||
            (e->pend_setup == 2 &&
             type != DWC3_TRBCTL_CONTROL_STATUS2 &&
             type != DWC3_TRBCTL_CONTROL_STATUS3) ||
            (e->pend_setup == 5 &&
             type != DWC3_TRBCTL_CONTROL_DATA) ||
            (!e->pend_setup &&
             type != DWC3_TRBCTL_CONTROL_DATA)) {
            return;
        }
    }
    if (e->pend_len || e->pend_setup) {
        uint32_t len = e->pend_len;
        bool setup = e->pend_setup == 1;
        bool zlp_behind = e->pend_setup == 3;
        bool short_end = e->pend_setup == 4;
        bool excess = e->pend_setup == 5;
        uint8_t *tmp;
        uint8_t status;

        if (e->stalled && !setup) {
            /*
             * Held data/status accepted before its TRB (the
             * peer was told QUEUED) and the guest then
             * SETSTALLed before START_TRANSFER: draining now
             * would clear pend and deliver_out would return
             * STALL, silently dropping a packet the host
             * believes delivered, with no event and the TRB
             * left HWO awaiting it.  Keep it held across the
             * stalled START; CLEARSTALL below drains it into
             * this already-started TRB.  A held SETUP is the
             * exception: it bypasses the stall check and its
             * drain clears the halt (stage165).  A packet
             * arriving on the wire while stalled still
             * STALLs in deliver_out and is never held.
             */
            return;
        }
        tmp = g_malloc(len);
        memcpy(tmp, e->pend, len);
        e->pend_len = 0;
        e->pend_setup = 0;
        status = sm8250_dwc3_vh_deliver_out(s, ep, tmp, len,
                                            setup);
        if ((status == VH_STALL || status == VH_NAK) &&
            !e->pend_len && !e->pend_setup) {
            /* Refused drain consumed nothing: restore the
             * held packet instead of dropping it. */
            memcpy(e->pend, tmp, len);
            e->pend_len = len;
            /* len 0 here entered the drain on pend_setup=2. */
            e->pend_setup = setup ? 1 :
                            zlp_behind ? 3 :
                            short_end ? 4 :
                            excess ? 5 : (len ? 0 : 2);
        } else if (zlp_behind && status == VH_OK) {
            /* Bytes drained (short or exact): the ZLP behind
             * them is the next transfer, completing the next
             * TRB now or held for its START. */
            sm8250_dwc3_vh_deliver_out(s, ep, tmp, 0, false);
        } else if (e->pend_len && (zlp_behind || short_end)) {
            /* Boundary behind the re-held remainder; the
             * ZLP mark wins over the short mark the
             * remainder may have taken in vh_pend. */
            e->pend_setup = zlp_behind ? 3 : 4;
        }
        g_free(tmp);
        if (setup && (status == VH_OK || status == VH_QUEUED)) {
            /*
             * Held SETUP drain is the deferred acceptance
             * dispatch already cleared stalls for on the
             * wire -- but the guest may have stall-and-
             * restarted (SETSTALL ep0/ep1, out_start) after
             * the packet was held and before this drain,
             * re-setting both stalls and re-holding the
             * status IN dedupe.  The drained SETUP is the
             * accepted packet that restart awaits, so it
             * clears the control-pipe halt and supersedes
             * the held status token exactly as a wire SETUP
             * landing directly does; keeping either left
             * the new transfer's status stage STALLing with
             * its XferNotReady suppressed.
             */
            s->vh_ep[0].stalled = 0;
            s->vh_ep[1].stalled = 0;
            s->vh_ep[1].pend_setup = 0;
        }
    }
}

static bool sm8250_dwc3_vh_phys(uint8_t epaddr, unsigned *phys)
{
    unsigned epnum = epaddr & 0x7f;

    if (epnum > 15) {
        return false;
    }
    *phys = epnum * 2 + ((epaddr & 0x80) ? 1 : 0);
    return true;
}

static void sm8250_dwc3_vh_dispatch(Sm8250Dwc3State *s, uint8_t op,
                                    uint8_t epaddr, uint8_t flags,
                                    uint32_t seq,
                                    const uint8_t *payload,
                                    uint32_t len)
{
    uint8_t status = VH_OK;
    unsigned phys = 0;
    bool ep_ok = sm8250_dwc3_vh_phys(epaddr, &phys);
    bool live = s->vh_attached && sm8250_dwc3_vh_run_stop(s);

    switch (op) {
    case VH_OP_ATTACH:
        if (flags > 2) {
            status = VH_BAD;
            break;
        }
        sm8250_dwc3_vh_clear_transfers(s);
        s->vh_attached = 1;
        if (s->cable_attach) {
            qemu_set_irq(s->cable_attach, 1);
        }
        s->vh_speed = flags;
        s->vh_announced = 0;
        sm8250_dwc3_vh_maybe_announce(s);
        break;
    case VH_OP_DETACH:
        sm8250_dwc3_vh_detach(s);
        break;
    case VH_OP_RESET:
        if (!s->vh_attached) {
            status = VH_NOT_ATTACHED;
            break;
        }
        sm8250_dwc3_vh_clear_transfers(s);
        s->vh_announced = 0;
        sm8250_dwc3_vh_maybe_announce(s);
        break;
    case VH_OP_SETUP:
        if (!live) {
            status = VH_NOT_ATTACHED;
        } else if (len != 8) {
            status = VH_BAD;
        } else {
            status = sm8250_dwc3_vh_deliver_out(s, 0, payload, 8,
                                                true);
            if (status == VH_OK || status == VH_QUEUED) {
                /*
                 * Accepted SETUP only: it clears the
                 * control-pipe halt on both endpoints and
                 * supersedes a held status IN token, whose
                 * NRDY must re-arm for the new transfer.  A
                 * SETUP that NAKs behind a held SETUP/status
                 * on ep0 was not accepted; clearing either
                 * first turned tokens the guest had
                 * SETSTALLed from STALL into NAK/NRDY and
                 * dropped the held status dedupe, so the
                 * next status IN poll re-raised
                 * XferNotReady(CONTROL_STATUS) for the old
                 * transfer.  deliver_out needs neither clear
                 * first: SETUP bypasses the ep0 stall check
                 * and supersede consults TRBs, not pend.
                 */
                s->vh_ep[0].stalled = 0;
                s->vh_ep[1].stalled = 0;
                s->vh_ep[1].pend_setup = 0;
            }
        }
        break;
    case VH_OP_DATA_OUT:
        if (!live) {
            status = VH_NOT_ATTACHED;
        } else if (!ep_ok || (epaddr & 0x80)) {
            status = VH_BAD;
        } else {
            status = sm8250_dwc3_vh_deliver_out(s, phys, payload,
                                                len, false);
        }
        break;
    case VH_OP_DATA_IN_REQ: {
        uint32_t wanted, out_len = 0;
        uint8_t *buf;

        if (!live) {
            status = VH_NOT_ATTACHED;
            break;
        }
        if (!ep_ok || !(epaddr & 0x80) || len != 4) {
            status = VH_BAD;
            break;
        }
        memcpy(&wanted, payload, 4);
        wanted = le32_to_cpu(wanted);
        if (wanted > DWC3_VH_MAX_PAYLOAD) {
            status = VH_BAD;
            break;
        }
        buf = g_malloc(DWC3_VH_MAX_PAYLOAD);
        status = sm8250_dwc3_vh_deliver_in(s, phys, wanted, buf,
                                           &out_len);
        sm8250_dwc3_vh_send(s, VH_OP_REPLY, epaddr, status, seq,
                            buf, out_len);
        g_free(buf);
        return;
    }
    default:
        status = VH_BAD;
        break;
    }
    if (op == VH_OP_SETUP || op == VH_OP_RESET ||
        op == VH_OP_ATTACH) {
        error_report("sm8250-dwc3: vh op %u ep=0x%x status=%u "
                     "attached=%d run_stop=%d ep0active=%d "
                     "ep0pend=%u",
                     op, epaddr, status, s->vh_attached,
                     sm8250_dwc3_vh_run_stop(s),
                     s->vh_ep[0].active, s->vh_ep[0].pend_len);
    }
    sm8250_dwc3_vh_send(s, VH_OP_REPLY, epaddr, status, seq,
                        NULL, 0);
}

static int sm8250_dwc3_vh_can_read(void *opaque)
{
    Sm8250Dwc3State *s = opaque;

    return sizeof(s->vh_rx) - s->vh_rx_len;
}

static void sm8250_dwc3_vh_read(void *opaque, const uint8_t *buf,
                                int size)
{
    Sm8250Dwc3State *s = opaque;

    memcpy(s->vh_rx + s->vh_rx_len, buf, size);
    s->vh_rx_len += size;
    while (s->vh_rx_len >= VH_HDR_SIZE) {
        uint32_t magic, len, seq;

        memcpy(&magic, s->vh_rx, 4);
        memcpy(&len, s->vh_rx + 8, 4);
        memcpy(&seq, s->vh_rx + 12, 4);
        magic = le32_to_cpu(magic);
        len = le32_to_cpu(len);
        seq = le32_to_cpu(seq);
        if (magic != VH_MAGIC || s->vh_rx[4] != VH_VERSION ||
            len > DWC3_VH_MAX_PAYLOAD) {
            qemu_log_mask(LOG_GUEST_ERROR,
                          "sm8250-dwc3: bad virtual-host frame\n");
            s->vh_rx_len = 0;
            return;
        }
        if (s->vh_rx_len < VH_HDR_SIZE + len) {
            break;
        }
        sm8250_dwc3_vh_dispatch(s, s->vh_rx[5], s->vh_rx[6],
                                s->vh_rx[7], seq,
                                s->vh_rx + VH_HDR_SIZE, len);
        s->vh_rx_len -= VH_HDR_SIZE + len;
        memmove(s->vh_rx, s->vh_rx + VH_HDR_SIZE + len,
                s->vh_rx_len);
    }
}

static void sm8250_dwc3_vh_chr_event(void *opaque,
                                     QEMUChrEvent event)
{
    Sm8250Dwc3State *s = opaque;

    if (event == CHR_EVENT_OPENED) {
        s->vh_connected = true;
        s->vh_pullup_known = false;
        error_report("sm8250-dwc3: peer connected, RUN_STOP=%d",
                     sm8250_dwc3_vh_run_stop(s));
        sm8250_dwc3_vh_sync_pullup(s);
    } else if (event == CHR_EVENT_CLOSED) {
        s->vh_connected = false;
        s->vh_pullup_known = false;
        s->vh_rx_len = 0;
        sm8250_dwc3_vh_detach(s); /* cable yanked */
    }
}

static void sm8250_dwc3_device_reset(Sm8250Dwc3State *s)
{
    s->regs[DWC3_DCTL / 4] = 0;
    s->regs[DWC3_DALEPENA / 4] = 0;
    s->regs[DWC3_DEVTEN / 4] = 0;
    s->ep_active = 0;
    /* Cable stays attached; enumeration restarts at pullup. */
    s->vh_announced = 0;
    sm8250_dwc3_vh_clear_transfers(s);
    memset(s->ep_cmd, 0, sizeof(s->ep_cmd));
    s->gevnt_count = 0;
    s->gevnt_pos = 0;
    sm8250_dwc3_update_irq(s);
    sm8250_dwc3_vh_sync_pullup(s);
}

static uint64_t sm8250_dwc3_read(void *opaque, hwaddr offset,
                                 unsigned size)
{
    Sm8250Dwc3State *s = opaque;

    switch (offset) {
    case DWC3_GSNPSID:
        /* DWC3 IP (0x5533), revision 3.00a (unverified). */
        return 0x5533300aU;
    case DWC3_GHWPARAMS0:
        /* DRD mode, 64-bit master/slave/address widths. */
        return 2U | (64U << 8) | (64U << 16) | (64U << 24);
    case DWC3_GHWPARAMS1:
        /* One interrupt/event buffer. */
        return 1U << 15;
    case DWC3_GHWPARAMS3:
        /* SS gen1 + HS UTMI PHYs, 32 eps, 16 IN, 32 xfer rsc. */
        return 1U | (1U << 2) | (32U << 12) | (16U << 18) |
               (32U << 23);
    case DWC3_GHWPARAMS7:
        return 0x800U | (0x800U << 16);
    case DWC3_GSTS:
        /* CURMOD: 0 device, 1 host, from GCTL PRTCAP. */
        return ((s->regs[DWC3_GCTL / 4] & DWC3_GCTL_PRTCAP_MASK) ==
                (1U << 12)) ? 1 : 0;
    case DWC3_DSTS: {
        /*
         * Ready, RX empty, halt tracks RUN_STOP.  Link state:
         * SS.Disabled with no peer; U0 at the bridge-chosen
         * speed while a virtual host is attached and pulled up.
         */
        bool live = s->vh_enabled && s->vh_attached &&
                    sm8250_dwc3_vh_run_stop(s);

        return DWC3_DSTS_DCNRD | DWC3_DSTS_RXFIFOEMPTY |
               (live ? (s->vh_speed & DWC3_DSTS_CONNECTSPD_MASK)
                     : DWC3_DSTS_SS_DIS) |
               (sm8250_dwc3_vh_run_stop(s) ?
                0 : DWC3_DSTS_DEVCTRLHLT);
    }
    case DWC3_GEVNTCOUNT: {
        static int dbg;

        if (dbg < 40) {
            dbg++;
            error_report("sm8250-dwc3: GEVNTCOUNT read -> %u",
                         s->gevnt_count);
        }
        return s->gevnt_count;
    }
    default:
        break;
    }
    if (offset >= DWC3_DEP_BASE &&
        offset < DWC3_DEP_BASE + DWC3_NUM_EPS * 0x10) {
        unsigned ep = (offset - DWC3_DEP_BASE) / 0x10;
        unsigned reg = (offset - DWC3_DEP_BASE) % 0x10;

        return reg == 0xc ? s->ep_cmd[ep] :
               s->ep_par[ep * 3 + reg / 4];
    }
    if (offset >= DWC3_QSCRATCH_BASE &&
        offset < DWC3_QSCRATCH_BASE + DWC3_QSCRATCH_SIZE) {
        return s->qscratch[(offset - DWC3_QSCRATCH_BASE) / 4];
    }
    if (offset < DWC3_REG_SIZE) {
        return s->regs[offset / 4];
    }
    qemu_log_mask(LOG_UNIMP, "sm8250-dwc3: read offset 0x%"
                  HWADDR_PRIx "\n", offset);
    return 0;
}

static void sm8250_dwc3_ep_cmd(Sm8250Dwc3State *s, unsigned ep,
                               uint32_t val)
{
    uint32_t cmd = val & 0xf;
    uint32_t status = 0;
    uint32_t param = (val >> 16) & 0x7f;

    if (s->vh_enabled && ep < 2) {
        error_report("sm8250-dwc3: ep%u cmd %u pend=%u active=%d"
                     " par0=0x%x par1=0x%x par2=0x%x val=0x%x",
                     ep, cmd, s->vh_ep[ep].pend_len,
                     s->vh_ep[ep].active,
                     s->ep_par[ep * 3 + 2], s->ep_par[ep * 3 + 1],
                     s->ep_par[ep * 3], val);
    }

    switch (cmd) {
    case DWC3_DEPCMD_DEPSTARTCFG: {
        unsigned i;

        s->ep_active = 0;
        /*
         * Config restart (gadget start, USBRESET/CONNDONE
         * handling) kills TRB state, not host packets already
         * on the wire: a SETUP held before the guest re-queues
         * its ep0 TRB must survive and drain on START_TRANSFER
         * (run221: clearing pend here lost the setup packet,
         * guest waited for SETUP, peer NAKed on DATA_IN).
         */
        for (i = 0; i < DWC3_NUM_EPS; i++) {
            s->vh_ep[i].active = 0;
            s->vh_ep[i].trb_off = 0;
            /* No ring position survives a config restart;
             * a stray UPDATETRANSFER must not resume stale
             * DMA.  The guest START_TRANSFERs afresh. */
            s->vh_ep[i].trb_addr = 0;
            s->vh_ep[i].chain_bytes = 0;
            /* The DEPCFG maxpacket capture is endpoint-
             * resource state of the previous configuration;
             * DEPSTARTCFG resets those resources and the
             * guest re-DEPCFGs each endpoint it enables
             * (gadget.c start_config sequence), so until
             * then alignment-extra recognition must use the
             * labelled speed-bulk fallback, not a stale
             * capture that retires a live terminal TRB. */
            s->vh_ep[i].maxpacket = 0;
        }
        /* Held SETUP (ep0) survives above; held status/data
         * does not, on either control endpoint: after config
         * restart the host restarts with SETUP, a stale ep0
         * status flag would NAK that SETUP behind an abandoned
         * stage, a stale ep1 flag would suppress NRDY for the
         * next two-stage transfer, and held data would drain
         * into the fresh SETUP buffer. */
        s->vh_ep[1].pend_setup = 0;
        /* Snapshot-only held ep1 bytes likewise: ep1 is IN,
         * so they cannot arrive on the wire, but left held
         * they would drain as OUT data into its next
         * CONTROL_DATA TRB. */
        s->vh_ep[1].pend_len = 0;
        if (s->vh_ep[0].pend_setup == 2 ||
            s->vh_ep[0].pend_setup == 5) {
            /* Held status (2) or excess remainder (5): both
             * belong to the previous configuration. */
            s->vh_ep[0].pend_setup = 0;
            s->vh_ep[0].pend_len = 0;
        } else if (!s->vh_ep[0].pend_setup) {
            s->vh_ep[0].pend_len = 0;
        }
        /* Held bulk OUT/ZLP likewise belongs to the previous
         * configuration: DEPSTARTCFG resets endpoint
         * resources on controller init and SET_CONFIGURATION
         * (gadget.c start_config), and the host cannot send
         * bulk for the new configuration before
         * SET_CONFIGURATION completes, so anything held here
         * is stale and must not drain into the re-enumerated
         * config's first bulk TRB.  ENDTRANSFER within a
         * configuration still keeps held bulk for the next
         * START, as before. */
        for (i = 2; i < DWC3_NUM_EPS; i++) {
            s->vh_ep[i].pend_len = 0;
            s->vh_ep[i].pend_setup = 0;
        }
        break;
    }
    case DWC3_DEPCMD_SETTRANSFRESOURCE:
        /* Unique resource index per physical endpoint. */
        param = ep + 1;
        break;
    case DWC3_DEPCMD_GETEPSTATE:
        s->ep_par[ep * 3] = 0;
        break;
    case DWC3_DEPCMD_STARTTRANSFER:
        if (s->vh_enabled) {
            /*
             * PAR0/PAR1 carry the TRB DMA address, high in
             * PAR0, low in PAR1 (dwc3_ep0_start_trans:
             * params[0]=upper, params[1]=lower; run233
             * par0=0 par1=0xefffa000, swapped composition
             * read TRB at 0xefffa00000000000, HWO clear,
             * SETUP queued forever).  ep_par index is
             * reg/4: DEPPAR2=0, DEPPAR1=1, DEPPAR0=2.
             */
            s->vh_ep[ep].chain_bytes = 0;
            sm8250_dwc3_vh_start(s, ep,
                s->ep_par[ep * 3 + 1] |
                ((uint64_t)s->ep_par[ep * 3 + 2] << 32));
        } else {
            /* No host peer: the transfer stays active. */
            s->ep_active |= BIT(ep);
        }
        break;
    case DWC3_DEPCMD_ENDTRANSFER:
        s->ep_active &= ~BIT(ep);
        s->vh_ep[ep].active = 0;
        /* Ended ring has no resume point; next queue
         * START_TRANSFERs with an explicit address.  TRBs
         * are left exactly as they stand, HWO included:
         * the stock guest ends transfers with forceRM and
         * reclaims/skips the chain itself after command
         * completion, so touching HWO/remaining here would
         * corrupt its cleanup walk.  Held OUT data stays
         * held (the peer was told QUEUED) and drains only
         * into the next START_TRANSFER, never the ended
         * chain. */
        s->vh_ep[ep].trb_addr = 0;
        s->vh_ep[ep].trb_off = 0;
        s->vh_ep[ep].chain_bytes = 0;
        /* A held status-stage token (pend_setup=2, ep0 OUT
         * or ep1 IN) belongs to the ended transfer: keep
         * it and the next SETUP NAKs forever behind a
         * status stage the guest abandoned (ep0), or the
         * stale flag suppresses XferNotReady for the next
         * two-stage transfer (ep1, as DEPSTARTCFG above).
         * A held SETUP (pend_setup=1) is the next
         * transfer's start and survives. */
        if (ep < 2 && s->vh_ep[ep].pend_setup == 2) {
            s->vh_ep[ep].pend_setup = 0;
        }
        /* A held bulk ZLP (ep >= 2, pend_setup=2) stays held
         * like held bulk bytes, for the next START. */
        if (ep == 0 && !s->vh_ep[ep].pend_setup) {
            /* Held control data belongs to the ended transfer
             * (stall-and-restart queues a SETUP TRB next, which
             * must not drain it).  Bulk held OUT above stays
             * held for the next START, as before. */
            s->vh_ep[ep].pend_len = 0;
        }
        if (ep == 0 && s->vh_ep[ep].pend_setup == 5) {
            /* Excess remainder likewise belongs to the ended
             * transfer; left held it drained into the next
             * DATA TRB or NAKed packets behind its mark. */
            s->vh_ep[ep].pend_len = 0;
            s->vh_ep[ep].pend_setup = 0;
        }
        if (ep == 1) {
            /* Snapshot-only held ep1 bytes, as DEPSTARTCFG. */
            s->vh_ep[ep].pend_len = 0;
        }
        if (ep >= 3 && (ep & 1)) {
            /* Snapshot-only held OUT bytes/ZLP on a bulk IN
             * endpoint, mirror of the ep1 clear: the wire
             * rejects DATA_OUT to an IN address, but a
             * snapshot can carry pend here, and left held
             * it drains as OUT data into the next IN TRB
             * on START (or completes it empty for a ZLP).
             * Held bulk on even OUT endpoints above stays
             * held for the next START, as before. */
            s->vh_ep[ep].pend_len = 0;
            s->vh_ep[ep].pend_setup = 0;
        }
        break;
    case 4: /* SETSTALL */
        s->vh_ep[ep].stalled = 1;
        break;
    case 5: /* CLEARSTALL */
        s->vh_ep[ep].stalled = 0;
        /*
         * A held OUT packet kept across a stalled
         * START_TRANSFER (see vh_start) drains now into
         * the already-started TRB; the guest need not
         * re-START after clearing the halt, and the peer
         * was told QUEUED so it will not retry.  No active
         * TRB: it stays held for the next START.  A held
         * status IN token (ep1 pend_setup=2) is kept by
         * vh_start for the peer's retry poll.
         */
        if (s->vh_enabled && s->vh_ep[ep].active &&
            s->vh_ep[ep].trb_addr &&
            (s->vh_ep[ep].pend_len ||
             s->vh_ep[ep].pend_setup)) {
            sm8250_dwc3_vh_start(s, ep, s->vh_ep[ep].trb_addr);
        }
        break;
    case 7: /* UPDATETRANSFER */
        /*
         * The guest queued more TRBs on a started ring;
         * PAR0/PAR1 carry no TRB address (mainline
         * dwc3_ep_update_transfer zeroes the params and puts
         * the resource index in the command).  Resume at the
         * retained ring position -- the HWO-clear slot
         * trb_load stopped at, or the slot after the last
         * completed TRB -- and drain any held OUT packet.
         * Adopting PAR here set trb_addr=0 and deadlocked
         * the endpoint; ignoring it while active dropped
         * the drain for data held before the queue.
         * No retained position (never STARTed, or after
         * DEPSTARTCFG/ENDTRANSFER) stays truthfully idle.
         * Ring endpoints only: mainline ep0 STARTs every
         * stage on one shared ep0_trb slot, so a stray
         * UPDATETRANSFER on ep0/ep1 resumed at the retained
         * address of that slot -- by then the other
         * endpoint's live TRB -- reactivating ep1 against
         * ep0's stalled drain DATA TRB, where the status
         * IN token NAKed with no NRDY(STATUS) and a held
         * excess remainder never dropped.
         */
        if (s->vh_enabled && ep >= 2 && s->vh_ep[ep].trb_addr) {
            sm8250_dwc3_vh_start(s, ep, s->vh_ep[ep].trb_addr);
        }
        break;
    case 1: { /* SETEPCONFIG (DEPCFG) */
        /*
         * Capture the endpoint maxpacket for the OUT
         * alignment-extra recognition in deliver_out.
         * Mainline dwc3_gadget_set_ep_config composes
         * param0 = DEPCFG_EP_TYPE(type) |
         * DEPCFG_MAX_PACKET_SIZE(usb_endpoint_maxp(desc)) |
         * burst/fifo/action, and dwc3_send_gadget_ep_cmd
         * writes param0 to DEPCMDPAR0 (ep_par index 2,
         * offset +8; PAR2/PAR1/PAR0 at +0/+4/+8).  The
         * param0 MPS field is bits [13:3] (mask 0x3ff8,
         * shift 3; EP type [2:1], TX FIFO [21:17], burst
         * [25:22] -- DWC_usb3 EPCFG0 field definitions).
         * A zero field clears the capture back to the
         * labelled speed-bulk fallback.
         */
        s->vh_ep[ep].maxpacket =
            (s->ep_par[ep * 3 + 2] >> 3) & 0x7ff;
        break;
    }
    default:
        status = 1;
        break;
    }
    /* CMDACT/CMDIOC clear, STATUS and PARAM read back. */
    s->ep_cmd[ep] = cmd | (status << 12) | (param << 16);
    if (val & DWC3_CMDIOC) {
        /* EPCmdCmplt (7), parameter carries the command. */
        sm8250_dwc3_push_event(s, (ep << 1) | (7U << 6) |
                               (cmd << 24));
    }
}

static void sm8250_dwc3_write(void *opaque, hwaddr offset,
                              uint64_t val, unsigned size)
{
    Sm8250Dwc3State *s = opaque;
    uint32_t v = val;

    if (s->vh_enabled) {
        uint8_t *seen = NULL;
        unsigned idx = 0;

        if (offset < DWC3_REG_SIZE) {
            seen = s->vh_wr_seen;
            idx = offset / 4;
        } else if (offset >= DWC3_QSCRATCH_BASE &&
                   offset < DWC3_QSCRATCH_BASE + DWC3_QSCRATCH_SIZE) {
            seen = s->vh_qs_seen;
            idx = (offset - DWC3_QSCRATCH_BASE) / 4;
        }
        if (seen && !(seen[idx / 8] & BIT(idx % 8))) {
            seen[idx / 8] |= BIT(idx % 8);
            error_report("sm8250-dwc3: first write off=0x%"
                         HWADDR_PRIx " val=0x%x", offset, v);
        }
    }

    switch (offset) {
    case DWC3_GSNPSID:
    case DWC3_GHWPARAMS0:
    case DWC3_GHWPARAMS1:
    case DWC3_GHWPARAMS3:
    case DWC3_GHWPARAMS7:
    case DWC3_GSTS:
    case DWC3_DSTS:
        return; /* read-only identity/status */
    case DWC3_GCTL:
        s->regs[offset / 4] = v & ~DWC3_GCTL_CORESOFTRESET;
        if (v & DWC3_GCTL_CORESOFTRESET) {
            sm8250_dwc3_device_reset(s);
        }
        return;
    case DWC3_GUSB2PHYCFG:
    case DWC3_GUSB3PIPECTL:
        s->regs[offset / 4] = v & ~DWC3_PHYSOFTRST;
        return;
    case DWC3_DCTL: {
        bool was_run = sm8250_dwc3_vh_run_stop(s);

        s->regs[offset / 4] = v & ~DWC3_DCTL_CSFTRST;
        if (v & DWC3_DCTL_CSFTRST) {
            s->regs[offset / 4] &= ~DWC3_DCTL_RUN_STOP;
            s->ep_active = 0;
            s->vh_announced = 0;
            sm8250_dwc3_vh_clear_transfers(s);
        }
        if (s->vh_enabled) {
            error_report("sm8250-dwc3: DCTL write 0x%x "
                         "RUN_STOP %d->%d peer=%d", v, was_run,
                         sm8250_dwc3_vh_run_stop(s),
                         s->vh_connected);
            if (was_run && !sm8250_dwc3_vh_run_stop(s)) {
                /* Cable stays; re-pullup re-enumerates. */
                s->vh_announced = 0;
                sm8250_dwc3_vh_clear_transfers(s);
            }
            sm8250_dwc3_vh_sync_pullup(s);
            if (sm8250_dwc3_vh_run_stop(s)) {
                sm8250_dwc3_vh_maybe_announce(s);
            }
        }
        return;
    }
    case DWC3_DEVTEN:
        s->regs[offset / 4] = v;
        sm8250_dwc3_vh_maybe_announce(s);
        return;
    case DWC3_GEVNTADRLO:
        s->regs[offset / 4] = v;
        s->gevnt_count = 0;
        s->gevnt_pos = 0;
        sm8250_dwc3_update_irq(s);
        return;
    case DWC3_GEVNTSIZ:
        s->regs[offset / 4] = v;
        sm8250_dwc3_update_irq(s);
        return;
    case DWC3_GEVNTCOUNT:
        /* Write acknowledges that many event bytes. */
        s->gevnt_count -= MIN(s->gevnt_count, v & 0xfffcU);
        sm8250_dwc3_update_irq(s);
        return;
    case DWC3_DGCMD:
        s->regs[offset / 4] = v & 0xff;
        if ((v & DWC3_CMDIOC) &&
            (s->regs[DWC3_DEVTEN / 4] & DWC3_DEVTEN_CMDCMPLTEN)) {
            /* Device event CmdCmplt (10). */
            sm8250_dwc3_push_event(s, 1U | (10U << 8));
        }
        return;
    default:
        break;
    }
    if (offset >= DWC3_DEP_BASE &&
        offset < DWC3_DEP_BASE + DWC3_NUM_EPS * 0x10) {
        unsigned ep = (offset - DWC3_DEP_BASE) / 0x10;
        unsigned reg = (offset - DWC3_DEP_BASE) % 0x10;

        if (reg == 0xc) {
            sm8250_dwc3_ep_cmd(s, ep, v);
        } else {
            s->ep_par[ep * 3 + reg / 4] = v;
        }
        return;
    }
    if (offset >= DWC3_QSCRATCH_BASE &&
        offset < DWC3_QSCRATCH_BASE + DWC3_QSCRATCH_SIZE) {
        unsigned reg = (offset - DWC3_QSCRATCH_BASE) / 4;

        if (offset - DWC3_QSCRATCH_BASE ==
            DWC3_QSCRATCH_PWR_EVNT_STAT) {
            s->qscratch[reg] &= ~v; /* write-1-to-clear */
        } else {
            s->qscratch[reg] = v;
        }
        return;
    }
    if (offset < DWC3_REG_SIZE) {
        s->regs[offset / 4] = v;
        return;
    }
    qemu_log_mask(LOG_UNIMP, "sm8250-dwc3: write offset 0x%"
                  HWADDR_PRIx " val 0x%x\n", offset, v);
}

static const MemoryRegionOps sm8250_dwc3_ops = {
    .read = sm8250_dwc3_read,
    .write = sm8250_dwc3_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 8 },
    .impl = { .min_access_size = 1, .max_access_size = 4 },
};

static void sm8250_dwc3_reset(DeviceState *dev)
{
    Sm8250Dwc3State *s = SM8250_DWC3(dev);

    memset(s->regs, 0, sizeof(s->regs));
    memset(s->qscratch, 0, sizeof(s->qscratch));
    memset(s->ep_par, 0, sizeof(s->ep_par));
    memset(s->ep_cmd, 0, sizeof(s->ep_cmd));
    s->ep_active = 0;
    s->gevnt_count = 0;
    s->gevnt_pos = 0;
    /* Cable stays attached across guest reset; transfers die. */
    s->vh_announced = 0;
    sm8250_dwc3_vh_clear_transfers(s);
    s->vh_rx_len = 0;
    /* PRTCAP OTG at reset; EP0 FIFO depths for TX resize. */
    s->regs[DWC3_GCTL / 4] = 3U << 12;
    s->regs[DWC3_GTXFIFOSIZ / 4] = 0x200;
    s->regs[DWC3_GRXFIFOSIZ / 4] = 0x200;
    sm8250_dwc3_update_irq(s);
}

static int sm8250_dwc3_vh_pre_load(void *opaque)
{
    Sm8250Dwc3State *s = opaque;

    s->vh_live_attached = s->vh_attached;
    s->vh_live_speed = s->vh_speed;
    return 0;
}

static int sm8250_dwc3_post_load(void *opaque, int version_id)
{
    Sm8250Dwc3State *s = opaque;

    if (s->vh_enabled && s->vh_connected &&
        s->vh_live_attached) {
        s->vh_attached = 1;
        s->vh_speed = s->vh_live_speed;
        s->vh_announced = 0;
        if (s->cable_attach) {
            qemu_set_irq(s->cable_attach, 1);
        }
    }

    sm8250_dwc3_update_irq(s);
    if (s->vh_enabled) {
        error_report("sm8250-dwc3: post_load RUN_STOP=%d peer=%d",
                     sm8250_dwc3_vh_run_stop(s), s->vh_connected);
        /* Restored RUN_STOP is not a DCTL edge; sync state. */
        s->vh_pullup_known = false;
        sm8250_dwc3_vh_sync_pullup(s);
    }
    return 0;
}

/*
 * Virtual-host state rides a subsection present only under
 * dwc3-virtual-host, so gadget-core snapshots keep the exact
 * v1 stream and older snapshots load unchanged.  The chardev
 * connection and partial bridge frame are not migrated; a
 * reconnecting bridge re-RESETs if the guest is pulled up.
 */
static bool sm8250_dwc3_vh_needed(void *opaque)
{
    return ((Sm8250Dwc3State *)opaque)->vh_enabled;
}

static const VMStateDescription vmstate_sm8250_dwc3_vh_ep = {
    .name = "sm8250-dwc3/vh-ep",
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT64(trb_addr, Sm8250Dwc3VhEp),
        VMSTATE_UINT32(trb_off, Sm8250Dwc3VhEp),
        VMSTATE_UINT32(pend_len, Sm8250Dwc3VhEp),
        VMSTATE_UINT8(active, Sm8250Dwc3VhEp),
        VMSTATE_UINT8(stalled, Sm8250Dwc3VhEp),
        VMSTATE_UINT8(pend_setup, Sm8250Dwc3VhEp),
        VMSTATE_UINT8_ARRAY(pend, Sm8250Dwc3VhEp,
                            DWC3_VH_PEND_SIZE),
        VMSTATE_END_OF_LIST()
    }
};

static const VMStateDescription vmstate_sm8250_dwc3_vh = {
    .name = "sm8250-dwc3/virtual-host",
    .version_id = 1,
    .minimum_version_id = 1,
    .needed = sm8250_dwc3_vh_needed,
    .pre_load = sm8250_dwc3_vh_pre_load,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT8(vh_attached, Sm8250Dwc3State),
        VMSTATE_UINT8(vh_announced, Sm8250Dwc3State),
        VMSTATE_UINT8(vh_speed, Sm8250Dwc3State),
        VMSTATE_STRUCT_ARRAY(vh_ep, Sm8250Dwc3State, DWC3_NUM_EPS,
                             1, vmstate_sm8250_dwc3_vh_ep,
                             Sm8250Dwc3VhEp),
        VMSTATE_END_OF_LIST()
    }
};

static const VMStateDescription vmstate_sm8250_dwc3 = {
    .name = TYPE_SM8250_DWC3,
    .version_id = 1,
    .minimum_version_id = 1,
    .pre_load = sm8250_dwc3_vh_pre_load,
    .post_load = sm8250_dwc3_post_load,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32_ARRAY(regs, Sm8250Dwc3State,
                             DWC3_REG_SIZE / 4),
        VMSTATE_UINT32_ARRAY(qscratch, Sm8250Dwc3State,
                             DWC3_QSCRATCH_SIZE / 4),
        VMSTATE_UINT32_ARRAY(ep_par, Sm8250Dwc3State,
                             DWC3_NUM_EPS * 3),
        VMSTATE_UINT32_ARRAY(ep_cmd, Sm8250Dwc3State, DWC3_NUM_EPS),
        VMSTATE_UINT32(ep_active, Sm8250Dwc3State),
        VMSTATE_UINT32(gevnt_count, Sm8250Dwc3State),
        VMSTATE_UINT32(gevnt_pos, Sm8250Dwc3State),
        VMSTATE_END_OF_LIST()
    },
    .subsections = (const VMStateDescription *const []) {
        &vmstate_sm8250_dwc3_vh,
        NULL
    }
};

static void sm8250_dwc3_realize(DeviceState *dev, Error **errp)
{
    Sm8250Dwc3State *s = SM8250_DWC3(dev);

    s->vh_enabled = quirks_enabled("dwc3-virtual-host");
    s->vh_speed = DWC3_DSTS_SPEED_HS;
    memory_region_init_io(&s->iomem, OBJECT(dev), &sm8250_dwc3_ops,
                          s, "sm8250-usb0-dwc3", 0x100000);
    sysbus_init_mmio(SYS_BUS_DEVICE(dev), &s->iomem);
    sysbus_init_irq(SYS_BUS_DEVICE(dev), &s->irq);
    if (s->vh_enabled) {
        /* Handlers even with no backend yet: late connects. */
        qemu_chr_fe_set_handlers(&s->chr,
                                 sm8250_dwc3_vh_can_read,
                                 sm8250_dwc3_vh_read,
                                 sm8250_dwc3_vh_chr_event,
                                 NULL, s, NULL, true);
    } else if (qemu_chr_fe_backend_connected(&s->chr)) {
        error_report("sm8250-dwc3: chardev set but "
                     "dwc3-virtual-host quirk off; "
                     "bridge peer ignored");
    }
}

static const Property sm8250_dwc3_properties[] = {
    DEFINE_PROP_CHR("chardev", Sm8250Dwc3State, chr),
};

static void sm8250_dwc3_class_init(ObjectClass *oc, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(oc);

    dc->realize = sm8250_dwc3_realize;
    dc->vmsd = &vmstate_sm8250_dwc3;
    device_class_set_legacy_reset(dc, sm8250_dwc3_reset);
    dc->desc = "SM8250 DWC3 device-mode core (usb0)";
    dc->user_creatable = false;
    device_class_set_props(dc, sm8250_dwc3_properties);
}

static void sm8250_dwc3_init(Object *obj)
{
    Sm8250Dwc3State *s = SM8250_DWC3(obj);

    qdev_init_gpio_out_named(DEVICE(obj), &s->cable_attach,
                             "cable-attach", 1);
}

static const TypeInfo sm8250_dwc3_info = {
    .name = TYPE_SM8250_DWC3,
    .parent = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(Sm8250Dwc3State),
    .instance_init = sm8250_dwc3_init,
    .class_init = sm8250_dwc3_class_init,
};

static DeviceState *sm8250_ack_create_prio(hwaddr base, uint32_t size,
                                           const char *name,
                                           uint32_t ones, bool is_prng,
                                           int priority)
{
    DeviceState *dev = qdev_new(TYPE_SM8250_ACK);

    qdev_prop_set_uint32(dev, "size", size);
    qdev_prop_set_uint32(dev, "ones", ones);
    qdev_prop_set_bit(dev, "prng", is_prng);
    if (!strcmp(name, "sm8250-qfprom") &&
        quirks_enabled("qfprom-trace-pc")) {
        qdev_prop_set_bit(dev, "trace-pc", true);
    }
    if (!strcmp(name, "sm8250-qfprom-secctl") &&
        quirks_enabled("qfprom-secctl-trace-pc")) {
        qdev_prop_set_bit(dev, "trace-pc", true);
    }
    if (!strcmp(name, "sm8250-qfprom") &&
        quirks_enabled("qfprom-corr-mirror")) {
        qdev_prop_set_bit(dev, "corr-mirror", true);
    }
    object_property_set_str(OBJECT(dev), "ack-name", name, &error_fatal);
    qdev_prop_set_uint64(dev, "ack-base", base);
    sysbus_realize_and_unref(SYS_BUS_DEVICE(dev), &error_fatal);
    sysbus_mmio_map_overlap(SYS_BUS_DEVICE(dev), 0, base, priority);
    return dev;
}

static void sm8250_ack_create(hwaddr base, uint32_t size, const char *name,
                              uint32_t ones, bool is_prng)
{
    sm8250_ack_create_prio(base, size, name, ones, is_prng, 0);
}

static void sm8250_smmu_ack_create(hwaddr base, const char *name)
{
    DeviceState *dev = qdev_new(TYPE_SM8250_ACK);

    qdev_prop_set_uint32(dev, "size", 0x10000);
    qdev_prop_set_bit(dev, "smmu-idr", true);
    object_property_set_str(OBJECT(dev), "ack-name", name, &error_fatal);
    qdev_prop_set_uint64(dev, "ack-base", base);
    sysbus_realize_and_unref(SYS_BUS_DEVICE(dev), &error_fatal);
    sysbus_mmio_map(SYS_BUS_DEVICE(dev), 0, base);
}

/*
 * TZ xPU window: 0x3000 (IDR +0x3ec, bitmap +0x830/+0x900,
 * region regs +0x1000) at priority 2 so it wins over the
 * subsystem stub sharing the base (TLMM, MDSS, IPA, ...).
 */
static void sm8250_xpu_create(hwaddr base)
{
    DeviceState *dev = qdev_new(TYPE_SM8250_ACK);
    /*
     * TLMM xPUs program regions to index 205 and the
     * 0x2f0000 xPU to index 199, at +0x1000+region*0x80:
     * both need a 256 max-region IDR and a window covering
     * the region regs, past the generic 64/0x3000.
     */
    bool many = base == 0x0f000000 || base == 0x0f400000 ||
                base == 0x0f800000 || base == 0x002f0000;

    qdev_prop_set_uint32(dev, "size", many ? 0x8000 : 0x3000);
    qdev_prop_set_uint32(dev, "xpu-regions", many ? 256 : 64);
    {
        /*
         * Instances whose TZ region table contains a
         * mode-3 entry (flags 0x21) need IDR+0x3f0[1:0]
         * >= 2 or TZ region programming returns error 7
         * (see ack_read): id 58 at 0x962e000 (entry 21
         * group 4), id 34 at 0x1524000, id 18 at
         * 0x2f0000.  Determined from the dumped tables;
         * exact silicon values unverified.
         */
        static const hwaddr mode3[] = {
            0x0962e000, 0x01524000, 0x002f0000,
        };
        int j;

        for (j = 0; j < ARRAY_SIZE(mode3); j++) {
            if (base == mode3[j]) {
                qdev_prop_set_uint32(dev, "xpu-mode", 2);
            }
        }
    }
    {
        /* Region-table entry size follows IDR type: type 2
         * groups 32-byte entries, other types 16-byte.
         * Determined per instance by simulating TZ grouping
         * (0x1c0c4f38/0x1c0c50e0) over the dumped region
         * tables: these only group cleanly as 16-byte,
         * the rest as 32-byte (16-byte grouping hits VMID
         * masks TZ has not registered and panics in
         * 0x1c0bc704).  The QUPV3 instances at 0x800000
         * and 0x900000 are type 1 by TZ QUPV3 AC init
         * (0x1c081c74): with a type-2 ctx its range
         * check 0x1c0c3758 rejects the QUP ranges
         * 0x804000..0x805000 and 0x904000..0x905000
         * (error 119), while 0xa00000 above already
         * passes as type 1.  TLMM 0xf400000 is type 1
         * by the same check on 0xf518000..0xf519000,
         * the last QUPV3 range to fail; with it the
         * whole TZ post-xPU init sequence completes.
         * Exact silicon types unverified. */
        static const hwaddr type1[] = {
            0x0f800000, 0x0ac65000, 0x00a00000, 0x0061a000,
            0x002f0000, 0x001f00000, 0x00900000, 0x00800000,
            0x0f400000,
            /* id 1 at 0x1dc1000: BAM pipe AC assignment
             * (0x1c088844 -> 0x1c0c551c) rejects a type-2
             * ctx for this instance (error 0x70007e in
             * xPU init) once cryptobam caps read nonzero
             * and the assignment path runs at all. */
            0x01dc1000,
        };
        int j;

        qdev_prop_set_uint32(dev, "xpu-type", 2);
        for (j = 0; j < ARRAY_SIZE(type1); j++) {
            if (base == type1[j]) {
                qdev_prop_set_uint32(dev, "xpu-type", 1);
            }
        }
    }
    qdev_prop_set_bit(dev, "smmu-idr", true);
    qdev_prop_set_bit(dev, "xpu", true);
    qdev_prop_set_bit(dev, "tlmm-xpu", base == SM8250_TLMM_BASE);
    object_property_set_str(OBJECT(dev), "ack-name",
                            g_strdup_printf("sm8250-xpu@0x%" HWADDR_PRIx,
                                            base),
                            &error_fatal);
    sysbus_realize_and_unref(SYS_BUS_DEVICE(dev), &error_fatal);
    sysbus_mmio_map_overlap(SYS_BUS_DEVICE(dev), 0, base, 2);
}

static const char *sm8250_cpu_type(int index)
{
    static bool warned;

    if (index < SM8250_NUM_LITTLE_CPUS) {
        return ARM_CPU_TYPE_NAME("cortex-a55");
    }
    /*
     * Kryo 585 Gold/Prime are Cortex-A77 derivatives, but this
     * QEMU has no cortex-a77 model.  Use it if a future QEMU
     * grows one; until then cortex-a76 is the closest model
     * (ARMv8.2, LSE atomics) and the ID registers will differ
     * from real Kryo 585 silicon.
     */
    if (object_class_by_name(ARM_CPU_TYPE_NAME("cortex-a77"))) {
        return ARM_CPU_TYPE_NAME("cortex-a77");
    }
    if (!warned) {
        warned = true;
        warn_report("sm8250: no cortex-a77 CPU model in this QEMU; "
                    "modelling Kryo 585 Gold/Prime cores as cortex-a76");
    }
    return ARM_CPU_TYPE_NAME("cortex-a76");
}

static void sm8250_init(Object *obj)
{
    Sm8250State *s = SM8250(obj);

    object_initialize_child(obj, "gic", &s->gic, gicv3_class_name());
}

/*
 * RAM-backed plain ack windows, behind ack-ram-* quirks
 * (slowhost preset only).  A plain window's whole model is
 * the catch-all sparse regfile: writes stick, unwritten
 * reads 0.  Backing it with RAM keeps those semantics and
 * removes the MMIO trap per access under icount; the
 * guest-visible differences are 8-byte/atomic access and
 * executability, which is why this is a labelled quirk and
 * not the default.  Priority -1: named ack windows, real
 * models and unimplemented stubs (priority >= 0) win over
 * the RAM, the catch-all (-1000) loses to it.  No
 * modelled catch-all page (GMU, CPAS, display RSC,
 * TSENS) lies in a RAM range, so specials keep their
 * device.
 * Reset clears the RAM like ack reset clears the sparse
 * file, so a guest warm reset sees reset state.
 */
typedef struct Sm8250AckRamWindow {
    hwaddr base;
    hwaddr size;
    const char *quirk;
    const char *evidence;
} Sm8250AckRamWindow;

static const Sm8250AckRamWindow sm8250_ack_ram_windows[] = {
    /* DT devfreq-l3 0x18590000/0x18590100/0x18590320 +
     * cpufreq-hw EPSS 0x18591000/0x18592000/0x18593000;
     * profile hot read 0x185913c8, 1.1M reads. */
    { 0x18590000, 0x4000, "ack-ram-cpufreq-hw",
      "devfreq-l3/cpufreq-hw-epss, DT regs" },
    /* Profile cluster 0x1c873f7c..0x1c873fb0, ~361k reads
     * each; no DT node, identity unverified, plain
     * regfile today.  One page, evidence-bound. */
    { 0x1c873000, 0x1000, "ack-ram-1c873000",
      "profile cluster, no DT node" },
    /* Plain catch-all above 0x18000000: profile hot
     * clusters land here (0x185913c8, 0x1c873f7c,
     * 0x1caacf7c across boots), no modelled pages in
     * range.  RAM-backing the low catch-all instead
     * stalled the stock kernel at guest t=35.5 in
     * initcalls (measured); the low range stays a
     * device with the fast path. */
    { 0x18000000, 0x18590000 - 0x18000000,
      "ack-ram-catchall", "plain, profile clusters" },
    { 0x18594000, 0x1c873000 - 0x18594000,
      "ack-ram-catchall", "plain, profile clusters" },
    { 0x1c874000, 0x20000000 - 0x1c874000,
      "ack-ram-catchall", "plain, profile clusters" },
};

static void sm8250_ack_ram_reset(void *opaque)
{
    Sm8250State *s = opaque;
    unsigned i;

    for (i = 0; i < s->ack_ram_count; i++) {
        memset(memory_region_get_ram_ptr(&s->ack_ram[i]), 0,
               memory_region_size(&s->ack_ram[i]));
    }
}

static void sm8250_ack_ram_create(Sm8250State *s)
{
    unsigned i;

    for (i = 0; i < ARRAY_SIZE(sm8250_ack_ram_windows); i++) {
        const Sm8250AckRamWindow *w =
            &sm8250_ack_ram_windows[i];
        MemoryRegion *mr;
        char *name;

        if (!quirks_enabled(w->quirk)) {
            continue;
        }
        mr = &s->ack_ram[s->ack_ram_count++];
        name = g_strdup_printf("sm8250-ack-ram-%#" HWADDR_PRIx,
                               w->base);
        memory_region_init_ram(mr, OBJECT(s), name, w->size,
                               &error_fatal);
        g_free(name);
        memory_region_add_subregion_overlap(get_system_memory(),
                                            w->base, mr, -1);
    }
    if (s->ack_ram_count) {
        qemu_register_reset(sm8250_ack_ram_reset, s);
    }
}

/*
 * APSS timer RAM batching, behind apss-timer-ram-batch
 * (slowhost preset only).  Stage 87b profile: apss-clk
 * timer reads 10.25M, the dominant device after ack RAM
 * ranges; each poll traps out of its TB under icount.
 * RAM-back the three timer frame pages (0x17c21000 SBL1
 * delay, 0x17c23000 paired count reads, 0x17c25000 TZ
 * delay) at priority 1 over the
 * apss-clk ack window and batch-update count (+0) and
 * CNTFRQ (+0x10) from a host timer every 50 us; polls
 * become RAM reads.  Page prefill keeps ack semantics:
 * every word ones=0xc0000000 (clock lock bits), CNTFRQ
 * exact (dilation-aware), count ones|count.  Guest
 * writes stick except count/CNTFRQ, which the updater
 * owns -- same read-only effect as ack_read specials.
 * Guest-visible differences: count granularity 50 us
 * host (was per-read), 8-byte/atomic access,
 * executability.  Labelled quirk, not default.
 */
#define SM8250_TIMER_BATCH_NS (50 * 1000)

static void sm8250_timer_ram_fill(Sm8250State *s)
{
    unsigned i, w;

    for (i = 0; i < ARRAY_SIZE(s->timer_ram); i++) {
        uint32_t *page = memory_region_get_ram_ptr(
            &s->timer_ram[i]);

        for (w = 0; w < 0x1000 / 4; w++) {
            page[w] = 0xc0000000U;
        }
        page[0] = 0xc0000000U | sm8250_timer_count();
        page[0x10 / 4] = sm8250_cntfrq();
    }
}

static void sm8250_timer_batch_cb(void *opaque)
{
    Sm8250State *s = opaque;
    unsigned i;

    for (i = 0; i < ARRAY_SIZE(s->timer_ram); i++) {
        uint32_t *page = memory_region_get_ram_ptr(
            &s->timer_ram[i]);

        page[0] = 0xc0000000U | sm8250_timer_count();
        page[0x10 / 4] = sm8250_cntfrq();
    }
    timer_mod(s->timer_batch,
              qemu_clock_get_ns(QEMU_CLOCK_HOST) +
              SM8250_TIMER_BATCH_NS);
}

static void sm8250_timer_ram_reset(void *opaque)
{
    sm8250_timer_ram_fill(opaque);
}

static void sm8250_timer_ram_create(Sm8250State *s)
{
    static const hwaddr frames[] = { 0x17c21000, 0x17c23000, 0x17c25000 };
    unsigned i;

    if (!quirks_enabled("apss-timer-ram-batch")) {
        return;
    }
    for (i = 0; i < ARRAY_SIZE(frames); i++) {
        g_autofree char *name = g_strdup_printf(
            "sm8250-apss-timer-ram-%#" HWADDR_PRIx, frames[i]);

        memory_region_init_ram(&s->timer_ram[i], OBJECT(s),
                               name, 0x1000, &error_fatal);
        memory_region_add_subregion_overlap(
            get_system_memory(), frames[i],
            &s->timer_ram[i], 1);
    }
    sm8250_timer_ram_fill(s);
    qemu_register_reset(sm8250_timer_ram_reset, s);
    s->timer_batch = timer_new_ns(QEMU_CLOCK_HOST,
                                  sm8250_timer_batch_cb, s);
    timer_mod(s->timer_batch,
              qemu_clock_get_ns(QEMU_CLOCK_HOST) +
              SM8250_TIMER_BATCH_NS);
}

static void sm8250_realize(DeviceState *dev, Error **errp)
{
    MachineState *ms = MACHINE(qdev_get_machine());
    Sm8250State *s = SM8250(dev);
    DeviceState *gicdev = DEVICE(&s->gic);
    int i;

    if (ms->smp.cpus > SM8250_NUM_CPUS) {
        error_setg(errp, "sm8250: at most %d CPUs supported (%d requested)",
                   SM8250_NUM_CPUS, ms->smp.cpus);
        return;
    }

    /* CPUs: heterogeneous, Aff1 = core index, single DT cluster. */
    for (i = 0; i < ms->smp.cpus; i++) {
        g_autofree char *name = g_strdup_printf("cpu%d", i);

        object_initialize_child(OBJECT(dev), name, &s->cpu[i],
                                sm8250_cpu_type(i));
        object_property_set_int(OBJECT(&s->cpu[i]), "mp-affinity",
                                (uint64_t)i << 8, &error_abort);
        /*
         * Architected timer runs at 19.2 MHz on SM8250.
         * virtual-time-dilation quirk (stage 85) halves
         * CNTFRQ so guest monotonic time runs at half
         * rate on slow hosts; labelled, guest-visible,
         * stock timeouts themselves are never patched.
         */
        object_property_set_int(OBJECT(&s->cpu[i]), "cntfrq",
                                sm8250_cntfrq(), &error_abort);
        if (object_property_find(OBJECT(&s->cpu[i]), "reset-cbar")) {
            object_property_set_int(OBJECT(&s->cpu[i]), "reset-cbar",
                                    SM8250_GIC_DIST_BASE, &error_abort);
        }
        /*
         * Stub boot chain: no guest EL3 (QEMU PSCI over SMC
         * replaces PBL/TZ) and, by default, no EL2 (no QHEE
         * hyp), so the kernel is entered at Non-secure EL1
         * exactly as ABL would hand over on hardware.
         */
        if (object_property_find(OBJECT(&s->cpu[i]), "has_el3")) {
            object_property_set_bool(OBJECT(&s->cpu[i]), "has_el3",
                                     s->secure, &error_abort);
        }
        if (object_property_find(OBJECT(&s->cpu[i]), "has_el2")) {
            object_property_set_bool(OBJECT(&s->cpu[i]), "has_el2",
                                     s->secure || s->guest_el2,
                                     &error_abort);
        }
        if (s->secure && i > 0) {
            /* Firmware (XBL/TZ) releases secondaries, as on HW. */
            object_property_set_bool(OBJECT(&s->cpu[i]),
                                     "start-powered-off", true,
                                     &error_abort);
        }
        if (!qdev_realize(DEVICE(&s->cpu[i]), NULL, errp)) {
            return;
        }
    }

    /* GICv3 */
    {
        SysBusDevice *gicsbd = SYS_BUS_DEVICE(&s->gic);
        QList *redist_region_count = qlist_new();

        qdev_prop_set_uint32(gicdev, "num-cpu", ms->smp.cpus);
        qdev_prop_set_uint32(gicdev, "num-irq", SM8250_NUM_IRQS);
        /* Security extensions only for the stock chain. */
        qdev_prop_set_bit(gicdev, "has-security-extensions", s->secure);
        qlist_append_int(redist_region_count, ms->smp.cpus);
        qdev_prop_set_array(gicdev, "redist-region-count",
                            redist_region_count);
        object_property_set_link(OBJECT(&s->gic), "sysmem",
                                 OBJECT(get_system_memory()), &error_fatal);
        if (!sysbus_realize(gicsbd, errp)) {
            return;
        }
        sysbus_mmio_map(gicsbd, 0, SM8250_GIC_DIST_BASE);
        sysbus_mmio_map(gicsbd, 1, SM8250_GIC_REDIST_BASE);

        for (i = 0; i < SM8250_NUM_SPIS; i++) {
            s->spi[i] = qdev_get_gpio_in(gicdev, i);
        }

        for (i = 0; i < ms->smp.cpus; i++) {
            DeviceState *cpudev = DEVICE(&s->cpu[i]);
            int intidbase = SM8250_NUM_SPIS + i * GIC_INTERNAL;
            static const int timer_irqs[] = {
                [GTIMER_PHYS] = ARCH_TIMER_NS_EL1_IRQ,
                [GTIMER_VIRT] = ARCH_TIMER_VIRT_IRQ,
                [GTIMER_HYP]  = ARCH_TIMER_NS_EL2_IRQ,
                [GTIMER_SEC]  = ARCH_TIMER_S_EL1_IRQ,
            };
            int j;

            for (j = 0; j < ARRAY_SIZE(timer_irqs); j++) {
                qdev_connect_gpio_out(cpudev, j,
                                      qdev_get_gpio_in(gicdev,
                                                       intidbase +
                                                       timer_irqs[j]));
            }
            qdev_connect_gpio_out_named(cpudev,
                                        "gicv3-maintenance-interrupt", 0,
                                        qdev_get_gpio_in(gicdev, intidbase +
                                                         ARCH_GIC_MAINT_IRQ));
            qdev_connect_gpio_out_named(cpudev, "pmu-interrupt", 0,
                                        qdev_get_gpio_in(gicdev, intidbase +
                                                         VIRTUAL_PMU_IRQ));
            sysbus_connect_irq(gicsbd, i,
                               qdev_get_gpio_in(cpudev, ARM_CPU_IRQ));
            sysbus_connect_irq(gicsbd, i + ms->smp.cpus,
                               qdev_get_gpio_in(cpudev, ARM_CPU_FIQ));
            sysbus_connect_irq(gicsbd, i + 2 * ms->smp.cpus,
                               qdev_get_gpio_in(cpudev, ARM_CPU_VIRQ));
            sysbus_connect_irq(gicsbd, i + 3 * ms->smp.cpus,
                               qdev_get_gpio_in(cpudev, ARM_CPU_VFIQ));
        }
    }

    /*
     * UFS host controller (the boot device), provided by the
     * sysbus-ufs device.  Users attach LUNs with
     * "-device ufs-lu,bus=ufs0,...".  If built without it, fall
     * back to a stub so the machine still runs kernel-only
     * experiments.
     */
    {
        DeviceState *ufs = qdev_new("sysbus-ufs");

        ufs->id = g_strdup("ufs0");
        /*
         * Kona UFS controller identity (Samsung 4.19
         * ufs-qcom.c/h): HW_VERSION major 3 (v3.0.0+ clock
         * gating/SVS2 caps, AH8_CFG added in 3.0.0; minor/step
         * unverified) and HCI version 2.1 (UFS 3.1 era; the
         * generic QEMU 4.1 value 0x410 made the stock kernel
         * log "invalid UFS version 0x410", and HW_VERSION
         * reading 0 made it claim the ICE window as
         * dev_ref_clk_ctrl so crypto init failed -16).
         */
        if (quirks_enabled("ufs-rpmb-wlun")) {
            qdev_prop_set_bit(ufs, "rpmb", true);
        }
        qdev_prop_set_uint32(ufs, "hci-version", 0x210);
        qdev_prop_set_uint32(ufs, "qcom-hw-version", 3U << 28);
        if (s->secure) {
            /* PBL stub: boot ROM left UFS enabled (see ufs.c). */
            qdev_prop_set_bit(ufs, "pre-enabled", true);
            /*
             * Stock firmware polls IS.UTRCS against a host-time
             * timer; complete requests before the doorbell write
             * returns so host scheduling cannot time it out
             * (see ufs_wait_sync_completion()).
             */
            qdev_prop_set_bit(ufs, "sync-completion", true);
        }
        sysbus_realize_and_unref(SYS_BUS_DEVICE(ufs), &error_fatal);
        sysbus_mmio_map(SYS_BUS_DEVICE(ufs), 0, SM8250_UFS_BASE);
        sysbus_connect_irq(SYS_BUS_DEVICE(ufs), 0, s->spi[SM8250_UFS_SPI]);
    }

    /*
     * QEMU-only development transports (see sm8250.h): virtio-mmio
     * slots for console/block/net fallback while the real GENI
     * UART, DWC3 and PCIe blocks are stubs, plus a PL011 so
     * earlycon works before virtio probes.  None of this exists
     * on SM8250 hardware.
     */
    for (i = 0; i < SM8250_VIRTIO_MMIO_COUNT; i++) {
        sysbus_create_simple(TYPE_VIRTIO_MMIO,
                             SM8250_VIRTIO_MMIO_BASE +
                             i * SM8250_VIRTIO_MMIO_STRIDE,
                             s->spi[SM8250_VIRTIO_MMIO_SPI + i]);
    }
    {
        DeviceState *uart = qdev_new(TYPE_PL011);

        qdev_prop_set_chr(uart, "chardev", serial_hd(0));
        sysbus_realize_and_unref(SYS_BUS_DEVICE(uart), &error_fatal);
        sysbus_mmio_map(SYS_BUS_DEVICE(uart), 0, SM8250_PL011_BASE);
        sysbus_connect_irq(SYS_BUS_DEVICE(uart), 0,
                           s->spi[SM8250_PL011_SPI]);
    }

    /*
     * GENI UART console SE (serial0, qup_uart@988000, SPI
     * 603): real SoC block, unconditional (quirks=none too).
     * Second -serial is its chardev; the first stays PL011.
     */
    {
        DeviceState *uart = qdev_new(TYPE_SM8250_GENI_UART);

        qdev_prop_set_chr(uart, "chardev", serial_hd(1));
        sysbus_realize_and_unref(SYS_BUS_DEVICE(uart), &error_fatal);
        sysbus_mmio_map_overlap(SYS_BUS_DEVICE(uart), 0,
                                SM8250_GENI_UART_BASE, 1);
        sysbus_connect_irq(SYS_BUS_DEVICE(uart), 0,
                           s->spi[SM8250_GENI_UART_SPI]);
    }

    /* On-chip SRAM (XBL/TZ load window) + TZ secure memory. */
    memory_region_init_ram(&s->sram, OBJECT(dev), "sm8250-sram",
                           SM8250_SRAM_SIZE, &error_fatal);
    memory_region_add_subregion(get_system_memory(), SM8250_SRAM_BASE,
                                &s->sram);
    memory_region_init_ram(&s->tz_ram, OBJECT(dev), "sm8250-tz-ram",
                           SM8250_TZ_RAM_SIZE, &error_fatal);
    memory_region_add_subregion(get_system_memory(), SM8250_TZ_RAM_BASE,
                                &s->tz_ram);
    /* SBL1 heap window (DCB buffers); see sm8250.h. */
    memory_region_init_ram(&s->sbl1_heap, OBJECT(dev),
                           "sm8250-sbl1-heap",
                           SM8250_SBL1_HEAP_SIZE, &error_fatal);
    memory_region_add_subregion(get_system_memory(),
                                SM8250_SBL1_HEAP_BASE, &s->sbl1_heap);


    /*
     * Catch-all ACK over the low SoC MMIO space at overlap
     * priority -1000: unmodelled blocks log and read as 0 instead
     * of external-aborting the stock chain.  Real models and the
     * named ACK blocks below (priority 0) win over it.  Promote
     * a block out of the catch-all when a stage polls a status
     * bit in it; the log is the spec.
     */
    {
        DeviceState *dev = sm8250_ack_create_prio(
            0x00000000, 0x20000000, "sm8250-mmio-ack", 0, false, -1000);

        /* Display RSC completion, SPI 129 (see ack_write). */
        sysbus_connect_irq(SYS_BUS_DEVICE(dev), 0, s->spi[129]);
    }
    sm8250_ack_ram_create(s);
    sm8250_timer_ram_create(s);

    /* Blocks the stock chain polls: ACK models (see above). */
    sm8250_ack_create_prio(0x00791000, 0x1000, "sm8250-prng", 0, true, 1);
    /* SBL1 uses the second PRNG instance at 0x793000. */
    sm8250_ack_create_prio(0x00793000, 0x1000, "sm8250-prng2", 0, true, 1);
    /* QFPROM: fuse reads return 0 (unfused/dev) for now. */
    sm8250_ack_create(0x00780000, 0x5000, "sm8250-qfprom", 0, false);
    /*
     * QFPROM security control at +0x6000 (downstream qfprom
     * reg 0x780000/0x7000; kernel qfprom security space:
     * version +0, blow timer +0x3c, accel +0x44, status
     * +0x48) sits outside the ack window above and reads 0
     * via the catchall, with no PC attribution.  Only under
     * the trace quirk: a named ack there (regfile, writes
     * stick like catchall sparse) so every access logs PC
     * and secure attr.  Absent by default, so vmstate and
     * guest-visible state are unchanged without the quirk.
     */
    if (quirks_enabled("qfprom-secctl-trace-pc")) {
        sm8250_ack_create(0x00786000, 0x1000,
                          "sm8250-qfprom-secctl", 0, false);
    }
    /* TCSR/misc window XBL_SEC probes at 0x1fc2000/0x1fc4000. */
    sm8250_ack_create(0x01fc0000, 0x10000, "sm8250-tcsr", 0, false);
    /* UFS PHY: SBL1 programs init table, polls +0xd80 ready bit0. */
    sm8250_ack_create(0x01d87000, 0xe00, "sm8250-ufs-phy", 1U, false);
    /* UFS ICE ack is created last, see below. */
    /*
     * GCC: XBL_SEC clock init polls bit31 (PLL lock) at
     * 0x189004 only; SBL1 clock enable polls bit30 at the GCC
     * base and branch enable polls bit31 clear at CBCRs such
     * as 0x1710004, so bit31 must not read as always set.
     * Register file preserves the rest of each RMW.
     */
    {
        DeviceState *dev = qdev_new(TYPE_SM8250_ACK);

        qdev_prop_set_uint32(dev, "size", 0x1f0000);
        qdev_prop_set_uint32(dev, "ones", 0);
        qdev_prop_set_bit(dev, "self-clear-bit0", true);
        qdev_prop_set_bit(dev, "gcc", true);
        qdev_prop_set_bit(dev, "trace-first", true);
        object_property_set_str(OBJECT(dev), "ack-name",
                                "sm8250-gcc", &error_fatal);
        sysbus_realize_and_unref(SYS_BUS_DEVICE(dev), &error_fatal);
        sysbus_mmio_map(SYS_BUS_DEVICE(dev), 0, 0x00100000);
    }
    /*
     * QUPV3 wrappers (qupv3_0@9c0000 in stock DT, wrapper
     * for i2c@980000 SE0; 0x8c0000/0xac0000 siblings):
     * register file + first-touch trace.  Stage 108: kernel
     * never touches GENI SE0, so wrapper/clock/pinctrl
     * probe deferral is the gate; unimplemented stubs only
     * logged under LOG_UNIMP, which the runner leaves off.
     */
    {
        static const struct { hwaddr base; const char *name; }
        qupv3[] = {
            { 0x008c0000, "sm8250-qupv3-2" },
            { 0x009c0000, "sm8250-qupv3-0" },
            { 0x00ac0000, "sm8250-qupv3-1" },
        };
        int i;

        for (i = 0; i < ARRAY_SIZE(qupv3); i++) {
            DeviceState *qdev = qdev_new(TYPE_SM8250_ACK);

            qdev_prop_set_uint32(qdev, "size", 0x2000);
            qdev_prop_set_bit(qdev, "trace-first", true);
            object_property_set_str(OBJECT(qdev), "ack-name",
                                    qupv3[i].name, &error_fatal);
            qdev_prop_set_uint64(qdev, "ack-base", qupv3[i].base);
            sysbus_realize_and_unref(SYS_BUS_DEVICE(qdev),
                                     &error_fatal);
            sysbus_mmio_map_overlap(SYS_BUS_DEVICE(qdev), 0,
                                    qupv3[i].base, 0);
        }
    }
    /*
     * 0x09080010: XBL_SEC writes 0xf and requires readback of
     * the low nibble (LLCC/config enable); register file only.
     */
    sm8250_ack_create(0x09080000, 0x10000, "sm8250-cfg-0908", 0, false);
    /*
     * DDRSS/DSF window: control at 0x09050000, DSF shared
     * struct at 0x09060000.  QEMU RAM is already trained DDR,
     * so training polls/mailbox complete immediately (see
     * ack_read specials); struct writes stick in the regfile.
     */
    sm8250_ack_create(0x09050000, 0x20000, "sm8250-ddrss", 0, false);
    /*
     * LLCC/system-cache status windows SBL1 polls bit7 at
     * 0xff1044 and 0x88e7044 during clock/cache init.
     */
    sm8250_ack_create(0x00ff0000, 0x10000, "sm8250-llcc0",
                      0x80U, false);
    /*
     * LLCC broadcast window: DDR init writes trigger bit0 at
     * 0x09670020 + n*0x1000 and polls it clear; self-clearing
     * trigger, rest of the window is a register file.
     */
    {
        DeviceState *dev = qdev_new(TYPE_SM8250_ACK);

        qdev_prop_set_uint32(dev, "size", 0x200000);
        qdev_prop_set_bit(dev, "self-clear-bit0", true);
        object_property_set_str(OBJECT(dev), "ack-name",
                                "sm8250-llcc-broadcast", &error_fatal);
        sysbus_realize_and_unref(SYS_BUS_DEVICE(dev), &error_fatal);
        sysbus_mmio_map(SYS_BUS_DEVICE(dev), 0, 0x09600000);
    }
    /*
     * LLCC instances proper: DDR init writes a command at
     * instance+0x5800, trigger bit0 at +0x5804 (observed
     * instance 0x093f0000) and polls it clear.
     */
    {
        DeviceState *dev = qdev_new(TYPE_SM8250_ACK);

        qdev_prop_set_uint32(dev, "size", 0x200000);
        qdev_prop_set_bit(dev, "self-clear-bit0", true);
        object_property_set_str(OBJECT(dev), "ack-name",
                                "sm8250-llcc", &error_fatal);
        sysbus_realize_and_unref(SYS_BUS_DEVICE(dev), &error_fatal);
        sysbus_mmio_map(SYS_BUS_DEVICE(dev), 0, 0x09200000);
    }
    /*
     * LLCC icbcfg address-map copies TZ reads at
     * 0x09248080 + n*0x80000 (devcfg icbcfg_info); created
     * after the LLCC window so they win.  See ack_read.
     */
    for (i = 0; i < 4; i++) {
        sm8250_ack_create(0x09248080 + i * 0x80000, 0x100,
                          "sm8250-llcc-icbcfg", 0, false);
    }
    /* Secure watchdog TZ programs after icbcfg; see ack_read. */
    sm8250_ack_create(0x0c230000, 0x1000, "sm8250-sec-watchdog",
                      0, false);
    /* SoC reset trigger; see ack_write. */
    sm8250_ack_create(0x0c264000, 0x1000, "sm8250-reset",
                      0, false);
    /* APCS reset-status; presets in ack_apply_presets. */
    sm8250_ack_create(0x0c2f0000, 0x1000, "sm8250-apcs",
                      0, false);
    /* TCSR scratch word 0x01fd3000; retained across warm
     * reset (see ack_reset), bit4 = warm-resume/sec-data
     * done flag SBL1/TZ exchange. */
    sm8250_ack_create(0x01fd3000, 0x1000,
                      "sm8250-tcsr-scratch", 0, false);
    /*
     * AOP QMP message RAM at 0x0c300000: TZ RPMH init
     * (0x1c0a63a0) finishes by polling the low word at
     * 0x0c300000 + [0x0c3f0000] for the AOP-ready magic
     * 0xa0c00c1e, with udelay(1) between reads.  SBL1
     * loads aop.mbn but the AOP CPU is not emulated, so
     * no firmware writes the magic; report it present
     * (AOP already up, like the Pimem done bit).  The
     * offset register reads 0 in the catch-all, as
     * observed; whether it is 0 on hardware is
     * unverified.  Rest of the RAM is a plain regfile
     * for QMP messages.
     */
    sm8250_ack_create(0x0c300000, 0x10000, "sm8250-aop-qmp",
                      0, false);
    /*
     * AOP shared mailbox at 0x0c3f0000: +0 is the QMP
     * offset TZ adds to 0x0c300000, +0xc the DALCFG blob
     * pointer TZ DAL init reads (see r8q_aop_dalcfg_build).
     * Rest is a plain regfile.
     */
    sm8250_ack_create(0x0c3f0000, 0x1000, "sm8250-aop-shared",
                      0, false);
    /* GPUCC: TZ polls CBCR CLK_OFF at +0x100c/+0x106c; see ack_read. */
    sm8250_ack_create(0x03d90000, 0x9000, "sm8250-gpucc",
                      0, false);
    /* DISPCC: DXE polls CBCR CLK_OFF at +0x3000; see ack_read. */
    sm8250_ack_create(0x0af00000, 0x20000, "sm8250-dispcc",
                      0, false);
    /* CAMCC/VIDEOCC/NPUCC branch CBCRs; see ack_read. */
    sm8250_ack_create(0x0ad00000, 0x10000, "sm8250-camcc",
                      0, false);
    sm8250_ack_create(0x0abf0000, 0x10000, "sm8250-videocc",
                      0, false);
    sm8250_ack_create(0x09980000, 0x10000, "sm8250-npucc",
                      0, false);
    /* Camera CPAS top version identity is keyed by
     * absolute address in the catch-all (see ack_read);
     * no new ack device, snapshot vmstate compat. */
    /*
     * APSS PDC at 0x0b200000: TZ programs the apss LPM
     * sequences here after RPMH init (allocator capacity
     * at +0x1008, packed bytes at +0x200000; see
     * ack_read).  Covers the OS DRV window at +0x20000
     * (0x0b220000, Linux qcom-pdc) as plain regfile.
     */
    sm8250_ack_create(0x0b200000, 0x220000, "sm8250-apss-pdc",
                      0, false);
    /* 0x88e7044 is inside the 0x88de000 SMMU ACK window. */
    /*
     * 0x3c00000 window: SBL1 polls bit31 at base and bit0 at
     * +0x8028 during clock/cache init.
     */
    sm8250_ack_create(0x03c00000, 0x100000, "sm8250-3c00",
                      0x80000001U, false);
    /*
     * Crypto/QCE window at 0xa90000: SBL1 reads available
     * FIFO space from bits14.. at +0xe24; report plenty.
     */
    sm8250_ack_create(0x00a90000, 0x10000, "sm8250-qce",
                      0x003f0000U, false);
    /*
     * Cryptobam at 0x01dc4000 (TZ CE1 platform BAM base,
     * devcfg bam_tgt_config node; CE at 0x01dfa000):
     * ACK register file plus revision/caps above.
     * Window spans BAM plus CE at +0x36000: TZ pipe
     * init 0x1c088114 programs pipe
     * registers at +0x13000 + pipe * 0x1000 and checks
     * ctrl bit1 readback, so a 64 KiB window left pipe
     * alloc failing (HWCE init 0x300002).  Descriptor
     * DMA semantics land when TZ hash submission is
     * observed polling them.
     */
    /* Priority 1: the 0x01dc1000 SMMU ACK window (64 KiB,
     * created later) would otherwise shadow the BAM. */
    sm8250_ack_create_prio(0x01dc4000, 0x40000, "sm8250-cryptobam",
                           0, false, 1);
    /*
     * Pimem block at 0x00610000: XBL_SEC Pimem init programs
     * key registers (+0x04/+0x14, second bank +0x1000c),
     * ctrl +0x78, status +0x98 (see ack_write completion).
     * Promoted out of the catch-all; ones=0 because status
     * bit0 must read clear (busy) before the command.
     */
    sm8250_ack_create(0x00610000, 0x20000, "sm8250-pimem",
                      0, false);
    /*
     * SPMI arbiter/APID/EE: XBL_SEC SMC handler programs APID
     * ownership for all PIDs, then issues an EE command at
     * +0x1ff80 and polls status at +0x1ff88.  Accept-and-
     * complete: register files, EE status reads done (bit0).
     * No PMIC register semantics yet.
     */
    {
        DeviceState *dev = qdev_new(TYPE_SM8250_ACK);

        qdev_prop_set_uint32(dev, "size", 0x1100);
        qdev_prop_set_bit(dev, "spmi-arbiter", true);
        object_property_set_str(OBJECT(dev), "ack-name",
                                "sm8250-spmi-arbiter", &error_fatal);
        sysbus_realize_and_unref(SYS_BUS_DEVICE(dev), &error_fatal);
        sysbus_mmio_map(SYS_BUS_DEVICE(dev), 0, 0x0c440000);
    }
    /*
     * APID window also carries SBL1 SPMI write channels at
     * +channel*0x10000: command +0, status +8 (bit0 = done,
     * bits1..3 = errors), data +0x10/+0x14.  Read channels
     * live in the EE window below with the same layout at
     * +channel*0x80.  ones=1 makes every status read done.
     */
    {
        DeviceState *dev = qdev_new(TYPE_SM8250_ACK);

        qdev_prop_set_uint32(dev, "size", 0x2000000);
        qdev_prop_set_uint32(dev, "ones", 1U);
        qdev_prop_set_bit(dev, "spmi-apid", true);
        object_property_set_str(OBJECT(dev), "ack-name",
                                "sm8250-spmi-apid", &error_fatal);
        sysbus_realize_and_unref(SYS_BUS_DEVICE(dev), &error_fatal);
        sysbus_mmio_map(SYS_BUS_DEVICE(dev), 0, 0x0c600000);
        sm8250_spmi_apid_dev = dev;
        /* Arbiter parent IRQ: PDC irq1 -> GIC SPI 481. */
        sysbus_connect_irq(SYS_BUS_DEVICE(dev), 0, s->spi[481]);
    }
    {
        DeviceState *dev = qdev_new(TYPE_SM8250_ACK);

        qdev_prop_set_uint32(dev, "size", 0x100000);
        qdev_prop_set_uint32(dev, "ones", 1U);
        qdev_prop_set_bit(dev, "spmi-ee", true);
        object_property_set_str(OBJECT(dev), "ack-name",
                                "sm8250-spmi-ee", &error_fatal);
        sysbus_realize_and_unref(SYS_BUS_DEVICE(dev), &error_fatal);
        sysbus_mmio_map(SYS_BUS_DEVICE(dev), 0, 0x0e600000);
    }
    /*
     * SPMI EE PIC window at 0x0e700000 (EE bitmap words at
     * +ee*0x10000): SPMIDxe interrupt-clear (module
     * +0x2e94, loaded 0x9b359000) reads 16 bitmap words
     * for EE0 and, for each set bit, accesses that APID
     * channel window at 0x0c600000+ch*0x10000+0x104.
     * HYP PMIC access control maps only HLOS-owned APID
     * channels (12-63 observed) into the HLOS stage-2;
     * channels 0-11 belong to another EE and fault.
     * ones=1 here reported APID0 pending and SPMIDxe
     * stage-2 faulted on 0x0c600104 (HYP fatal loop
     * 0x80040f98, ELR 0x9b35bf00).  No SPMI interrupt
     * source is modelled, so the pending bitmap must
     * read truthfully clear: ones=0, register file
     * preserves writes (enable/config) only.
     */
    sm8250_ack_create(0x0e700000, 0xa0000, "sm8250-spmi-ee2",
                      0, false);
    /*
     * APSS/APCS clock window: SBL1 clock enable polls bit30
     * (and bit31) at 0x17c21000 after enabling a GCC branch;
     * read both as locked/on.
     */
    {
        DeviceState *dev = qdev_new(TYPE_SM8250_ACK);

        qdev_prop_set_uint32(dev, "size", 0x20000);
        qdev_prop_set_uint32(dev, "ones", 0xc0000000U);
        qdev_prop_set_bit(dev, "timer", true);
        object_property_set_str(OBJECT(dev), "ack-name",
                                "sm8250-apss-clk", &error_fatal);
        sysbus_realize_and_unref(SYS_BUS_DEVICE(dev), &error_fatal);
        sysbus_mmio_map(SYS_BUS_DEVICE(dev), 0, 0x17c20000);
    }
    /*
     * QTimer count at 0x0c221000: SBL1 udelay() polls it
     * (19.2 MHz); advancing count terminates delays.
     */
    {
        DeviceState *dev = qdev_new(TYPE_SM8250_ACK);

        qdev_prop_set_uint32(dev, "size", 0x10000);
        qdev_prop_set_bit(dev, "timer", true);
        object_property_set_str(OBJECT(dev), "ack-name",
                                "sm8250-qtimer", &error_fatal);
        sysbus_realize_and_unref(SYS_BUS_DEVICE(dev), &error_fatal);
        sysbus_mmio_map(SYS_BUS_DEVICE(dev), 0, 0x0c220000);
    }
    /*
     * APCS clock controller at 0x0c2a0000: PLLs at +0x0000/
     * +0x1000 (lock bits gated on enable, see ack_read),
     * RCGs/branch CBCRs at +0x2000.., misc at +0x3000.
     * Was in the catch-all, so the PLL lock poll never
     * completed.  Self-clearing bit0 like the GCC window:
     * RCG CMD update bit0 (e.g. +0x204c, written by
     * 0x1482cf54) is polled clear with a 1000-iteration
     * timeout whose expiry assert-loops in the branch
     * enable wrapper (0x1482d1b0).
     */
    {
        DeviceState *dev = qdev_new(TYPE_SM8250_ACK);

        qdev_prop_set_uint32(dev, "size", 0x10000);
        qdev_prop_set_bit(dev, "self-clear-bit0", true);
        object_property_set_str(OBJECT(dev), "ack-name",
                                "sm8250-apcs-clk", &error_fatal);
        sysbus_realize_and_unref(SYS_BUS_DEVICE(dev), &error_fatal);
        sysbus_mmio_map(SYS_BUS_DEVICE(dev), 0, 0x0c2a0000);
    }
    /*
     * RPMh RSC at 0x18200000 (TCS windows at +0x80000 etc.):
     * accept-and-complete ACK, see write handler.
     */
    {
        DeviceState *dev = qdev_new(TYPE_SM8250_ACK);

        qdev_prop_set_uint32(dev, "size", 0x100000);
        qdev_prop_set_bit(dev, "rpmh", true);
        object_property_set_str(OBJECT(dev), "ack-name",
                                "sm8250-rpmh", &error_fatal);
        sysbus_realize_and_unref(SYS_BUS_DEVICE(dev), &error_fatal);
        sysbus_mmio_map(SYS_BUS_DEVICE(dev), 0, 0x18200000);
        sysbus_connect_irq(SYS_BUS_DEVICE(dev), 0,
                           s->spi[SM8250_RPMH_SPI - 2]);
        sysbus_connect_irq(SYS_BUS_DEVICE(dev), 1,
                           s->spi[SM8250_RPMH_SPI - 1]);
        sysbus_connect_irq(SYS_BUS_DEVICE(dev), 2,
                           s->spi[SM8250_RPMH_SPI]);
    }
    /*
     * SMMU/xPU blocks XBL_SEC configures from its table
     * (bases observed in stock XBL_SEC, HYJ1): ACK + ID regs.
     */
    {
        static const hwaddr smmu_bases[] = {
            0x01dc1000, 0x0078e000, 0x088de000, 0x00614000, 0x0061c000, 0x01522000,
            0x06086000, 0x0061c000, 0x01522000, 0x0962e000,
            0x090b2000, 0x003fe000, 0x00616000, 0x0eff0000,
            0x01520000, 0x01524000, 0x0c290000, 0x004fe000,
            0x002f0000, 0x001f8000, 0x001f0000,
            0x15000000, 0x01dc0000,
            /* DRAM xPU id 46 (APDP/MSADP segment loads); inside
             * the LLCC window, created after it so it wins. */
            0x0922e000,
        };
        int j;

        for (j = 0; j < ARRAY_SIZE(smmu_bases); j++) {
            sm8250_smmu_ack_create(smmu_bases[j], "sm8250-smmu-ack");
        }
    }

    /*
     * TZ xPU instances (fallback ctx table at TZ
     * 0x1c1792e8, 53 entries id/base/name): TZ decodes
     * type/max-region from IDR at base+0x3ec and programs
     * regions at +0x830/+0x1000 with readback verify.
     * Bases with no window read IDR zero, TZ caches a
     * type-0/max-region-1 ctx, and region programming
     * fails with error 5 (dead-loop 0x70007e, first at
     * id 55 base 0x1db4000).  Exact silicon IDR values
     * are unverified; no xPU enforcement in QEMU.
     */
    {
        /* Sorted ascending so a neighbour 0x2000 up,
         * created later at the same priority, wins at
         * its own IDR/bitmap. */
        static const hwaddr xpu_bases[] = {
            0x0004a000, 0x002f0000, 0x003fe000, 0x004fe000,
            0x00614000, 0x00616000, 0x0061a000, 0x0061c000,
            0x0078e000, 0x00800000, 0x00900000, 0x00a00000,
            0x01020000, 0x010bc000, 0x01520000, 0x01522000,
            0x01524000, 0x01890000, 0x01d94000, 0x01db4000,
            0x01dc1000, 0x01e00000, 0x01f00000, 0x01f80000,
            0x02600000, 0x02bb4000, 0x02bb6000, 0x0327e000,
            0x032be000, 0x03374000, 0x03520000, 0x03c20000,
            0x06086000, 0x088de000, 0x090b0000, 0x090b2000,
            0x090b4000, 0x0922e000, 0x092ae000, 0x0932e000,
            0x093ae000, 0x0962e000, 0x0ac65000, 0x0aec8000,
            0x0c290000, 0x0c430000, 0x0eff0000, 0x0f000000,
            0x0f400000, 0x0f800000, 0x14402000, 0x14404000,
            0x14406000,
        };
        int j;

        for (j = 0; j < ARRAY_SIZE(xpu_bases); j++) {
            sm8250_xpu_create(xpu_bases[j]);
        }
    }

    /*
     * TZ SMMU instances (ctx table at TZ 0x1c15e008: base,
     * stream mapping groups; the 0x17a00000 entry is the
     * GIC, not an SMMU).  4 KiB global window only (SCR,
     * IDR, SMR/S2CR/CBA2R); context banks above fall to
     * the catch-all regfile.  Priority 1 so IDR0 wins
     * over the overlapping xPU ACK at 0x1dc0000.
     */
    {
        static const struct { hwaddr base; uint32_t numsmrg; }
        tz_smmu[] = {
            { 0x01dc0000, 17 }, { 0x009c6000, 48 },
            { 0x00ac6000, 48 }, { 0x008c6000, 48 },
            { 0x06088000, 2 }, { 0x06049000, 2 },
            { 0x0b0c0000, 1 }, { 0x026c6000, 48 },
            { 0x01e30000, 40 }, { 0x028c0000, 1 },
            { 0x088dd000, 1 }, { 0x0327d000, 14 },
            { 0x032bd000, 5 }, { 0x03372000, 4 },
        };
        int j;

        for (j = 0; j < ARRAY_SIZE(tz_smmu); j++) {
            DeviceState *smmu_dev = qdev_new(TYPE_SM8250_ACK);

            qdev_prop_set_uint32(smmu_dev, "size", 0x1000);
            qdev_prop_set_bit(smmu_dev, "tz-smmu", true);
            qdev_prop_set_uint32(smmu_dev, "numsmrg", tz_smmu[j].numsmrg);
            object_property_set_str(OBJECT(smmu_dev), "ack-name",
                                    "sm8250-tz-smmu", &error_fatal);
            qdev_prop_set_uint64(smmu_dev, "ack-base",
                                 tz_smmu[j].base);
            sysbus_realize_and_unref(SYS_BUS_DEVICE(smmu_dev), &error_fatal);
            sysbus_mmio_map_overlap(SYS_BUS_DEVICE(smmu_dev), 0,
                                    tz_smmu[j].base, 1);
        }
    }

    /* Apps SMMU global window for HYP (see ack_read
     * hyp_smmu): priority 1 over the 64 KiB smmu-ack
     * window at the same base. */
    {
        DeviceState *smmu_dev = qdev_new(TYPE_SM8250_ACK);

        qdev_prop_set_uint32(smmu_dev, "size", 0x10000);
        qdev_prop_set_bit(smmu_dev, "smmu-idr", true);
        qdev_prop_set_bit(smmu_dev, "hyp-smmu", true);
        qdev_prop_set_uint32(smmu_dev, "numpagendxb", 6);
        qdev_prop_set_uint32(smmu_dev, "numcb", 96);
        object_property_set_str(OBJECT(smmu_dev), "ack-name",
                                "sm8250-hyp-smmu", &error_fatal);
        sysbus_realize_and_unref(SYS_BUS_DEVICE(smmu_dev), &error_fatal);
        sysbus_mmio_map_overlap(SYS_BUS_DEVICE(smmu_dev), 0,
                                0x15000000, 1);
    }
    /* GPU SMMU (HYP dev table entry 1, base 0x3da0000):
     * NUMCB 8 / NUMPAGENDXB 2 per DT reg+IRQs. */
    {
        DeviceState *smmu_dev = qdev_new(TYPE_SM8250_ACK);

        qdev_prop_set_uint32(smmu_dev, "size", 0x10000);
        qdev_prop_set_bit(smmu_dev, "smmu-idr", true);
        qdev_prop_set_bit(smmu_dev, "hyp-smmu", true);
        qdev_prop_set_uint32(smmu_dev, "numpagendxb", 2);
        qdev_prop_set_uint32(smmu_dev, "numcb", 8);
        object_property_set_str(OBJECT(smmu_dev), "ack-name",
                                "sm8250-hyp-gpu-smmu", &error_fatal);
        sysbus_realize_and_unref(SYS_BUS_DEVICE(smmu_dev), &error_fatal);
        sysbus_mmio_map_overlap(SYS_BUS_DEVICE(smmu_dev), 0,
                                0x03da0000, 1);
    }

    /*
     * UFS ICE (inline crypto) at 0x1d90000/0x8000 (kona.dtsi
     * ufsice@1d90000, ufshc reg[1] "ufs_ice"): version preset
     * in ack_apply_presets.  Register storage only; no crypto
     * data path (keys programmed here do not transform LUN
     * data -- FBE keys would need a real ICE model).
     * Created last among ACKs on purpose: vmstate section
     * instance ids follow creation order, so appending keeps
     * pre-stage-65 kernel-entry snapshots loadable (the new
     * section is simply absent and presets stand).
     */
    sm8250_ack_create(0x01d90000, 0x8000, "sm8250-ufs-ice", 0, false);

    /*
     * Adreno GPU register window (kona-gpu.dtsi
     * kgsl-3d0@3d00000 reg 0x3d00000/0x40000), stage
     * 81: priority 1 over the kgsl-gpu unimplemented
     * window.  Regfile plus GBIF halt-ack semantics
     * (ack_read sm8250-gpu) and CP ringbuffer/fence
     * completion (sm8250_cp_submit, stage 82; no
     * rendering).  Created after
     * the ICE ACK so vmstate sections append and
     * older kernel-entry snapshots still load (new
     * section absent, regfile zero).
     */
    {
        DeviceState *gpu_dev = qdev_new(TYPE_SM8250_ACK);

        qdev_prop_set_uint32(gpu_dev, "size", 0x40000);
        object_property_set_str(OBJECT(gpu_dev), "ack-name",
                                "sm8250-gpu", &error_fatal);
        qdev_prop_set_uint64(gpu_dev, "ack-base", 0x03d00000);
        sysbus_realize_and_unref(SYS_BUS_DEVICE(gpu_dev),
                                 &error_fatal);
        sysbus_mmio_map_overlap(SYS_BUS_DEVICE(gpu_dev), 0,
                                0x03d00000, 1);
        /* kgsl-3d0 IRQ: SPI 300 (kona-gpu.dtsi). */
        sysbus_connect_irq(SYS_BUS_DEVICE(gpu_dev), 0, s->spi[300]);
    }

    /*
     * GENI I2C SE + MAX77705 VBUS/extcon surface, only under
     * its quirk.  i2c@980000 qcom,i2c-geni, SPI 0x259 (r8q
     * DT); MAX77705 at 0x66 with VBUS present so dwc3-msm
     * glue stops deferring gadget pullup.  MAX77705 INT
     * drives PM8150L gpio11 through the SPMI arbiter IRQ.
     */
    DeviceState *max77705_geni = NULL;
    DeviceState *tsp_geni = NULL;

    if (quirks_enabled("max77705-vbus-extcon")) {
        DeviceState *geni = qdev_new(TYPE_SM8250_GENI_I2C);

        /* Stable vmstate id: quirk-dependent device count
         * must not shift instance mapping between capture
         * and resume (stage 221 run279 load failure). */
        qdev_set_id(geni, "geni-se0-max77705", &error_fatal);
        max77705_geni = geni;
        if (quirks_enabled("dwc3-virtual-host")) {
            /* Cable truth owned by usb-peer ATTACH. */
            qdev_prop_set_bit(geni, "vbus-present", false);
        }

        sysbus_realize_and_unref(SYS_BUS_DEVICE(geni),
                                 &error_fatal);
        sysbus_mmio_map_overlap(SYS_BUS_DEVICE(geni), 0,
                                SM8250_GENI_I2C_BASE, 1);
        sysbus_connect_irq(SYS_BUS_DEVICE(geni), 0,
                           s->spi[SM8250_GENI_I2C_SPI]);
        if (sm8250_spmi_apid_dev) {
            qdev_connect_gpio_out_named(
                geni, "max77705-int-n", 0,
                qdev_get_gpio_in_named(sm8250_spmi_apid_dev,
                                       "max77705-int-n", 0));
        }
    }

    /*
     * Touch GENI SE5 (stage 217, TOUCH-SURFACE slices
     * 1+2): i2c@994000 SPI 606 [dtbo fragment176],
     * dual-source Zinitix 0x20 / STM 0x49.  Opt-in
     * quirks only, no preset: tsp-se5-i2c NACKs both,
     * tsp-se5-zinitix / tsp-se5-stm ACK-id exactly one
     * (fitted-part determination arms).  Implies TLMM
     * (below) for tsp-irq gpio15 in / tsp_ldo_en
     * gpio92 out observation.
     */
    if (r8q_panel_configured() ?
        r8q_panel_touch_slave() != R8Q_TOUCH_SLAVE_NONE :
        (quirks_enabled("tsp-se5-i2c") ||
         quirks_enabled("tsp-se5-zinitix") ||
         quirks_enabled("tsp-se5-stm"))) {
        DeviceState *geni = qdev_new(TYPE_SM8250_GENI_I2C);
        uint32_t slave_set = GENI_I2C_SLAVES_TSP_NACK;

        if (r8q_panel_configured()) {
            /* panel=/touch= configuration (r8q-panel.c);
             * ZT7650M shares the ZT7650 protocol machine,
             * its page-size/fw differences unmodelled. */
            switch (r8q_panel_touch_slave()) {
            case R8Q_TOUCH_SLAVE_STM:
                slave_set = GENI_I2C_SLAVES_TSP_STM;
                break;
            case R8Q_TOUCH_SLAVE_ZINITIX:
                slave_set = GENI_I2C_SLAVES_TSP_ZINITIX;
                break;
            default:
                break;
            }
        } else if (quirks_enabled("tsp-se5-zinitix") &&
                   quirks_enabled("tsp-se5-stm")) {
            error_report("sm8250: both tsp ACK quirks set, "
                         "serving NACK both");
        } else if (quirks_enabled("tsp-se5-zinitix")) {
            slave_set = GENI_I2C_SLAVES_TSP_ZINITIX;
        } else if (quirks_enabled("tsp-se5-stm")) {
            slave_set = GENI_I2C_SLAVES_TSP_STM;
        }
        qdev_prop_set_uint32(geni, "slave-set", slave_set);
        qdev_set_id(geni, "geni-se5-tsp", &error_fatal);
        tsp_geni = geni;
        sysbus_realize_and_unref(SYS_BUS_DEVICE(geni),
                                 &error_fatal);
        sysbus_mmio_map_overlap(SYS_BUS_DEVICE(geni), 0,
                                SM8250_GENI_SE5_BASE, 1);
        sysbus_connect_irq(SYS_BUS_DEVICE(geni), 0,
                           s->spi[SM8250_GENI_SE5_SPI]);
    }

    /*
     * DWC3 gadget core (usb0) over the unimplemented stub,
     * only under its quirk; dwc3-virtual-host implies the
     * core and adds the bridge peer.  usb1 stays a stub
     * (disabled in the stock DTB).  SPI 0x85
     * (r8q-design-notes.md).
     */
    if (quirks_enabled("dwc3-gadget-core") ||
        quirks_enabled("dwc3-virtual-host")) {
        DeviceState *dwc3 = qdev_new(TYPE_SM8250_DWC3);

        if (max77705_geni) {
            /* Cable truth starts detached; usb-peer ATTACH
             * raises VBUS/CC in the MAX77705 model. */
            qdev_connect_gpio_out_named(
                dwc3, "cable-attach", 0,
                qdev_get_gpio_in_named(max77705_geni,
                                       "cable-attach", 0));
        }
        sysbus_realize_and_unref(SYS_BUS_DEVICE(dwc3),
                                 &error_fatal);
        sysbus_mmio_map_overlap(SYS_BUS_DEVICE(dwc3), 0,
                                0x0a600000, 1);
        sysbus_connect_irq(SYS_BUS_DEVICE(dwc3), 0, s->spi[0x85]);
    }

    /* PCIe2 SDX55/MHI + camera CCI/TLMM, opt-in quirks only;
     * IRQ SPIs unverified, so no GIC line is claimed: MHI
     * events via MSI/poll, CCI via status poll, until DTB
     * SPIs are confirmed.  Overlap priority over stubs.
     * esoc-sdx55-handshake implies the MHI model and the
     * TLMM (without CCI) and wires the DT eSoC/PERST pins:
     * mdm0 qcom,ext-sdx55m on tlmm (phandle 0x65):
     * mdm2ap-errfatal gpio1, ap2mdm-errfatal gpio57,
     * mdm2ap-status gpio3, ap2mdm-status gpio56; pcie2
     * perst gpio85, wake gpio87.  dtbo fragment107
     * ap2mdm-soft-reset is empty/garbage and fragment200
     * ap2mdm-errfatal2 is pm8150l gpio7: neither modelled. */
    {
        bool esoc = quirks_enabled("esoc-sdx55-handshake") ||
                    quirks_enabled("sdx55-external-sim");
        DeviceState *mhi = NULL;
        DeviceState *tlmm = NULL;

        if (quirks_enabled("pcie2-sdx55-mhi") || esoc) {
            mhi = qdev_new(TYPE_SM8250_MHI);
            qdev_prop_set_bit(mhi, "esoc-handshake", esoc);
            qdev_prop_set_bit(mhi, "external-modem",
                              quirks_enabled("sdx55-external-sim"));
            qdev_prop_set_bit(mhi, "smmu-translate",
                              quirks_enabled("apps-smmu-mhi-dma"));
            sysbus_realize_and_unref(SYS_BUS_DEVICE(mhi),
                                     &error_fatal);
            sysbus_mmio_map_overlap(SYS_BUS_DEVICE(mhi),
                SM8250_MHI_MMIO_PARF, SM8250_PCIE2_PARF_BASE, 1);
            sysbus_mmio_map_overlap(SYS_BUS_DEVICE(mhi),
                SM8250_MHI_MMIO_DBI, SM8250_PCIE2_DBI_BASE, 1);
            sysbus_mmio_map_overlap(SYS_BUS_DEVICE(mhi),
                SM8250_MHI_MMIO_CONFIG, SM8250_PCIE2_CONFIG_BASE, 1);
            sysbus_mmio_map_overlap(SYS_BUS_DEVICE(mhi),
                SM8250_MHI_MMIO_MEM, SM8250_PCIE2_MEM_BASE, 1);
            /* MBI SETSPI INTIDs 864-895 = SPIs 832-863. */
            {
                int j;

                for (j = 0; j < 32; j++) {
                    qdev_connect_gpio_out_named(mhi, "mbi-spi", j,
                                                s->spi[832 + j]);
                }
            }
        }
        if (quirks_enabled("cam-cci-tlmm")) {
            DeviceState *cci0 = qdev_new(TYPE_SM8250_CCI);
            DeviceState *cci1 = qdev_new(TYPE_SM8250_CCI);

            object_property_set_str(OBJECT(cci0), "name", "cci0",
                                    &error_fatal);
            object_property_set_str(OBJECT(cci1), "name", "cci1",
                                    &error_fatal);
            sysbus_realize_and_unref(SYS_BUS_DEVICE(cci0),
                                     &error_fatal);
            sysbus_mmio_map_overlap(SYS_BUS_DEVICE(cci0), 0,
                                    SM8250_CCI0_BASE, 1);
            sysbus_realize_and_unref(SYS_BUS_DEVICE(cci1),
                                     &error_fatal);
            sysbus_mmio_map_overlap(SYS_BUS_DEVICE(cci1), 0,
                                    SM8250_CCI1_BASE, 1);
        }
        if (quirks_enabled("cam-cci-tlmm") || esoc || tsp_geni) {
            tlmm = qdev_new(TYPE_SM8250_TLMM);
            qdev_prop_set_bit(tlmm, "pdc-gpio-wake",
                              quirks_enabled("pdc-gpio-wake"));
            sm8250_tlmm_dev = SM8250_TLMM(tlmm);
            sysbus_realize_and_unref(SYS_BUS_DEVICE(tlmm),
                                     &error_fatal);
            sysbus_mmio_map_overlap(SYS_BUS_DEVICE(tlmm), 0,
                                    SM8250_TLMM_BASE, 1);
            sysbus_connect_irq(SYS_BUS_DEVICE(tlmm), 0,
                               s->spi[SM8250_TLMM_SPI]);
            if (tsp_geni) {
                /* Touch IRQ gpio15 (dtbo irq_gpio 15) and
                 * tsp_ldo_en gpio92 observation. */
                qdev_connect_gpio_out_named(
                    tsp_geni, "tsp-irq", 0,
                    qdev_get_gpio_in_named(tlmm, "pin-in", 15));
                qdev_connect_gpio_out_named(
                    tlmm, "pin-out", 92,
                    qdev_get_gpio_in_named(tsp_geni,
                                           "tsp-ldo-en", 0));
            }
        }
        if (esoc) {
            qdev_connect_gpio_out_named(tlmm, "pin-out", 56,
                qdev_get_gpio_in_named(mhi, "ap2mdm-status", 0));
            qdev_connect_gpio_out_named(tlmm, "pin-out", 57,
                qdev_get_gpio_in_named(mhi, "ap2mdm-errfatal", 0));
            qdev_connect_gpio_out_named(tlmm, "pin-out", 85,
                qdev_get_gpio_in_named(mhi, "perst-n", 0));
            qdev_connect_gpio_out_named(mhi, "mdm2ap-status", 0,
                qdev_get_gpio_in_named(tlmm, "pin-in", 3));
            qdev_connect_gpio_out_named(mhi, "mdm2ap-errfatal", 0,
                qdev_get_gpio_in_named(tlmm, "pin-in", 1));
            qdev_connect_gpio_out_named(mhi, "mdm2ap-wake", 0,
                qdev_get_gpio_in_named(tlmm, "pin-in", 87));
            if (quirks_enabled("pdc-gpio-wake")) {
                /* DT irqdomain-map pin1->PDC84, pin3->PDC82,
                 * pin87 WAKE#->PDC100; pdc-ranges
                 * <0 480 94>, <94 609 31>: SPI 564/562/615. */
                qdev_connect_gpio_out_named(tlmm, "pdc-irq", 0,
                                            s->spi[564]);
                qdev_connect_gpio_out_named(tlmm, "pdc-irq", 1,
                                            s->spi[562]);
                qdev_connect_gpio_out_named(tlmm, "pdc-irq", 2,
                                            s->spi[615]);
            }
        }
    }

    /* Everything else on the SoC: log, don't abort. */
    for (i = 0; i < ARRAY_SIZE(sm8250_unimp); i++) {
        create_unimplemented_device(sm8250_unimp[i].name,
                                    sm8250_unimp[i].base,
                                    sm8250_unimp[i].size);
    }
}

static const Property sm8250_properties[] = {
    DEFINE_PROP_BOOL("guest-el2", Sm8250State, guest_el2, false),
    DEFINE_PROP_BOOL("secure", Sm8250State, secure, false),
};

static void sm8250_class_init(ObjectClass *oc, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(oc);

    device_class_set_props(dc, sm8250_properties);
    dc->realize = sm8250_realize;
    dc->desc = "Qualcomm SM8250 (kona) SoC";
    /* The SoC is wired up by the r8q board; not user-creatable. */
    dc->user_creatable = false;
}

static const TypeInfo sm8250_types[] = {
    sm8250_ack_info,
    sm8250_dwc3_info,
    {
        .name = TYPE_SM8250,
        .parent = TYPE_SYS_BUS_DEVICE,
        .instance_size = sizeof(Sm8250State),
        .instance_init = sm8250_init,
        .class_init = sm8250_class_init,
    },
};

DEFINE_TYPES(sm8250_types)
