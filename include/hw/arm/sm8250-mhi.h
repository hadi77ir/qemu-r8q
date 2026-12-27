/*
 * SM8250 PCIe2 root complex + SDX55 endpoint (MHI) model.
 *
 * Clean-room from mainline semantics: qcom,pcie-sm8250 binding
 * (reg-names parf/dbi/elbi/atu/config/mhi), pcie-qcom PARF
 * offsets, MHI host register/context/ring layout (drivers/bus/mhi
 * common.h semantics), SDX55 PCI IDs 17cb:0306 / subsystem
 * 17cb:010c (mhi pci_generic).  PCIe2 addresses are extrapolated
 * from the binding's pcie0 example by the same stride the r8q
 * stubs already use (parf 0x01c10000, dbi window 0x64000000);
 * ranges follow the pcie0 pattern.  Anything extrapolated or
 * guessed is marked UNVERIFIED in sm8250-mhi.c.
 *
 * This replaces the misplaced "SDX55 on PCIe1" stub: the modem
 * hangs off PCIe2.  No modem firmware runs; BHI image transfer
 * is acknowledged, never executed.  Channel payloads go to a
 * parent-supplied handler, or loop back to the paired channel
 * (chan ^ 1) when no handler is set and loopback is on.
 *
 * External modem (property "external-modem", r8q quirk
 * "sdx55-external-sim"): the SDX55 is a separate simulated
 * device/process (contrib/r8q/sdx55-sim.py) with its own
 * power/boot/link state.  QEMU is AP-side only: it forwards
 * ap2mdm/PERST/LTSSM/BHI-descriptor/virtual-time control
 * frames (modem chardev channel 255, JSON) and drives
 * mdm2ap/WAKE#/link/EE/BHI-status solely from the process's
 * state reports.  No peer connected = modem absent (status
 * low, WAKE# high, link down).  Full simulation only: no
 * modem computer is emulated and no stock modem firmware
 * is ever executed; BHI carries a descriptor, never bytes.
 *
 * eSoC handshake (property "esoc-handshake", r8q quirk
 * "esoc-sdx55-handshake"): modem starts unpowered with PERST#
 * asserted; GPIO in "ap2mdm-status" (TLMM 56) asserted and
 * "ap2mdm-errfatal" (TLMM 57) deasserted powers it after a
 * short boot delay, driving GPIO out "mdm2ap-status" (TLMM 3)
 * high and "mdm2ap-errfatal" (TLMM 1) low.  Dropping status
 * or asserting errfatal powers it down (status low, link
 * down).  PERST# is GPIO in "perst-n" (TLMM 85, active low);
 * link still needs LTSSM_EN, so power/PERST/LTSSM order is
 * the guest's, as on hardware.  Without the property the
 * modem defaults powered, PERST# deasserted (legacy seam:
 * GPIO in "esoc-power", sm8250_mhi_set_power/perst).
 *
 * Parent wiring:
 *   dev = qdev_new(TYPE_SM8250_MHI);
 *   qdev_prop_set_bit(dev, "auto-link", ...);      (optional)
 *   sysbus_realize_and_unref(SYS_BUS_DEVICE(dev), &error_fatal);
 *   sysbus_mmio_map(SYS_BUS_DEVICE(dev), SM8250_MHI_MMIO_PARF,
 *                   SM8250_PCIE2_PARF_BASE);
 *   sysbus_mmio_map(..., SM8250_MHI_MMIO_DBI, SM8250_PCIE2_DBI_BASE);
 *   sysbus_mmio_map(..., SM8250_MHI_MMIO_CONFIG,
 *                   SM8250_PCIE2_CONFIG_BASE);
 *   sysbus_mmio_map(..., SM8250_MHI_MMIO_MEM, SM8250_PCIE2_MEM_BASE);
 *   sysbus_connect_irq(SYS_BUS_DEVICE(dev), 0, spi_line);
 *   sm8250_mhi_set_xfer_handler(SM8250_MHI(dev), fn, opaque);
 * The PARF/DBI/CONFIG/MEM regions must not be double-mapped
 * over the existing sm8250-pcie2* unimp stubs; parent removes
 * or out-prioritises those.  MEM covers the DT "ranges" memory
 * window so a guest-assigned BAR0 inside it decodes; BAR0
 * assigned outside it will not decode (documented limit).
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef HW_ARM_SM8250_MHI_H
#define HW_ARM_SM8250_MHI_H

#include "chardev/char-fe.h"
#include "hw/core/sysbus.h"
#include "qemu/timer.h"
#include "system/memory.h"

#define TYPE_SM8250_MHI "sm8250-pcie2-sdx55-mhi"
OBJECT_DECLARE_SIMPLE_TYPE(Sm8250MhiState, SM8250_MHI)

/* PCIe2 address map (see header comment; pcie0-pattern stride). */
#define SM8250_PCIE2_PARF_BASE    0x01c10000ULL
#define SM8250_PCIE2_PARF_SIZE    0x4000ULL /* parf 0x3000 + mhi 0x1000 */
#define SM8250_PCIE2_MHI_REG_OFF  0x3000ULL /* DT "mhi" reg, alias of BAR */
#define SM8250_PCIE2_DBI_BASE     0x64000000ULL
#define SM8250_PCIE2_DBI_SIZE     0x2000ULL /* dbi+elbi 0x1000, atu 0x1000 */
#define SM8250_PCIE2_CONFIG_BASE  0x64100000ULL
#define SM8250_PCIE2_CONFIG_SIZE  0x200000ULL /* bus0+bus1; 1 MiB suffices */
#define SM8250_PCIE2_IO_BASE      0x64200000ULL /* ranges only, not mapped */
#define SM8250_PCIE2_MEM_BASE     0x64300000ULL
#define SM8250_PCIE2_MEM_SIZE     0x3d00000ULL /* to 0x68000000 */

