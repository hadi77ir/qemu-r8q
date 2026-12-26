/*
 * Qualcomm SM8250 (kona) SoC definitions, as used by the Samsung
 * Galaxy S20 FE 5G (SM-G781B, "r8q") machine.
 *
 * Addresses and SPI numbers are taken from the r8q DTB-verified
 * memory map in docs/system/arm/r8q-design-notes.md.  Anything in
 * the "QEMU-only" window below is NOT part of the SM8250 address
 * map; it exists so a mainline kernel can be developed against
 * this machine before the real GENI UART / display / USB blocks
 * are modelled.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef HW_ARM_SM8250_H
#define HW_ARM_SM8250_H

#include "hw/core/sysbus.h"
#include "system/memory.h"
#include "hw/intc/arm_gicv3_common.h"
#include "qemu/units.h"
#include "target/arm/cpu.h"

#define TYPE_SM8250 "sm8250"
OBJECT_DECLARE_SIMPLE_TYPE(Sm8250State, SM8250)

enum {
    SM8250_NUM_CPUS = 8,        /* 4x Cortex-A55 + 4x Cortex-A77 (Kryo 585) */
    SM8250_NUM_LITTLE_CPUS = 4,
    /*
     * GICv3 num-irq, counting the 32 SGI/PPI lines.  The r8q DTB
     * references SPIs up to 0x2a1 and the SM8250 MBI alias window
     * covers SPIs 864-895, so expose the architectural maximum
     * (GICV3_MAXIRQ) rather than trimming to the blocks modelled
     * so far; unmodelled SPIs simply never fire.
     */
    SM8250_NUM_IRQS = 992,
    SM8250_NUM_SPIS = SM8250_NUM_IRQS - GIC_INTERNAL,
};

/* DRAM: 8 GiB SKU; smaller -m values are accepted by the board. */
#define SM8250_DRAM_BASE        0x80000000ULL
#define SM8250_DRAM_SIZE_MAX    (8 * GiB)
/* ABL continuous-splash framebuffer carveout inside DRAM. */
#define SM8250_SPLASH_FB_BASE   0x9c000000ULL
#define SM8250_SPLASH_FB_SIZE   0x2300000ULL

/* GICv3 (DTB-verified).  Redistributors: 8 frames of 0x20000. */
#define SM8250_GIC_DIST_BASE    0x17a00000ULL
#define SM8250_GIC_REDIST_BASE  0x17a60000ULL

/* UFS host controller: the boot device. */
#define SM8250_UFS_BASE         0x1d84000ULL
#define SM8250_UFS_SIZE         0x3000ULL
#define SM8250_UFS_SPI          0x109
/* RPMh APSS RSC completion: DTB rsc@18200000 interrupts
 * SPI 3/4/5 for drv0/1/2, so APSS is SPI 5 (INTID 37,
 * kernel log "HW IRQ 37"). */
#define SM8250_RPMH_SPI         5

/*
 * QEMU-only development window.  This range is a gap in the
 * DTB-verified map: DISPCC ends at 0x0af20000 and the PDC starts
 * at 0x0b220000.  Nothing on real SM8250 hardware lives here;
 * a production r8q DT must not describe these nodes, and a
 * development DT must add them explicitly.
 */
#define SM8250_QEMU_DEV_BASE    0x0b100000ULL
#define SM8250_VIRTIO_MMIO_BASE SM8250_QEMU_DEV_BASE
#define SM8250_VIRTIO_MMIO_STRIDE 0x1000ULL
#define SM8250_VIRTIO_MMIO_COUNT  8
#define SM8250_VIRTIO_MMIO_SPI    0x300  /* SPIs 0x300..0x307 */
#define SM8250_PL011_BASE \
    (SM8250_QEMU_DEV_BASE + SM8250_VIRTIO_MMIO_COUNT * \
     SM8250_VIRTIO_MMIO_STRIDE)          /* 0x0b108000 */
#define SM8250_PL011_SPI        0x308

/*
 * On-chip SRAM / secure memory, sized from the stock HYJ1 ELF
 * segment maps (xbl.elf entry 0x148157a8, segments spanning
 * 0x14698000..0x148c0000, xbl_config at 0x148d0000; tz.mbn entry
 * 0x14680000 with segments in 0x1c018000..0x1c438000).  PBL loads
 * XBL here before DDR exists; TZ keeps its secure region at
 * 0x1c000000.  Both are plain RAM in this model (no xPU firewall
 * enforcement yet -- NS code can reach them, unlike hardware).
 */
#define SM8250_SRAM_BASE        0x14600000ULL
#define SM8250_SRAM_SIZE        0x00300000ULL
#define SM8250_TZ_RAM_BASE      0x1c000000ULL
#define SM8250_TZ_RAM_SIZE      0x00800000ULL
/*
 * SBL1 heap window: SBL1's secure-region table (registered in
 * sbl1_xblconfig_init) lists {0x0b000000, 0x10000} alongside
 * the SRAM heap and a DRAM carveout, and its allocator hands
 * out DCB buffers there (observed 0x0b006c80).  It must be
 * plain RAM: modelling it as ACK MMIO corrupts byte reads of
 * the buffer XBL_SEC hashes for DALCFG segment verification.
 */
#define SM8250_SBL1_HEAP_BASE   0x0b000000ULL
#define SM8250_SBL1_HEAP_SIZE   0x00010000ULL

struct Sm8250State {
    SysBusDevice parent_obj;

    ARMCPU cpu[SM8250_NUM_CPUS];
    GICv3State gic;

    /*
     * GIC SPI input lines, indexed by SPI number (spi[n] is the
     * line for DT "interrupts = <0 n 4>", INTID n + 32).  Kept
     * here so board-level code (r8q peripherals) can wire stub
     * devices without reaching into the GIC.
     */
    qemu_irq spi[SM8250_NUM_SPIS];

    /*
     * Expose EL2 to the guest.  Default false: the pragmatic
     * stub boot chain enters the kernel at Non-secure EL1 with
     * PSCI provided by QEMU's SMC emulation (standing in for
     * PBL/TZ/HYP).  Set true to boot at EL2 instead (e.g. for
     * KVM or EDK2-at-EL2 experiments).
     */
    bool guest_el2;
    /*
     * Stock boot chain: EL3+EL2 present (XBL_SEC/TZ at EL3, QHEE
     * hyp at EL2), GIC security extensions on, secondary CPUs
     * start powered off for the firmware to release.  Set by the
     * board's stock-boot property; the PBL stub is the board
     * loading xbl.elf segments and entering at its ELF entry.
     */
    bool secure;
    MemoryRegion sram;    /* IMEM/OCMEM window holding XBL/TZ */
    MemoryRegion tz_ram;  /* TZ secure-memory window */
    MemoryRegion sbl1_heap; /* SBL1 heap window at 0x0b000000 */
    /* RAM-backed plain ack windows (ack-ram-* quirks). */
    MemoryRegion ack_ram[16];
    unsigned ack_ram_count;
    /* APSS timer frame pages (apss-timer-ram-batch quirk). */
    MemoryRegion timer_ram[3];
    struct QEMUTimer *timer_batch;
};

/*
 * Warm-reset retained state (stage 36): after a guest SoC
 * reset request, restore the SRAM/SBL1 regions snapshot at
 * the reset trigger, like hardware warm-resume retention.
 */
bool sm8250_warm_reset_pending(void);
void sm8250_restore_retained(void);

/*
 * Apps SMMU (0x15000000, SMMUv2) stage-1 translation for a
 * device DMA address: walk the page tables the guest
 * programmed into whichever enabled context bank
 * (aperture 0x15080000, 96 CBs) maps @va.  Returns the
 * physical address (DRAM or MMIO doorbell) or false when no
 * CB maps it; never guesses an identity mapping.
 */
bool sm8250_apps_smmu_translate(uint64_t va, hwaddr *pa);

#endif /* HW_ARM_SM8250_H */