/* SysBus MMIO region indices. */
enum {
    SM8250_MHI_MMIO_PARF = 0,
    SM8250_MHI_MMIO_DBI,
    SM8250_MHI_MMIO_CONFIG,
    SM8250_MHI_MMIO_MEM,
    SM8250_MHI_MMIO_COUNT,
};

#define SM8250_MHI_MAX_CHAN   128
#define SM8250_MHI_MAX_ER     16
#define SM8250_MHI_BAR_SIZE   0x2000ULL

/* MHI execution environments (enum mhi_ee_type order). */
enum {
    SM8250_MHI_EE_PBL = 0,
    SM8250_MHI_EE_SBL = 1,
    SM8250_MHI_EE_AMSS = 2,
    SM8250_MHI_EE_RDDM = 3,
};

/*
 * Payload seam.  Called for every outbound (host->device)
 * transfer element when set, in place of loopback.  @data is
 * the guest payload; return 0 on success, negative MHI
 * completion code magnitude on failure (event code = -ret if
 * in 1..255, else UNDEFINED_ERR).  To answer (e.g. QMI), call
 * sm8250_mhi_inject() for the paired inbound channel, either
 * from the handler or later; delivery happens when the guest
 * posts an inbound transfer element.  Inbound elements are
 * never passed to the handler.
 */
typedef int (*Sm8250MhiXferFn)(void *opaque, uint32_t chan,
                               const uint8_t *data, uint32_t len);

struct Sm8250MhiState {
    SysBusDevice parent_obj;
    MemoryRegion parf_io;
    MemoryRegion dbi_io;
    MemoryRegion config_io;
    MemoryRegion mem_io;
    qemu_irq irq;          /* level: unconsumed event(s) pending */
    qemu_irq link_irq;     /* gpio out "link-up" */
    qemu_irq mdm2ap_status_irq;   /* gpio out "mdm2ap-status" */
    qemu_irq mdm2ap_errfatal_irq; /* gpio out "mdm2ap-errfatal" */
    qemu_irq mdm2ap_wake_irq;     /* gpio out "mdm2ap-wake" */
    qemu_irq mbi_irq[32];         /* gpio out "mbi-spi" */

    /* Properties. */
    bool esoc_handshake;   /* ap2mdm/mdm2ap GPIO power sequence */
    bool external_modem;   /* SDX55 state owned by peer process */
    bool smmu_translate;   /* DMA/MSI addrs are apps-SMMU IOVAs */
    bool auto_link;        /* preset LTSSM_EN at reset */
    bool loopback;         /* no handler: chan -> chan^1 queue */
    uint32_t exec_env;     /* initial BHI EXECENV */
    uint32_t max_chan;     /* <= SM8250_MHI_MAX_CHAN */
    uint32_t num_er;       /* <= SM8250_MHI_MAX_ER */
    uint32_t vendor_id;
    uint32_t device_id;
    uint32_t subsys_vendor_id;
    uint32_t subsys_id;

    Sm8250MhiXferFn xfer_fn;   /* not migrated */
    void *xfer_opaque;         /* not migrated */

    /* Modem peer chardev (not migrated): frames are
     * u32be length (incl. channel byte) + u8 channel + payload,
     * both directions.  Outbound guest payloads go here when a
     * backend is connected (in place of loopback); inbound
     * frames inject on the named channel.  contrib/r8q
     * mhi-qmi-bridge.py routes the QMI channel pair to
     * qmi-sim.py; other channels are its to drop truthfully. */
    CharFrontend modem_chr;
    GByteArray *modem_rx;      /* partial inbound frame */

    /* Link / esoc state. */
    bool ltssm_en;
    bool perst_asserted;   /* gpio in "perst-n", active low */
    bool esoc_power;       /* modem powered (mdm2ap-status high) */
    bool ap2mdm_status;    /* gpio in "ap2mdm-status" */
    bool ap2mdm_errfatal;  /* gpio in "ap2mdm-errfatal" */
    QEMUTimer *esoc_timer; /* power-up delay, not migrated */
    bool link_up;
    /* External modem outputs (peer-owned, not migrated:
     * re-queried from the process after snapshot load). */
    bool modem_link_ready;
    bool modem_status;     /* mdm2ap-status */
    bool modem_errfatal;   /* mdm2ap-errfatal */
    bool modem_wake_n;     /* WAKE# level, 1 = released */
    uint32_t bhi_pending_seq;
    bool bhi_pending;
    QEMUTimer *modem_tick_timer; /* virtual-time ticks */
    bool modem_sync_valid;
    bool modem_sync_ap, modem_sync_err, modem_sync_perst;
    bool modem_sync_ltssm;

    /* Register files (guest-visible storage). */
    uint32_t parf[0x3000 / 4];
    uint32_t dbi[0x2000 / 4];      /* dbi, elbi, atu */
    uint32_t ep_cfg[0x100 / 4];    /* endpoint config, first 256 B */
    uint32_t ep_ext[0x100 / 4];    /* endpoint extended caps 0x100.. */
    uint32_t rp_cfg[0x100 / 4];    /* root port config via DBI */

    /* MHI state. */
    uint32_t mhi_state;    /* RESET0 READY1 M0 2 M1 3 M2 4 M3 5 */
    uint32_t ee;
    bool syserr;
    uint64_t ccabap, ecabap, crcbap;
    uint64_t ctrlbase, ctrllimit, database, datalimit;
    uint64_t crdb_wp;      /* last command-ring doorbell value */
    uint32_t bhi_imgaddr_lo, bhi_imgaddr_hi, bhi_imgsize;
    uint32_t bhi_status;   /* status<<30 | seq */
    uint32_t bhi_intvec;
    uint8_t chan_state[SM8250_MHI_MAX_CHAN]; /* 0 dis 1 en 2 run 3 stop */
    uint64_t chan_db[SM8250_MHI_MAX_CHAN];
    uint64_t er_db[SM8250_MHI_MAX_ER];
    uint32_t er_pending[SM8250_MHI_MAX_ER];  /* events not yet acked */
    GQueue *pending[SM8250_MHI_MAX_CHAN]; /* inbound frames, packet-true */
    uint32_t pending_bytes[SM8250_MHI_MAX_CHAN];
    uint32_t trace_seen; /* first-touch window trace, not migrated */
    uint32_t trace_writes; /* bounded write trace, not migrated */
    bool in_xfer;          /* reentrancy guard, not migrated */
    uint32_t proc_depth;   /* ring recursion guard, not migrated */
};

void sm8250_mhi_set_xfer_handler(Sm8250MhiState *s,
                                 Sm8250MhiXferFn fn, void *opaque);
/* Queue device->host payload on @chan; delivered to the next
 * posted inbound element (immediately if one is waiting). */
void sm8250_mhi_inject(Sm8250MhiState *s, uint32_t chan,
                       const uint8_t *data, uint32_t len);
/* esoc/PERST seam for parent code without GPIO wiring. */
void sm8250_mhi_set_perst(Sm8250MhiState *s, bool asserted);
void sm8250_mhi_set_power(Sm8250MhiState *s, bool on);
bool sm8250_mhi_link_up(Sm8250MhiState *s);

#endif /* HW_ARM_SM8250_MHI_H */
