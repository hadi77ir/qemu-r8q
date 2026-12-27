/*
 * SM8250 PCIe2 root complex + SDX55 endpoint (MHI) model.
 *
 * See include/hw/arm/sm8250-mhi.h for wiring and provenance.
 * Register evidence (mainline): PARF_LTSSM 0x1b0 LTSSM_EN
 * BIT(8), PARF_INT_ALL_{STATUS,CLEAR,MASK} 0x224/0x228/0x22c
 * (pcie-qcom); MHI/BHI offsets and fields, command types
 * NOP/RESET/STOP/START = 1/16/17/18, transfer/event element
 * dword layouts, states RESET/READY/M0/M1/M2/M3 = 0..5, EE
 * PBL/SBL/AMSS/RDDM = 0..3, completion codes SUCCESS/EOT/
 * OVERFLOW/EOB = 1/2/3/4, event types STATE_CHANGE/
 * CMD_COMPLETION/TX/EE = 0x20/0x21/0x22/0x40, channel
 * states DISABLED/ENABLED/RUNNING/SUSPENDED/STOP/ERROR
 * = 0..5 (drivers/bus/mhi/common.h enum mhi_pkt_type /
 * mhi_ev_ccs / mhi_ch_state); SDX55 17cb:0306
 * subsystem 17cb:010c, BAR0 4 KiB, class ff0000 (pci_generic,
 * lspci).  Context stride 44 follows the host packed structs
 * {u32,u32,u32,u64 rbase,rlen,rp,wp}.
 *
 * UNVERIFIED (labelled, chosen for internal consistency):
 * PCIe2 reg/ranges stride from pcie0; DT "mhi" reg aliasing
 * the endpoint BAR; doorbell/BHI offsets inside BAR0
 * (CHDB 0x400, ERDB 0x800, BHI 0x900, BHIE 0xa00, DEBUG
 * 0xf00); MHICFG count fields as count-1; channel-state
 * low byte of chcfg; LTSSM L0 encoding 0x11 in PARF_LTSSM/DBI
 * debug0 low bits; root-port device id; MSI vector count.
 * No firmware executes: BHI transfers are acknowledged only,
 * payloads loop back or go to the parent handler.  That is
 * truthful-absent for the modem, functional for MHI rings.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "hw/arm/sm8250-mhi.h"
#include "hw/arm/sm8250.h"
#include "hw/core/irq.h"
#include "hw/core/qdev-properties.h"
#include "hw/core/qdev-properties-system.h"
#include "hw/core/resettable.h"
#include "migration/vmstate.h"
#include "qapi/error.h"
#include "qobject/qdict.h"
#include "qobject/qjson.h"
#include "qobject/qobject.h"
#include "qemu/error-report.h"
#include "qemu/log.h"
#include "qemu/module.h"
#include "system/address-spaces.h"
#include "system/memory.h"

/* PARF (pcie-qcom). */
#define PARF_SYS_CTRL       0x00
#define PARF_LTSSM          0x1b0
#define PARF_LTSSM_EN       (1u << 8)
#define PARF_INT_STATUS     0x224
#define PARF_INT_CLEAR      0x228
#define PARF_INT_MASK       0x22c
#define LTSSM_L0            0x11 /* UNVERIFIED encoding */

/* DBI window: dbi 0x000, elbi 0xf20, atu 0x1000. */
#define DBI_DEBUG0          0x728 /* port logic, LTSSM low bits */
#define ELBI_OFF            0xf20
#define ELBI_SYS_STTS       0x08
#define ATU_OFF             0x1000

/* MHI registers (BAR0). */
#define MHI_MHIREGLEN       0x00
#define MHI_MHIVER          0x08
#define MHI_MHICFG          0x10
#define MHI_CHDBOFF         0x18
#define MHI_ERDBOFF         0x20
#define MHI_BHIOFF          0x28
#define MHI_BHIEOFF         0x2c
#define MHI_DEBUGOFF        0x30
#define MHI_MHICTRL         0x38
#define MHI_MHISTATUS       0x48
#define MHI_CCABAP_LO       0x58
#define MHI_CCABAP_HI       0x5c
#define MHI_ECABAP_LO       0x60
#define MHI_ECABAP_HI       0x64
#define MHI_CRCBAP_LO       0x68
#define MHI_CRCBAP_HI       0x6c
#define MHI_CRDB_LO         0x70
#define MHI_CRDB_HI         0x74
#define MHI_CTRLBASE_LO     0x80
#define MHI_CTRLBASE_HI     0x84
#define MHI_CTRLLIMIT_LO    0x88
#define MHI_CTRLLIMIT_HI    0x8c
#define MHI_DATABASE_LO     0x98
#define MHI_DATABASE_HI     0x9c
#define MHI_DATALIMIT_LO    0xa0
#define MHI_DATALIMIT_HI    0xa4
#define MHI_SOC_RESET_REQ   0xb0

#define CHDB_OFF            0x400
#define ERDB_OFF            0x800
#define BHI_OFF             0x900
#define BHIE_OFF            0xa00
#define DEBUG_OFF           0xf00

/* BHI registers, relative to BHI_OFF. */
#define BHI_VER_MINOR       0x00
#define BHI_VER_MAJOR       0x04
#define BHI_IMGADDR_LO      0x08
#define BHI_IMGADDR_HI      0x0c
#define BHI_IMGSIZE         0x10
#define BHI_IMGTXDB         0x18
#define BHI_INTVEC          0x20
#define BHI_EXECENV         0x28
#define BHI_STATUS          0x2c
#define BHI_ERRCODE         0x30
#define BHI_SERIALNU        0x40
#define BHI_NUMSEG          0x48

enum { MHI_RESET = 0, MHI_READY = 1, MHI_M0 = 2, MHI_M1 = 3,
       MHI_M2 = 4, MHI_M3 = 5, MHI_BHI_ST = 7, MHI_SYS_ERR = 0xff };
enum { CH_DISABLED = 0, CH_ENABLED = 1, CH_RUNNING = 2,
       CH_SUSPENDED = 3, CH_STOP = 4, CH_ERROR = 5 };
enum { CMD_NOP = 1, CMD_RESET = 16, CMD_STOP = 17, CMD_START = 18,
       CMD_SFR = 73 }; /* downstream mhi_init_sfr buffer (run205) */
enum { EVT_ST = 0x20, EVT_CC = 0x21, EVT_TX = 0x22, EVT_EE = 0x40 };
enum { CC_SUCCESS = 1, CC_EOT = 2, CC_OVERFLOW = 3, CC_EOB = 4,
       CC_UNDEFINED = 0x10 };
enum { CH_OUTBOUND = 1, CH_INBOUND = 2,
       CH_INBOUND_COALESCED = 3 }; /* mainline mhi.h chtype */

#define CTXT_SIZE   44
#define TRE_SIZE    16
#define MAX_TRE_LEN 0xffff
#define RING_BUDGET 4096 /* elements per doorbell, anti-livelock */


/* First-touch trace per window: distinguishes "guest never
 * probed PCIe2" from "probed, link/esoc blocked it" in one
 * live run.  Opt-in quirk device only; bounded output. */
static void trace_first(Sm8250MhiState *s, unsigned bit,
                        const char *what, hwaddr off, uint64_t val)
{
    if (s->trace_seen & (1u << bit)) {
        return;
    }
    s->trace_seen |= 1u << bit;
    error_report("sm8250-mhi: first %s off=0x%" HWADDR_PRIx
                 " val=0x%" PRIx64 " link=%d ltssm=%d perst=%d "
                 "esoc=%d", what, off, val, s->link_up,
                 s->ltssm_en, s->perst_asserted, s->esoc_power);
}

/* Bounded write trace: config/BAR programming sequence is the
 * owed evidence when probe stalls (run151 BUG t=112.5, MHI 0 B,
 * no guest mhi log lines).  Cap keeps output finite. */
static void trace_write(Sm8250MhiState *s, const char *what,
                        hwaddr off, uint64_t val)
{
    if (s->trace_writes >= 2000) {
        return;
    }
    s->trace_writes++;
    error_report("sm8250-mhi: %s off=0x%" HWADDR_PRIx
                 " val=0x%" PRIx64 " link=%d ee=%u state=%u",
                 what, off, val, s->link_up, s->ee, s->mhi_state);
}

/* Bounded MSI/event trace (run170): ctrlev never hit after
 * M0+AMSS, and both post gates skip silently when the ER0
 * ctxt DMA read fails.  Shares the write-trace budget. */
static bool trace_event_budget(Sm8250MhiState *s)
{
    if (s->trace_writes >= 2000) {
        return false;
    }
    s->trace_writes++;
    return true;
}

static bool link_up(Sm8250MhiState *s)
{
    if (s->external_modem) {
        /* Endpoint readiness is the peer process's verdict. */
        return s->ltssm_en && !s->perst_asserted &&
               s->modem_link_ready;
    }
    return s->ltssm_en && !s->perst_asserted && s->esoc_power;
}

static void modem_control_send(Sm8250MhiState *s, const char *json);
static void modem_control_sync(Sm8250MhiState *s);
static void modem_control_apply(Sm8250MhiState *s,
                                const uint8_t *buf, uint32_t len);

bool sm8250_mhi_link_up(Sm8250MhiState *s)
{
    return s->link_up;
}

static void update_irq(Sm8250MhiState *s)
{
    bool pending = false;
    int i;

    for (i = 0; i < SM8250_MHI_MAX_ER; i++) {
        pending |= s->er_pending[i] != 0;
    }
    qemu_set_irq(s->irq, pending);
}

static bool mhi_translate(Sm8250MhiState *s, uint64_t addr,
                          hwaddr *pa);

static void msi_send(Sm8250MhiState *s, uint32_t vector)
{
    uint32_t ctrl = s->ep_cfg[0x40 / 4] >> 16; /* MSI cap at 0x40 */
    uint64_t addr = ((uint64_t)s->ep_cfg[0x48 / 4] << 32) |
                    s->ep_cfg[0x44 / 4];
    uint32_t data = s->ep_cfg[0x4c / 4];
    uint32_t out = (data & ~0x1fu) | (vector & 0x1fu);
    MemTxResult res = MEMTX_ERROR;
    const char *why = "sent";
    hwaddr pa = addr;

    if (!(ctrl & 1)) { /* MSI enable */
        why = "disabled";
    } else if (!s->link_up) {
        why = "link-down";
    } else if (!addr) {
        why = "addr0";
    } else if (!mhi_translate(s, addr, &pa)) {
        why = "untranslated";
    } else if (s->smmu_translate &&
               (pa == SM8250_GIC_DIST_BASE + 0x40 ||
                pa == SM8250_GIC_DIST_BASE + 0x10040)) {
        /*
         * MBI doorbell: stock guest MSI addr IOVA
         * 0x20000040 data 0x360 (run171) translates via
         * CB51 to PA 0x17a10040 (run195; guest
         * iommu_map 0x20000000 -> 0x17a10000), the
         * SETSPI_NSR offset in the MBI frame at
         * dist+0x10000, data = INTID.  QEMU's GICv3 has
         * MBIS=0 and drops SETSPI writes, so pend the
         * SPI line directly (edge pulse; guest
         * configures these INTIDs edge-triggered).
         * INTIDs 864..895 wire to mbi-spi[0..31].
         */
        uint32_t intid = out & 0x1fff;

        if (intid >= 864 && intid < 896 && s->mbi_irq[intid - 864]) {
            qemu_set_irq(s->mbi_irq[intid - 864], 1);
            qemu_set_irq(s->mbi_irq[intid - 864], 0);
            res = MEMTX_OK;
            why = "setspi";
        } else {
            why = "setspi-range";
        }
    } else {
        /* Multiple-message: low data bits carry the vector. */
        address_space_stl_le(&address_space_memory, pa, out,
                             MEMTXATTRS_UNSPECIFIED, &res);
        if (res != MEMTX_OK) {
            why = "write-error";
        }
    }
    if (trace_event_budget(s)) {
        error_report("sm8250-mhi: msi %s ctrl=0x%x addr=0x%" PRIx64
                     " pa=0x%" HWADDR_PRIx " data=0x%x out=0x%x"
                     " vec=%u link=%d res=%d",
                     why, ctrl, addr, pa, data, out, vector,
                     s->link_up, res);
    }
}

static void raise_event_irq(Sm8250MhiState *s, uint32_t er, uint32_t vec)
{
    update_irq(s);
    msi_send(s, vec); /* msivec 0 is a real vector */
}

/* ---- guest RAM helpers ---- */

/*
 * With smmu-translate the guest DMA addresses are IOVAs
 * behind the apps SMMU (run171: ECABAP 0x20004000, MSI
 * 0x20000040; the unmapped aperture faulted every context
 * read and MSI write).  Translate per 4 KiB page through
 * the guest-programmed CB page tables; an address already
 * in DRAM that no CB maps is used identity (bypass/qtest
 * shape, as the GPU CP walk).  Untranslatable IOVAs fail
 * truthfully, never guessed.
 */
static bool mhi_translate(Sm8250MhiState *s, uint64_t addr,
                          hwaddr *pa)
{
    if (!s->smmu_translate) {
        *pa = addr;
        return true;
    }
    if (sm8250_apps_smmu_translate(addr, pa)) {
        return true;
    }
    if (addr >= SM8250_DRAM_BASE &&
        addr < SM8250_DRAM_BASE + SM8250_DRAM_SIZE_MAX) {
        *pa = addr;
        return true;
    }
    return false;
}

static bool mhi_dma_rw(Sm8250MhiState *s, uint64_t addr, void *buf,
                       uint32_t len, bool write)
{
    uint8_t *p = buf;

    while (len) {
        hwaddr pa;
        uint32_t chunk = MIN(len, 0x1000 - (uint32_t)(addr & 0xfff));
        MemTxResult res;

        if (!mhi_translate(s, addr, &pa)) {
            if (trace_event_budget(s)) {
                error_report("sm8250-mhi: dma %s iova=0x%" PRIx64
                             " untranslated", write ? "wr" : "rd",
                             addr);
            }
            return false;
        }
        res = write ? address_space_write(&address_space_memory, pa,
                                          MEMTXATTRS_UNSPECIFIED,
                                          p, chunk)
                    : address_space_read(&address_space_memory, pa,
                                         MEMTXATTRS_UNSPECIFIED,
                                         p, chunk);
        if (res != MEMTX_OK) {
            return false;
        }
        addr += chunk;
        p += chunk;
        len -= chunk;
    }
    return true;
}

static bool dma_read(Sm8250MhiState *s, uint64_t addr, void *buf,
                     uint32_t len)
{
    if (s->ctrlbase && s->ctrllimit &&
        (addr < s->ctrlbase || addr > s->ctrllimit ||
         len - 1 > s->ctrllimit - addr)) {
        qemu_log_mask(LOG_GUEST_ERROR,
                      "sm8250-mhi: ctrl DMA 0x%" PRIx64 "+%u outside "
                      "MHICTRLBASE/LIMIT\n", addr, len);
        return false;
    }
    return mhi_dma_rw(s, addr, buf, len, false);
}

static bool dma_write(Sm8250MhiState *s, uint64_t addr, const void *buf,
                      uint32_t len)
{
    if (s->ctrlbase && s->ctrllimit &&
        (addr < s->ctrlbase || addr > s->ctrllimit ||
         len - 1 > s->ctrllimit - addr)) {
        qemu_log_mask(LOG_GUEST_ERROR,
                      "sm8250-mhi: ctrl DMA 0x%" PRIx64 "+%u outside "
                      "MHICTRLBASE/LIMIT\n", addr, len);
        return false;
    }
    return mhi_dma_rw(s, addr, (void *)buf, len, true);
}

static bool data_read(Sm8250MhiState *s, uint64_t addr, void *buf,
                      uint32_t len)
{
    return mhi_dma_rw(s, addr, buf, len, false);
}

static bool data_write(Sm8250MhiState *s, uint64_t addr,
                       const void *buf, uint32_t len)
{
    return mhi_dma_rw(s, addr, (void *)buf, len, true);
}

typedef struct {
    uint32_t w0, w1, w2;      /* chcfg/chtype/erindex or ev fields */
    uint64_t rbase, rlen, rp, wp;
} Ctxt;

static bool ctxt_read(Sm8250MhiState *s, uint64_t base, uint32_t idx,
                      Ctxt *c)
{
    uint8_t buf[CTXT_SIZE];

    if (!base || !dma_read(s, base + (uint64_t)idx * CTXT_SIZE,
                           buf, CTXT_SIZE)) {
        return false;
    }
    c->w0 = ldl_le_p(buf);
    c->w1 = ldl_le_p(buf + 4);
    c->w2 = ldl_le_p(buf + 8);
    c->rbase = ldq_le_p(buf + 12);
    c->rlen = ldq_le_p(buf + 20);
    c->rp = ldq_le_p(buf + 28);
    c->wp = ldq_le_p(buf + 36);
    return true;
}

static void ctxt_write_rp(Sm8250MhiState *s, uint64_t base, uint32_t idx,
                          uint64_t rp)
{
    uint8_t buf[8];

    stq_le_p(buf, rp);
    dma_write(s, base + (uint64_t)idx * CTXT_SIZE + 28, buf, 8);
}

static uint64_t ring_next(const Ctxt *c, uint64_t p)
{
    p += TRE_SIZE;
    if (p >= c->rbase + c->rlen) {
        p = c->rbase; /* wrap */
    }
    return p;
}

static bool ring_ptr_valid(const Ctxt *c, uint64_t p)
{
    return c->rbase && c->rlen >= 2 * TRE_SIZE &&
           !(c->rlen % TRE_SIZE) && p >= c->rbase &&
           p < c->rbase + c->rlen && !((p - c->rbase) % TRE_SIZE);
}

/* ---- event ring ---- */

static void post_event(Sm8250MhiState *s, uint32_t er, uint64_t ptr,
                       uint32_t code, uint32_t len, uint32_t chan,
                       uint32_t type)
{
    Ctxt c = { 0 };
    uint8_t tre[TRE_SIZE];
    uint64_t next;

    if (er >= s->num_er || !ctxt_read(s, s->ecabap, er, &c) ||
        !ring_ptr_valid(&c, c.wp) || !ring_ptr_valid(&c, c.rp)) {
        error_report("sm8250-mhi: post er=%u type=0x%x code=%u "
                     "result=bad-ctxt ecabap=0x%" PRIx64
                     " w0=0x%x w1=0x%x w2=0x%x rbase=0x%" PRIx64
                     " rlen=0x%" PRIx64 " rp=0x%" PRIx64
                     " wp=0x%" PRIx64, er, type, code, s->ecabap,
                     c.w0, c.w1, c.w2, c.rbase, c.rlen, c.rp, c.wp);
        return;
    }
    /* Device is event producer: write at ctxt_rp, advance
     * ctxt_rp; ctxt_wp is host-owned recycle pointer, read
     * only (MHI spec; run167 guest saw no events because
     * wp was advanced instead).  Full when next rp == wp. */
    next = ring_next(&c, c.rp);
    if (next == c.wp) { /* full: one slot stays empty */
        qemu_log_mask(LOG_GUEST_ERROR,
                      "sm8250-mhi: event ring %u full, event dropped\n", er);
        s->syserr = true;
        return;
    }
    stq_le_p(tre, ptr);
    stl_le_p(tre + 8, (code << 24) | (len & 0xffff));
    stl_le_p(tre + 12, (chan << 24) | (type << 16));
    if (!dma_write(s, c.rp, tre, TRE_SIZE)) {
        error_report("sm8250-mhi: post er=%u type=0x%x code=%u "
                     "result=dma-write-fail rp=0x%" PRIx64,
                     er, type, code, c.rp);
        return;
    }
    ctxt_write_rp(s, s->ecabap, er, next);
    s->er_pending[er]++;
    if (trace_event_budget(s)) {
        error_report("sm8250-mhi: post er=%u chan=%u type=0x%x code=%u "
                     "len=%u ptr=0x%" PRIx64 " "
                     "result=posted ecabap=0x%" PRIx64
                     " w0=0x%x w1=0x%x w2=0x%x rbase=0x%" PRIx64
                     " rlen=0x%" PRIx64 " rp=0x%" PRIx64
                     "->0x%" PRIx64 " wp=0x%" PRIx64,
                     er, chan, type, code, len, ptr, s->ecabap,
                     c.w0, c.w1, c.w2,
                     c.rbase, c.rlen, c.rp, next, c.wp);
    }
    raise_event_irq(s, er, c.w2 /* msivec */);
}

static uint32_t chan_er(Sm8250MhiState *s, uint32_t chan)
{
    Ctxt c = { 0 };

    if (ctxt_read(s, s->ccabap, chan, &c) && c.w2 < s->num_er) {
        return c.w2;
    }
    return 0;
}

/* ---- transfer rings ---- */

static void process_chan(Sm8250MhiState *s, uint32_t chan);
static void link_update(Sm8250MhiState *s);
static void esoc_drive_outputs(Sm8250MhiState *s);


/* Inbound payloads are packets (QRTR/QMI/RMNET): one queued
 * frame fills TREs in order and never coalesces with the next
 * frame into one TRE, or the guest packet parser sees a merged
 * length.  Queue elements are GByteArray frames. */
static void pending_clear(Sm8250MhiState *s, uint32_t chan)
{
    GByteArray *f;
    if (!s->pending[chan]) {
        return;
    }
    while ((f = g_queue_pop_head(s->pending[chan])) != NULL) {
        g_byte_array_free(f, TRUE);
    }
    s->pending_bytes[chan] = 0;
}

static void pending_push(Sm8250MhiState *s, uint32_t chan,
                         const uint8_t *data, uint32_t len)
{
    GByteArray *f = g_byte_array_new();
    if (!s->pending[chan]) {
        s->pending[chan] = g_queue_new();
    }
    g_byte_array_append(f, data, len);
    g_queue_push_tail(s->pending[chan], f);
    s->pending_bytes[chan] += len;
}

void sm8250_mhi_inject(Sm8250MhiState *s, uint32_t chan,
                       const uint8_t *data, uint32_t len)
{
    if (chan >= s->max_chan || !len) {
        return;
    }
    if (s->pending_bytes[chan] + len > (1u << 20)) {
        qemu_log_mask(LOG_GUEST_ERROR,
                      "sm8250-mhi: chan %u pending queue full, dropped\n",
                      chan);
        return;
    }
    pending_push(s, chan, data, len);
    if (!s->in_xfer) {
        process_chan(s, chan);
    }
}

void sm8250_mhi_set_xfer_handler(Sm8250MhiState *s,
                                 Sm8250MhiXferFn fn, void *opaque)
{
    s->xfer_fn = fn;
    s->xfer_opaque = opaque;
}

/* ---- modem peer chardev ---- */

#define MODEM_FRAME_MAX (1u << 20)

static int modem_chr_can_read(void *opaque)
{
    return 4096;
}

static void modem_chr_read(void *opaque, const uint8_t *buf, int size)
{
    Sm8250MhiState *s = opaque;

    if (!s->modem_rx) {
        s->modem_rx = g_byte_array_new();
    }
    g_byte_array_append(s->modem_rx, buf, size);
    for (;;) {
        uint32_t len, chan;

        if (s->modem_rx->len < 5) {
            return;
        }
        len = ldl_be_p(s->modem_rx->data);
        if (!len || len > MODEM_FRAME_MAX) {
            qemu_log_mask(LOG_GUEST_ERROR,
                          "sm8250-mhi: bad modem frame length %u, "
                          "stream dropped\n", len);
            g_byte_array_set_size(s->modem_rx, 0);
            return;
        }
        if (s->modem_rx->len < 4 + len) {
            return; /* partial frame */
        }
        chan = s->modem_rx->data[4];
        if (chan == 255 && len > 1) {
            modem_control_apply(s, s->modem_rx->data + 5, len - 1);
        } else if (chan < s->max_chan && len > 1) {
            sm8250_mhi_inject(s, chan, s->modem_rx->data + 5,
                              len - 1);
        } else {
            qemu_log_mask(LOG_GUEST_ERROR,
                          "sm8250-mhi: modem frame chan %u len %u "
                          "dropped\n", chan, len);
        }
        g_byte_array_remove_range(s->modem_rx, 0, 4 + len);
    }
}

static void modem_chr_event(void *opaque, QEMUChrEvent event)
{
    Sm8250MhiState *s = opaque;

    if (event == CHR_EVENT_CLOSED && s->modem_rx) {
        g_byte_array_set_size(s->modem_rx, 0);
    }
    if (s->external_modem && event == CHR_EVENT_OPENED) {
        modem_control_sync(s);
    }
    if (s->external_modem && event == CHR_EVENT_CLOSED) {
        /* Peer died: modem absent, never stale-ready. */
        s->modem_link_ready = false;
        s->modem_status = false;
        s->modem_errfatal = false;
        s->modem_wake_n = true;
        s->esoc_power = false;
        s->bhi_pending = false;
        s->ee = SM8250_MHI_EE_PBL;
        esoc_drive_outputs(s);
        link_update(s);
        update_irq(s);
    }
}

/* Returns 0, or negative completion-code magnitude. */
static int modem_chr_send(Sm8250MhiState *s, uint32_t chan,
                          const uint8_t *data, uint32_t len)
{
    g_autofree uint8_t *frame = g_malloc(5 + len);

    stl_be_p(frame, len + 1);
    frame[4] = chan;
    memcpy(frame + 5, data, len);
    if (qemu_chr_fe_write_all(&s->modem_chr, frame, 5 + len) !=
        (int)(5 + len)) {
        return -CC_UNDEFINED;
    }
    return 0;
}

static void process_chan(Sm8250MhiState *s, uint32_t chan)
{
    Ctxt c = { 0 };
    int budget = RING_BUDGET;

    if (chan >= s->max_chan) {
        return;
    }
    if (s->mhi_state != MHI_M0 || s->chan_state[chan] != CH_RUNNING) {
        qemu_log_mask(LOG_GUEST_ERROR,
                      "sm8250-mhi: chan %u doorbell before M0/START "
                      "(state %u chan-state %u), ignored\n",
                      chan, s->mhi_state, s->chan_state[chan]);
        return;
    }
    if (!ctxt_read(s, s->ccabap, chan, &c)) {
        qemu_log_mask(LOG_GUEST_ERROR,
                      "sm8250-mhi: chan %u context unreadable\n", chan);
        return;
    }
    /* Doorbell value is the host's new WP; trust it over ctxt wp. */
    if (s->chan_db[chan]) {
        c.wp = s->chan_db[chan];
    }
    if (!ring_ptr_valid(&c, c.rp) || !ring_ptr_valid(&c, c.wp)) {
        qemu_log_mask(LOG_GUEST_ERROR,
                      "sm8250-mhi: chan %u bad ring rp/wp\n", chan);
        return;
    }

    while (c.rp != c.wp && budget-- > 0) {
        uint8_t tre[TRE_SIZE];
        uint64_t ptr, tre_ptr = c.rp;
        uint32_t len, dword1, type;
        bool chain, ieob, ieot;

        if (!dma_read(s, c.rp, tre, TRE_SIZE)) {
            break;
        }
        tre_ptr = c.rp;
        ptr = ldq_le_p(tre);
        len = ldl_le_p(tre + 8) & MAX_TRE_LEN;
        dword1 = ldl_le_p(tre + 12);
        type = (dword1 >> 16) & 0xff;
        chain = dword1 & 1;
        ieob = (dword1 >> 8) & 1;
        ieot = (dword1 >> 9) & 1;
        if (type != 2 /* MHI_PKT_TYPE_TRANSFER */) {
            qemu_log_mask(LOG_GUEST_ERROR,
                          "sm8250-mhi: chan %u bad TRE type %u\n",
                          chan, type);
            break;
        }

        if (c.w1 == CH_INBOUND || c.w1 == CH_INBOUND_COALESCED) {
            GByteArray *q = s->pending[chan] ?
                g_queue_peek_head(s->pending[chan]) : NULL;
            uint32_t n;

            if (!q || !q->len) {
                break; /* no payload yet: leave TRE posted */
            }
            n = MIN(len, q->len);
            if (!data_write(s, ptr, q->data, n)) {
                break;
            }
            g_byte_array_remove_range(q, 0, n);
            s->pending_bytes[chan] -= n;
            if (!q->len) {
                g_queue_pop_head(s->pending[chan]);
                g_byte_array_free(q, TRUE);
            }
            c.rp = ring_next(&c, c.rp);
            ctxt_write_rp(s, s->ccabap, chan, c.rp);
            if (!chain) {
                /* Event ptr is the TRE address, not the buffer:
                 * guest validates it against the ring DMA base
                 * and drops buffer-address events (run208). */
                post_event(s, chan_er(s, chan), tre_ptr,
                           ieot || !ieob ? CC_EOT : CC_EOB, n, chan,
                           EVT_TX);
            }
        } else if (c.w1 != CH_OUTBOUND) {
            /* Offload/unknown chtype is not outbound: draining
             * it invents completions for buffers the peer
             * never filled (run198 RSC chan 104, chtype 3). */
            qemu_log_mask(LOG_GUEST_ERROR,
                          "sm8250-mhi: chan %u chtype %u not "
                          "drained\n", chan, c.w1);
            break;
        } else { /* outbound */
            g_autofree uint8_t *buf = g_malloc(len ? len : 1);
            int ret = 0;
            uint32_t code;

            if (len && !data_read(s, ptr, buf, len)) {
                break;
            }
            s->in_xfer = true;
            if (s->xfer_fn) {
                ret = s->xfer_fn(s->xfer_opaque, chan, buf, len);
            } else if (qemu_chr_fe_backend_connected(&s->modem_chr)) {
                ret = modem_chr_send(s, chan, buf, len);
            } else if (s->external_modem) {
                /* Absent peer is absent modem, not loopback. */
                ret = -CC_UNDEFINED;
            } else if (s->loopback) {
                uint32_t pair = chan ^ 1;

                if (pair < s->max_chan) {
                    pending_push(s, pair, buf, len);
                }
            }
            s->in_xfer = false;
            c.rp = ring_next(&c, c.rp);
            ctxt_write_rp(s, s->ccabap, chan, c.rp);
            if (!chain) {
                code = ret ? (ret < 0 && ret >= -255 ? -ret
                                                     : CC_UNDEFINED)
                           : ieot ? CC_EOT : ieob ? CC_EOB : CC_SUCCESS;
                post_event(s, chan_er(s, chan), tre_ptr, code, len, chan,
                           EVT_TX);
            }
            /* Loopback/handler answer may complete the pair now. */
            if ((chan ^ 1) < s->max_chan && s->proc_depth < 4 &&
                s->chan_state[chan ^ 1] == CH_RUNNING) {
                s->proc_depth++;
                process_chan(s, chan ^ 1);
                s->proc_depth--;
                /* Pair processing may have touched our ctxt; the
                 * rp we hold is still ours, wp unchanged. */
            }
        }
    }
    if (budget < 0) {
        qemu_log_mask(LOG_GUEST_ERROR,
                      "sm8250-mhi: chan %u ring budget exhausted\n", chan);
    }
}

/* ---- command ring ---- */

static void set_chan_state(Sm8250MhiState *s, uint32_t chan, uint8_t st)
{
    Ctxt c = { 0 };
    uint8_t buf[4];

    s->chan_state[chan] = st;
    if (ctxt_read(s, s->ccabap, chan, &c)) {
        /* chcfg low byte = channel state (UNVERIFIED field). */
        stl_le_p(buf, (c.w0 & ~0xffu) | st);
        dma_write(s, s->ccabap + (uint64_t)chan * CTXT_SIZE, buf, 4);
    }
}

static void process_cmd(Sm8250MhiState *s)
{
    Ctxt c = { 0 };
    int budget = RING_BUDGET;

    if (s->mhi_state != MHI_M0) {
        qemu_log_mask(LOG_GUEST_ERROR,
                      "sm8250-mhi: command doorbell before M0 "
                      "(state %u), ignored\n", s->mhi_state);
        return;
    }
    if (!ctxt_read(s, s->crcbap, 0, &c)) {
        qemu_log_mask(LOG_GUEST_ERROR,
                      "sm8250-mhi: command context unreadable\n");
        return;
    }
    if (s->crdb_wp) {
        c.wp = s->crdb_wp;
    }
    if (!ring_ptr_valid(&c, c.rp) || !ring_ptr_valid(&c, c.wp)) {
        qemu_log_mask(LOG_GUEST_ERROR, "sm8250-mhi: bad cmd ring rp/wp\n");
        return;
    }
    while (c.rp != c.wp && budget-- > 0) {
        uint8_t tre[TRE_SIZE];
        uint32_t dword1, cmd, chan, code = CC_SUCCESS;
        uint64_t elem = c.rp;

        if (!dma_read(s, c.rp, tre, TRE_SIZE)) {
            break;
        }
        dword1 = ldl_le_p(tre + 12);
        chan = dword1 >> 24;
        cmd = (dword1 >> 16) & 0xff;
        c.rp = ring_next(&c, c.rp);
        ctxt_write_rp(s, s->crcbap, 0, c.rp);

        if (cmd == CMD_NOP) {
            continue;
        }
        if (chan >= s->max_chan) {
            code = CC_UNDEFINED;
        } else {
            switch (cmd) {
            case CMD_START:
                set_chan_state(s, chan, CH_RUNNING);
                break;
            case CMD_STOP:
                set_chan_state(s, chan, CH_STOP);
                break;
            case CMD_RESET:
                set_chan_state(s, chan, CH_DISABLED);
                pending_clear(s, chan);
                break;
            case CMD_SFR:
                /* Host registers its zeroed 255 B SFR (subsystem
                 * failure reason) buffer, chan 0, before START
                 * batch (run205: mhi_init_sfr caller, buffer head
                 * zero).  Accept it; no failure string is invented
                 * for a simulated modem that has not crashed. */
                error_report("sm8250-mhi: SFR buffer ptr 0x%" PRIx64
                             " len %u", ldq_le_p(tre),
                             ldl_le_p(tre + 8) & 0xffff);
                break;
            default: {
                uint8_t buf[64];
                uint32_t n = MIN(ldl_le_p(tre + 8) & 0xffff,
                                 (uint32_t)sizeof(buf));
                code = CC_UNDEFINED;
                if (n && dma_read(s, ldq_le_p(tre), buf, n)) {
                    error_report("sm8250-mhi: unknown command %u "
                                 "buffer %u B head %02x%02x%02x%02x"
                                 "%02x%02x%02x%02x", cmd, n,
                                 buf[0], buf[1], buf[2], buf[3],
                                 buf[4], buf[5], buf[6], buf[7]);
                }
                error_report(
                              "sm8250-mhi: unknown command %u chan %u "
                              "ptr 0x%" PRIx64 " dword0 0x%x "
                              "dword1 0x%x\n", cmd, chan,
                              ldq_le_p(tre), ldl_le_p(tre + 8),
                              dword1);
                break;
            }
            }
        }
        if (trace_event_budget(s)) {
            error_report("sm8250-mhi: cmd %u chan %u er 0 "
                         "code %u", cmd, chan, code);
        }
        /* CMD_COMPLETION goes to primary ER0, never the
         * channel data ER: HW channels 100/104 use client-
         * managed ER7/8, where a CC event is misrouted as
         * pending data into mhi_netdev_status_cb before
         * netdev linkage exists (run198 null+0x80 panic).
         * Mainline EP: mhi_ep_send_cmd_comp_event -> ER0. */
        post_event(s, 0, elem, code, 0, chan, EVT_CC);
        if (cmd == CMD_START && chan < s->max_chan) {
            process_chan(s, chan); /* drain anything already posted */
        }
    }
}

/* ---- MHI state / link ---- */

static void mhi_reset_state(Sm8250MhiState *s)
{
    int i;

    s->mhi_state = s->link_up ? MHI_READY : MHI_RESET;
    if (!s->external_modem) {
        s->ee = s->exec_env;
    }
    /* External modem: EE is peer-owned state (PBL/SBL/AMSS);
     * link reset must not promote SBL to the local default. */
    s->syserr = false;
    s->bhi_status = 0;
    memset(s->chan_state, 0, sizeof(s->chan_state));
    memset(s->er_pending, 0, sizeof(s->er_pending));
    for (i = 0; i < SM8250_MHI_MAX_CHAN; i++) {
        pending_clear(s, i);
    }
    update_irq(s);
}

static void link_update(Sm8250MhiState *s)
{
    bool up = link_up(s);

    if (up == s->link_up) {
        return;
    }
    s->link_up = up;
    qemu_set_irq(s->link_irq, up);
    error_report("sm8250-mhi: PCIe2 link %s ltssm=%d perst=%d "
                 "esoc=%d", up ? "up L0" : "down", s->ltssm_en,
                 s->perst_asserted, s->esoc_power);
    /* Endpoint reset follows link: config/MHI state is lost. */
    mhi_reset_state(s);
}

void sm8250_mhi_set_perst(Sm8250MhiState *s, bool asserted)
{
    s->perst_asserted = asserted;
    link_update(s);
    if (s->external_modem) {
        modem_control_sync(s);
    }
}

/*
 * eSoC handshake (esoc-mdm-4x semantics): AP asserts
 * ap2mdm-status to power the modem and waits for
 * mdm2ap-status; mdm2ap-errfatal high would mean modem
 * fatal, so it stays low (no fatal modelled).  Asserting
 * ap2mdm-errfatal (AP fatal) or dropping ap2mdm-status
 * shuts the modem down.  Power-up is delayed so the status
 * edge lands after the guest arms its IRQ, as on hardware;
 * the exact SDX55 boot time is UNVERIFIED, 10 ms is a
 * labelled model value well inside esoc wait timeouts.
 * PERST# (msm_pcie: asserted through controller init,
 * deasserted after power/clocks, then LTSSM) is guest-driven
 * on its own GPIO; link_up() conjoins power, PERST# and
 * LTSSM_EN, so any guest order is modelled truthfully.
 */
#define ESOC_POWERUP_MS 10

static void esoc_drive_outputs(Sm8250MhiState *s)
{
    if (s->external_modem) {
        qemu_set_irq(s->mdm2ap_status_irq, s->modem_status);
        qemu_set_irq(s->mdm2ap_errfatal_irq, s->modem_errfatal);
        qemu_set_irq(s->mdm2ap_wake_irq, s->modem_wake_n);
        return;
    }
    qemu_set_irq(s->mdm2ap_status_irq, s->esoc_power);
    qemu_set_irq(s->mdm2ap_errfatal_irq, 0);
    /* PCIe WAKE# (tlmm87 wake-gpio) is active-low: endpoint
     * pulls it low when ready.  Modelled ready with modem
     * power, before PERST#/LTSSM.  Driving it high instead
     * froze run141 at mdm powerup t=96.9 (wake IRQ storm). */
    qemu_set_irq(s->mdm2ap_wake_irq, !s->esoc_power);
}

static void esoc_set_power(Sm8250MhiState *s, bool on)
{
    if (s->esoc_power == on) {
        esoc_drive_outputs(s);
        return;
    }
    s->esoc_power = on;
    error_report("sm8250-mhi: esoc modem %s ap2mdm-status=%d "
                 "ap2mdm-errfatal=%d mdm2ap-status=%d "
                 "mdm2ap-errfatal=0 perst=%d ltssm=%d",
                 on ? "powered" : "off", s->ap2mdm_status,
                 s->ap2mdm_errfatal, on, s->perst_asserted,
                 s->ltssm_en);
    esoc_drive_outputs(s);
    link_update(s);
}

static void esoc_timer_cb(void *opaque)
{
    Sm8250MhiState *s = opaque;

    if (s->ap2mdm_status && !s->ap2mdm_errfatal) {
        esoc_set_power(s, true);
    }
}

static void esoc_eval(Sm8250MhiState *s)
{
    if (s->external_modem) {
        modem_control_sync(s);
        return;
    }
    if (!s->esoc_handshake) {
        return;
    }
    if (s->ap2mdm_status && !s->ap2mdm_errfatal) {
        if (!s->esoc_power && !timer_pending(s->esoc_timer)) {
            timer_mod(s->esoc_timer,
                      qemu_clock_get_ms(QEMU_CLOCK_VIRTUAL) +
                      ESOC_POWERUP_MS);
        }
    } else {
        timer_del(s->esoc_timer);
        esoc_set_power(s, false);
    }
}

void sm8250_mhi_set_power(Sm8250MhiState *s, bool on)
{
    esoc_set_power(s, on);
}


/* ---- external SDX55 process (separate simulated hardware) ---- */

static void modem_control_send(Sm8250MhiState *s, const char *json)
{
    if (!s->external_modem ||
        !qemu_chr_fe_backend_connected(&s->modem_chr)) {
        return; /* absent peer: modem absent, nothing faked */
    }
    modem_chr_send(s, 255, (const uint8_t *)json, strlen(json));
}

static void modem_control_sync(Sm8250MhiState *s)
{
    g_autofree char *json;

    if (s->modem_sync_valid &&
        s->modem_sync_ap == s->ap2mdm_status &&
        s->modem_sync_err == s->ap2mdm_errfatal &&
        s->modem_sync_perst == s->perst_asserted &&
        s->modem_sync_ltssm == s->ltssm_en) {
        return; /* TLMM re-drives pins; no ping-pong */
    }
    s->modem_sync_valid = true;
    s->modem_sync_ap = s->ap2mdm_status;
    s->modem_sync_err = s->ap2mdm_errfatal;
    s->modem_sync_perst = s->perst_asserted;
    s->modem_sync_ltssm = s->ltssm_en;
    json = g_strdup_printf(
        "{\"type\":\"ap2mdm_status\",\"level\":%s}",
        s->ap2mdm_status ? "true" : "false");
    modem_control_send(s, json);
    g_free(json);
    json = g_strdup_printf(
        "{\"type\":\"ap2mdm_errfatal\",\"level\":%s}",
        s->ap2mdm_errfatal ? "true" : "false");
    modem_control_send(s, json);
    g_free(json);
    json = g_strdup_printf(
        "{\"type\":\"perst_asserted\",\"level\":%s}",
        s->perst_asserted ? "true" : "false");
    modem_control_send(s, json);
    g_free(json);
    json = g_strdup_printf(
        "{\"type\":\"ltssm_en\",\"level\":%s}",
        s->ltssm_en ? "true" : "false");
    modem_control_send(s, json);
    g_free(json);
    json = g_strdup_printf(
        "{\"type\":\"tick\",\"virtual_ms\":%" PRId64 "}",
        qemu_clock_get_ms(QEMU_CLOCK_VIRTUAL));
    modem_control_send(s, json);
}

static void modem_tick_cb(void *opaque)
{
    Sm8250MhiState *s = opaque;
    g_autofree char *json;

    if (!s->external_modem) {
        return;
    }
    json = g_strdup_printf(
        "{\"type\":\"tick\",\"virtual_ms\":%" PRId64 "}",
        qemu_clock_get_ms(QEMU_CLOCK_VIRTUAL));
    modem_control_send(s, json);
    timer_mod(s->modem_tick_timer,
              qemu_clock_get_ms(QEMU_CLOCK_VIRTUAL) + 10);
}

static void modem_control_apply(Sm8250MhiState *s,
                                const uint8_t *buf, uint32_t len)
{
    g_autofree char *json = g_strndup((const char *)buf, len);
    QObject *obj = qobject_from_json(json, NULL);
    QDict *d;
    const char *type;

    if (!s->external_modem || !obj ||
        qobject_type(obj) != QTYPE_QDICT) {
        qobject_unref(obj);
        return;
    }
    d = qobject_to(QDict, obj);
    type = qdict_get_try_str(d, "type");
    if (type && !strcmp(type, "state")) {
        const char *power = qdict_get_try_str(d, "power");
        int64_t ack = qdict_get_try_int(d, "bhi_ack", -1);

        s->esoc_power = power && !strcmp(power, "on");
        s->modem_status = qdict_get_try_bool(d, "mdm2ap_status",
                                             false);
        s->modem_errfatal = qdict_get_try_bool(d, "mdm2ap_errfatal",
                                               false);
        s->modem_wake_n = qdict_get_try_int(d, "wake_n", 1) != 0;
        s->modem_link_ready = qdict_get_try_bool(d, "link_ready",
                                                 false);
        esoc_drive_outputs(s);
        link_update(s);
        {
            uint32_t ee = qdict_get_try_int(d, "ee", s->ee);

            if (ee != s->ee) {
                s->ee = ee;
                /* Guest fw-load waits AMSS on EE-change
                 * event (run164: IRQ alone, createdev
                 * never hit, esoc cycle). */
                {
                    Ctxt c = { 0 };
                    bool ok = ctxt_read(s, s->ecabap, 0, &c);

                    if (trace_event_budget(s)) {
                        error_report("sm8250-mhi: ee-gate ee=%u "
                                     "ecabap=0x%" PRIx64 " ctxt_ok=%d"
                                     " w0=0x%x w1=0x%x w2=0x%x"
                                     " rbase=0x%" PRIx64
                                     " rlen=0x%" PRIx64
                                     " rp=0x%" PRIx64
                                     " wp=0x%" PRIx64,
                                     ee, s->ecabap, ok, c.w0, c.w1,
                                     c.w2, c.rbase, c.rlen, c.rp,
                                     c.wp);
                    }
                    if (ok && c.rbase) {
                        post_event(s, 0, 0, ee, 0, 0, EVT_EE);
                    } else {
                        raise_event_irq(s, 0, s->bhi_intvec);
                    }
                }
            }
        }
        if (s->bhi_pending && ack == s->bhi_pending_seq) {
            s->bhi_pending = false;
            s->bhi_status = (2u << 30) | s->bhi_pending_seq;
            raise_event_irq(s, 0, s->bhi_intvec);
        }
        error_report("sm8250-mhi: external modem boot=%s "
                     "status=%d wake_n=%d link_ready=%d ee=%u",
                     qdict_get_try_str(d, "boot") ?: "?",
                     s->modem_status, s->modem_wake_n,
                     s->modem_link_ready, s->ee);
    } else {
        qemu_log_mask(LOG_GUEST_ERROR,
                      "sm8250-mhi: modem control %s\n", json);
    }
    qobject_unref(obj);
}

static void mhi_set_state(Sm8250MhiState *s, uint32_t want)
{
    if (!s->link_up) {
        qemu_log_mask(LOG_GUEST_ERROR,
                      "sm8250-mhi: MHICTRL state %u with link down\n",
                      want);
        return;
    }
    if (want == MHI_M0) {
        if (!s->ccabap || !s->ecabap || !s->crcbap) {
            qemu_log_mask(LOG_GUEST_ERROR,
                          "sm8250-mhi: M0 before context bases "
                          "programmed, refused\n");
            s->syserr = true;
            return;
        }
        if (s->ctrlbase && s->ctrllimit &&
            (s->ctrlbase >> 32) != (s->ctrllimit >> 32)) {
            qemu_log_mask(LOG_GUEST_ERROR,
                          "sm8250-mhi: MHICTRLBASE/LIMIT upper halves "
                          "differ, M0 refused\n");
            s->syserr = true;
            return;
        }
    }
    if (want > MHI_M3 && want != MHI_BHI_ST) {
        qemu_log_mask(LOG_GUEST_ERROR,
                      "sm8250-mhi: bad MHICTRL state %u\n", want);
        return;
    }
    s->mhi_state = want;
    if (want == MHI_M0 || want == MHI_M1 || want == MHI_M3) {
        /* Ctrl handler accepts M0/M1/M3 state events only;
         * READY is invalid there.  On M0, replay EE: an EE
         * change delivered before ER0/M0 was invisible and
         * mission mode is queued only from the EE event. */
        Ctxt c = { 0 };
        bool ok = ctxt_read(s, s->ecabap, 0, &c);

        if (trace_event_budget(s)) {
            error_report("sm8250-mhi: state-gate want=%u ee=%u "
                         "ecabap=0x%" PRIx64 " ctxt_ok=%d"
                         " w0=0x%x w1=0x%x w2=0x%x"
                         " rbase=0x%" PRIx64 " rlen=0x%" PRIx64
                         " rp=0x%" PRIx64 " wp=0x%" PRIx64,
                         want, s->ee, s->ecabap, ok, c.w0, c.w1,
                         c.w2, c.rbase, c.rlen, c.rp, c.wp);
        }
        if (ok && c.rbase) {
            post_event(s, 0, 0, want, 0, 0, EVT_ST);
            if (want == MHI_M0 && s->ee != SM8250_MHI_EE_PBL) {
                /* SBL too (run218): EE=1 arrived before
                 * ECABAP was programmed, event dropped,
                 * guest never created Sahara chan2/3
                 * devices for mdm_helper's IMG transfer. */
                post_event(s, 0, 0, s->ee, 0, 0, EVT_EE);
            }
        }
    }
}

/* ---- MHI BAR ---- */

static uint32_t mhi_read32(Sm8250MhiState *s, hwaddr off)
{
    if (!s->link_up) {
        return 0xffffffffu; /* link down: all-ones, like PCIe */
    }
    if (off >= CHDB_OFF && off < CHDB_OFF + SM8250_MHI_MAX_CHAN * 8) {
        uint32_t chan = (off - CHDB_OFF) / 8;

        return off & 4 ? s->chan_db[chan] >> 32 : s->chan_db[chan];
    }
    if (off >= ERDB_OFF && off < ERDB_OFF + SM8250_MHI_MAX_ER * 8) {
        uint32_t er = (off - ERDB_OFF) / 8;

        return off & 4 ? s->er_db[er] >> 32 : s->er_db[er];
    }
    if (off >= BHI_OFF && off < BHI_OFF + 0xc8) {
        switch (off - BHI_OFF) {
        case BHI_VER_MINOR: return 0;
        case BHI_VER_MAJOR: return 1;
        case BHI_IMGADDR_LO: return s->bhi_imgaddr_lo;
        case BHI_IMGADDR_HI: return s->bhi_imgaddr_hi;
        case BHI_IMGSIZE: return s->bhi_imgsize;
        case BHI_INTVEC: return s->bhi_intvec;
        case BHI_EXECENV: return s->ee;
        case BHI_STATUS: return s->bhi_status;
        case BHI_SERIALNU: return 0;
        case BHI_NUMSEG: return 0; /* no BHIe segments */
        default: return 0;
        }
    }
    switch (off) {
    case MHI_MHIREGLEN: return 0xf00; /* caps follow, zeroed */
    case MHI_MHIVER: return 0x01000000; /* 1.0, UNVERIFIED encoding */
    case MHI_MHICFG:
        /* NHWER|NER|NHWCH|NCH, count-1 (UNVERIFIED). */
        return ((s->num_er - 1) << 24) | ((s->num_er - 1) << 16) |
               ((s->max_chan - 1) << 8) | (s->max_chan - 1);
    case MHI_CHDBOFF: return CHDB_OFF;
    case MHI_ERDBOFF: return ERDB_OFF;
    case MHI_BHIOFF: return BHI_OFF;
    case MHI_BHIEOFF: return BHIE_OFF;
    case MHI_DEBUGOFF: return DEBUG_OFF;
    case MHI_MHICTRL: return s->mhi_state << 8;
    case MHI_MHISTATUS:
        return (s->mhi_state << 8) | (s->syserr ? 4 : 0) |
               (s->mhi_state == MHI_READY || s->mhi_state == MHI_M0
                ? 1 : 0);
    case MHI_CCABAP_LO: return s->ccabap;
    case MHI_CCABAP_HI: return s->ccabap >> 32;
    case MHI_ECABAP_LO: return s->ecabap;
    case MHI_ECABAP_HI: return s->ecabap >> 32;
    case MHI_CRCBAP_LO: return s->crcbap;
    case MHI_CRCBAP_HI: return s->crcbap >> 32;
    case MHI_CRDB_LO: return s->crdb_wp;
    case MHI_CRDB_HI: return s->crdb_wp >> 32;
    case MHI_CTRLBASE_LO: return s->ctrlbase;
    case MHI_CTRLBASE_HI: return s->ctrlbase >> 32;
    case MHI_CTRLLIMIT_LO: return s->ctrllimit;
    case MHI_CTRLLIMIT_HI: return s->ctrllimit >> 32;
    case MHI_DATABASE_LO: return s->database;
    case MHI_DATABASE_HI: return s->database >> 32;
    case MHI_DATALIMIT_LO: return s->datalimit;
    case MHI_DATALIMIT_HI: return s->datalimit >> 32;
    default:
        qemu_log_mask(LOG_UNIMP,
                      "sm8250-mhi: BAR read off=0x%" HWADDR_PRIx "\n", off);
        return 0;
    }
}

static void set64_lo(uint64_t *v, uint32_t val)
{
    *v = (*v & ~0xffffffffULL) | val;
}

static void set64_hi(uint64_t *v, uint32_t val)
{
    *v = (*v & 0xffffffffULL) | ((uint64_t)val << 32);
}

static void mhi_write32(Sm8250MhiState *s, hwaddr off, uint32_t val)
{
    trace_write(s, "bar write", off, val);
    if (!s->link_up) {
        qemu_log_mask(LOG_GUEST_ERROR,
                      "sm8250-mhi: BAR write off=0x%" HWADDR_PRIx
                      " with link down, dropped\n", off);
        return;
    }
    if (off >= CHDB_OFF && off < CHDB_OFF + SM8250_MHI_MAX_CHAN * 8) {
        uint32_t chan = (off - CHDB_OFF) / 8;

        if (off & 4) {
            set64_hi(&s->chan_db[chan], val);
        } else {
            set64_lo(&s->chan_db[chan], val);
        }
        process_chan(s, chan);
        return;
    }
    if (off >= ERDB_OFF && off < ERDB_OFF + SM8250_MHI_MAX_ER * 8) {
        uint32_t er = (off - ERDB_OFF) / 8;
        Ctxt c;

        if (off & 4) {
            set64_hi(&s->er_db[er], val);
        } else {
            set64_lo(&s->er_db[er], val);
        }
        /* Doorbell carries host ctxt_wp (recycled slots);
         * pending is wp -> device ctxt_rp distance. */
        if (ctxt_read(s, s->ecabap, er, &c) && c.rlen) {
            uint64_t wp = s->er_db[er], rp = c.rp;
            uint32_t n = 0;

            if (ring_ptr_valid(&c, wp) && ring_ptr_valid(&c, rp)) {
                n = rp >= wp ? (rp - wp) / TRE_SIZE
                             : (c.rlen - (wp - rp)) / TRE_SIZE;
            }
            s->er_pending[er] = n;
            update_irq(s);
        }
        return;
    }
    if (off >= BHI_OFF && off < BHI_OFF + 0xc8) {
        switch (off - BHI_OFF) {
        case BHI_IMGADDR_LO: s->bhi_imgaddr_lo = val; break;
        case BHI_IMGADDR_HI: s->bhi_imgaddr_hi = val; break;
        case BHI_IMGSIZE: s->bhi_imgsize = val; break;
        case BHI_INTVEC: s->bhi_intvec = val; break;
        case BHI_IMGTXDB: {
            uint32_t seq = val & 0x3fffffff;

            if (s->external_modem) {
                /* Descriptor only to the modem process; image
                 * bytes are never fetched or executed.  Ack
                 * comes back as a state report (bhi_ack). */
                g_autofree char *json = g_strdup_printf(
                    "{\"type\":\"bhi_image\",\"addr\":%" PRIu64
                    ",\"size\":%u,\"seq\":%u}",
                    ((uint64_t)s->bhi_imgaddr_hi << 32) |
                    s->bhi_imgaddr_lo, s->bhi_imgsize, seq);
                s->bhi_pending = true;
                s->bhi_pending_seq = seq;
                s->bhi_status = seq; /* pending, not SUCCESS */
                modem_control_send(s, json);
                break;
            }
            /* Acknowledge only: image is never fetched or run. */
            qemu_log_mask(LOG_UNIMP,
                          "sm8250-mhi: BHI image 0x%" PRIx64 "+0x%x "
                          "seq %u acknowledged, not executed; EE %u->%u\n",
                          ((uint64_t)s->bhi_imgaddr_hi << 32) |
                          s->bhi_imgaddr_lo, s->bhi_imgsize, seq, s->ee,
                          s->ee < SM8250_MHI_EE_AMSS ? s->ee + 1 : s->ee);
            s->bhi_status = (2u << 30) | seq; /* SUCCESS */
            if (s->ee < SM8250_MHI_EE_AMSS) {
                s->ee++;
            }
            raise_event_irq(s, 0, s->bhi_intvec);
            break;
        }
        default:
            qemu_log_mask(LOG_UNIMP,
                          "sm8250-mhi: BHI write off=0x%" HWADDR_PRIx "\n",
                          off - BHI_OFF);
            break;
        }
        return;
    }
    switch (off) {
    case MHI_MHICTRL:
        if (val & 2) { /* RESET */
            mhi_reset_state(s);
        } else {
            mhi_set_state(s, (val >> 8) & 0xff);
        }
        if (s->external_modem) {
            static const char *names[] = {
                "reset", "ready", "m0", "m1", "m2", "m3"
            };
            if (s->mhi_state < ARRAY_SIZE(names)) {
                g_autofree char *json = g_strdup_printf(
                    "{\"type\":\"mhi_state\",\"state\":\"%s\"}",
                    names[s->mhi_state]);
                modem_control_send(s, json);
            }
        }
        break;
    case MHI_CCABAP_LO: set64_lo(&s->ccabap, val); break;
    case MHI_CCABAP_HI: set64_hi(&s->ccabap, val); break;
    case MHI_ECABAP_LO: set64_lo(&s->ecabap, val); break;
    case MHI_ECABAP_HI: set64_hi(&s->ecabap, val); break;
    case MHI_CRCBAP_LO: set64_lo(&s->crcbap, val); break;
    case MHI_CRCBAP_HI: set64_hi(&s->crcbap, val); break;
    case MHI_CRDB_LO:
        set64_lo(&s->crdb_wp, val);
        process_cmd(s);
        break;
    case MHI_CRDB_HI:
        set64_hi(&s->crdb_wp, val);
        process_cmd(s);
        break;
    case MHI_CTRLBASE_LO: set64_lo(&s->ctrlbase, val); break;
    case MHI_CTRLBASE_HI: set64_hi(&s->ctrlbase, val); break;
    case MHI_CTRLLIMIT_LO: set64_lo(&s->ctrllimit, val); break;
    case MHI_CTRLLIMIT_HI: set64_hi(&s->ctrllimit, val); break;
    case MHI_DATABASE_LO: set64_lo(&s->database, val); break;
    case MHI_DATABASE_HI: set64_hi(&s->database, val); break;
    case MHI_DATALIMIT_LO: set64_lo(&s->datalimit, val); break;
    case MHI_DATALIMIT_HI: set64_hi(&s->datalimit, val); break;
    case MHI_SOC_RESET_REQ:
        if (val & 1) {
            qemu_log_mask(LOG_UNIMP,
                          "sm8250-mhi: SOC_RESET_REQ, MHI/EE reset "
                          "(esoc handshake seam)\n");
            mhi_reset_state(s);
        }
        break;
    default:
        qemu_log_mask(LOG_UNIMP,
                      "sm8250-mhi: BAR write off=0x%" HWADDR_PRIx
                      " val=0x%x\n", off, val);
        break;
    }
}

static uint64_t bar_read(void *opaque, hwaddr off, unsigned size)
{
    Sm8250MhiState *s = opaque;
    uint64_t val = mhi_read32(s, off & ~3ULL);

    trace_write(s, "bar read", off, val);

    if (size == 8) {
        val |= (uint64_t)mhi_read32(s, (off & ~3ULL) + 4) << 32;
    } else if (size < 4) {
        val = (val >> ((off & 3) * 8)) & ((1u << (size * 8)) - 1);
    }
    return val;
}

static void bar_write(void *opaque, hwaddr off, uint64_t val, unsigned size)
{
    Sm8250MhiState *s = opaque;

    if (size == 8) {
        /* Doorbell pairs: low first would process with stale hi;
         * write hi into shadow via the 4-byte path is also wrong,
         * so handle the common doorbell/CRDB case atomically. */
        if (off >= CHDB_OFF && off < CHDB_OFF + SM8250_MHI_MAX_CHAN * 8) {
            s->chan_db[(off - CHDB_OFF) / 8] = val;
            if (s->link_up) {
                process_chan(s, (off - CHDB_OFF) / 8);
            }
            return;
        }
        if (off == MHI_CRDB_LO) {
            s->crdb_wp = val;
            if (s->link_up) {
                process_cmd(s);
            }
            return;
        }
        mhi_write32(s, off, val);
        mhi_write32(s, off + 4, val >> 32);
    } else if (size == 4) {
        mhi_write32(s, off, val);
    } else {
        uint32_t cur = mhi_read32(s, off & ~3ULL);
        unsigned shift = (off & 3) * 8;
        uint32_t mask = ((1u << (size * 8)) - 1) << shift;

        mhi_write32(s, off & ~3ULL, (cur & ~mask) | (val << shift));
    }
}


/* ---- PCIe config space ---- */

static void ep_cfg_reset(Sm8250MhiState *s)
{
    memset(s->ep_cfg, 0, sizeof(s->ep_cfg));
    memset(s->ep_ext, 0, sizeof(s->ep_ext));
    s->ep_cfg[0x00 / 4] = (s->device_id << 16) | s->vendor_id;
    s->ep_cfg[0x04 / 4] = 1u << 20;          /* status: cap list */
    s->ep_cfg[0x08 / 4] = 0xff000000;        /* class ff0000 rev 0 */
    s->ep_cfg[0x10 / 4] = 0x4;               /* BAR0 64-bit mem */
    s->ep_cfg[0x2c / 4] = (s->subsys_id << 16) | s->subsys_vendor_id;
    s->ep_cfg[0x34 / 4] = 0x40;              /* cap pointer */
    s->ep_cfg[0x3c / 4] = 1u << 8;           /* interrupt pin INTA */
    /* MSI cap 0x40 -> PM 0x60 -> PCIe 0x70. */
    s->ep_cfg[0x40 / 4] = (0x008au << 16) | (0x60u << 8) | 0x05;
    /*
     * ctrl: 64-bit capable, MMC=5 (32 vectors).  Run155:
     * stock mhi_pci_probe alloc_irq_vectors min=max=18
     * returned -ENOSPC with MMC=4 (16), probe cleanup
     * before power_up; real endpoint must offer >=18.
     */
    s->ep_cfg[0x60 / 4] = (0x70u << 8) | 0x01; /* PM cap */
    s->ep_cfg[0x70 / 4] = (0x10u) | (0u << 8) | (1u << 16);
    s->ep_cfg[0x74 / 4] = 0;                 /* PCIe cap: endpoint */
    s->ep_cfg[0x7c / 4] = (1u << 4) | 1;     /* link cap x1 gen1 */
    s->ep_ext[0x00 / 4] = 0x0001 | (1u << 16); /* AER ext cap */
}

static void rp_cfg_reset(Sm8250MhiState *s)
{
    memset(s->rp_cfg, 0, sizeof(s->rp_cfg));
    /* Device id UNVERIFIED; class/header are the bridge facts. */
    s->rp_cfg[0x00 / 4] = (0x0100u << 16) | s->vendor_id;
    s->rp_cfg[0x04 / 4] = 1u << 20;
    s->rp_cfg[0x08 / 4] = 0x06040000;        /* PCI bridge */
    s->rp_cfg[0x0c / 4] = 1u << 16;          /* header type 1 */
    s->rp_cfg[0x18 / 4] = 0x00010100;        /* pri 0 sec 1 sub 1 */
    /*
     * PCIe cap at DBI+0x70 (DesignWare layout): stock
     * msm_pcie_confirm_linkup reads DBI+0x80 and requires
     * bit29, the Link Status DLLLA bit (cap+0x12, word
     * bit13).  Run145: ELBI XMLH_LINK_UP set, DBI+0x80
     * read 0, confirm returned 0, PERST reasserted per
     * WAKE# edge, config window never scanned.
     */
    s->rp_cfg[0x34 / 4] = 0x70;
    /* PCIe cap flags (cap+2): version 1, type 4 root port.
     * Run148: type sat in dev-cap dword, pci_find_pcie_root_port
     * returned NULL and mhi_arch_pcie_init faulted at +0x134
     * dereferencing root+880. */
    s->rp_cfg[0x70 / 4] = 0x10 | (1u << 16) | (4u << 20);
    s->rp_cfg[0x74 / 4] = 0;                 /* dev cap */
    s->rp_cfg[0x7c / 4] = (1u << 4) | 1;     /* link cap x1 gen1 */
}

static uint32_t cfg_read32(uint32_t *cfg, uint32_t *ext, hwaddr off)
{
    if (off >= 0x100) {
        return ext && off < 0x200 ? ext[(off - 0x100) / 4] : 0;
    }
    return cfg[off / 4];
}

static uint64_t config_read(void *opaque, hwaddr off, unsigned size)
{
    Sm8250MhiState *s = opaque;

    trace_first(s, 0, "config read", off, 0);
    uint32_t bus = off >> 20, dev = (off >> 15) & 31, fn = (off >> 12) & 7;
    hwaddr reg = off & 0xfff;
    uint64_t val;

    if (!s->link_up || dev || fn || bus > 1) {
        return ~0ULL >> (64 - size * 8); /* no device / link down */
    }
    /* bus_rel 0 (ATU convention) and 1 (ECAM) both reach the EP;
     * the root port itself is reached through DBI. */
    val = cfg_read32(s->ep_cfg, s->ep_ext, reg & ~3ULL);
    if (reg == 0x80) { /* link status dword (cap 0x70 + 0x10) */
        val = s->link_up ? (1u << 20) | (1u << 16) : 0;
    }
    if (size == 8) {
        val |= (uint64_t)cfg_read32(s->ep_cfg, s->ep_ext,
                                    (reg & ~3ULL) + 4) << 32;
    } else if (size < 4) {
        val = (val >> ((reg & 3) * 8)) & ((1u << (size * 8)) - 1);
    }
    return val;
}

static void ep_cfg_write32(Sm8250MhiState *s, hwaddr off, uint32_t val)
{
    switch (off) {
    case 0x04: /* command (low) writable, status W1C-ish stored */
        s->ep_cfg[1] = (s->ep_cfg[1] & ~0xffffu) | (val & 0xffff);
        break;
    case 0x10: /* BAR0 lo: size mask + 64-bit mem type */
        s->ep_cfg[0x10 / 4] = (val & ~(uint32_t)(SM8250_MHI_BAR_SIZE - 1)) | 4;
        break;
    case 0x14:
        s->ep_cfg[0x14 / 4] = val;
        break;
    case 0x40: /* MSI ctrl: enable + MME writable */
        s->ep_cfg[0x40 / 4] = (s->ep_cfg[0x40 / 4] & ~(0x71u << 16)) |
            ((val >> 16) & 0x71) << 16;
        break;
    case 0x44: case 0x48: case 0x4c: case 0x50: /* MSI addr/data/mask */
        s->ep_cfg[off / 4] = val;
        break;
    default:
        if (off >= 0x100 && off < 0x200) {
            s->ep_ext[(off - 0x100) / 4] = val;
        } else {
            qemu_log_mask(LOG_UNIMP,
                          "sm8250-mhi: EP cfg write off=0x%" HWADDR_PRIx
                          " val=0x%x dropped\n", off, val);
        }
        break;
    }
}

static void config_write(void *opaque, hwaddr off, uint64_t val,
                         unsigned size)
{
    Sm8250MhiState *s = opaque;
    uint32_t bus = off >> 20, dev = (off >> 15) & 31, fn = (off >> 12) & 7;
    hwaddr reg = off & 0xfff;

    trace_first(s, 1, "config write", off, val);
    trace_write(s, "cfg write", off, val);
    if (!s->link_up || dev || fn || bus > 1) {
        qemu_log_mask(LOG_GUEST_ERROR,
                      "sm8250-mhi: cfg write off=0x%" HWADDR_PRIx
                      " %s, dropped\n", off,
                      s->link_up ? "no such function" : "link down");
        return;
    }
    if (size == 8) {
        ep_cfg_write32(s, reg, val);
        ep_cfg_write32(s, reg + 4, val >> 32);
    } else if (size == 4) {
        ep_cfg_write32(s, reg, val);
    } else {
        uint32_t cur = cfg_read32(s->ep_cfg, s->ep_ext, reg & ~3ULL);
        unsigned shift = (reg & 3) * 8;
        uint32_t mask = ((1u << (size * 8)) - 1) << shift;

        ep_cfg_write32(s, reg & ~3ULL, (cur & ~mask) | (val << shift));
    }
}

static const MemoryRegionOps config_ops = {
    .read = config_read,
    .write = config_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 8 },
    .impl = { .min_access_size = 1, .max_access_size = 8 },
};

/* ---- MEM window: BAR0 decode ---- */

static bool bar0_decode(Sm8250MhiState *s, hwaddr off, hwaddr *bar_off)
{
    uint64_t bar = ((uint64_t)s->ep_cfg[0x14 / 4] << 32) |
                   (s->ep_cfg[0x10 / 4] & ~0xfffu);
    uint64_t addr = SM8250_PCIE2_MEM_BASE + off;

    if (!s->link_up || !(s->ep_cfg[0x04 / 4] & 2) /* MEM enable */ ||
        !bar || addr < bar || addr >= bar + SM8250_MHI_BAR_SIZE) {
        return false;
    }
    *bar_off = addr - bar;
    return true;
}

static uint64_t mem_read(void *opaque, hwaddr off, unsigned size)
{
    Sm8250MhiState *s = opaque;
    hwaddr bar_off;

    trace_first(s, 2, "mem read", off, 0);

    if (!bar0_decode(s, off, &bar_off)) {
        return ~0ULL >> (64 - size * 8);
    }
    return bar_read(s, bar_off, size);
}

static void mem_write(void *opaque, hwaddr off, uint64_t val, unsigned size)
{
    Sm8250MhiState *s = opaque;
    hwaddr bar_off;

    trace_first(s, 3, "mem write", off, val);

    if (!bar0_decode(s, off, &bar_off)) {
        qemu_log_mask(LOG_GUEST_ERROR,
                      "sm8250-mhi: MEM write off=0x%" HWADDR_PRIx
                      " no BAR0 decode, dropped\n", off);
        return;
    }
    bar_write(s, bar_off, val, size);
}

static const MemoryRegionOps mem_ops = {
    .read = mem_read,
    .write = mem_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 8 },
    .impl = { .min_access_size = 1, .max_access_size = 8 },
};

/* ---- PARF (+ DT "mhi" alias) and DBI/ELBI/ATU ---- */

static uint64_t parf_read(void *opaque, hwaddr off, unsigned size)
{
    Sm8250MhiState *s = opaque;
    uint32_t val;

    trace_first(s, 4, "parf read", off, 0);

    if (off >= SM8250_PCIE2_MHI_REG_OFF) {
        return bar_read(s, off - SM8250_PCIE2_MHI_REG_OFF, size);
    }
    if (off == PARF_LTSSM) {
        val = (s->ltssm_en ? PARF_LTSSM_EN : 0) |
              (s->link_up ? LTSSM_L0 : 0);
    } else {
        val = s->parf[(off & ~3ULL) / 4];
    }
    if (size == 8) {
        return val | ((uint64_t)parf_read(s, off + 4, 4) << 32);
    }
    if (size < 4) {
        val = (val >> ((off & 3) * 8)) & ((1u << (size * 8)) - 1);
    }
    return val;
}

static void parf_write(void *opaque, hwaddr off, uint64_t val, unsigned size)
{
    Sm8250MhiState *s = opaque;

    trace_first(s, 5, "parf write", off, val);
    if (off == PARF_LTSSM) {
        error_report("sm8250-mhi: PARF_LTSSM write 0x%" PRIx64, val);
    }

    if (off >= SM8250_PCIE2_MHI_REG_OFF) {
        bar_write(s, off - SM8250_PCIE2_MHI_REG_OFF, val, size);
        return;
    }
    if (size == 8) {
        parf_write(s, off, val, 4);
        parf_write(s, off + 4, val >> 32, 4);
        return;
    }
    if (size < 4) {
        uint32_t cur = parf_read(s, off & ~3ULL, 4);
        unsigned shift = (off & 3) * 8;
        uint32_t mask = ((1u << (size * 8)) - 1) << shift;

        val = (cur & ~mask) | (val << shift);
        off &= ~3ULL;
    }
    s->parf[off / 4] = val;
    if (off == PARF_LTSSM) {
        s->ltssm_en = val & PARF_LTSSM_EN;
        link_update(s);
        if (s->external_modem) {
            modem_control_sync(s);
        }
    } else if (off == PARF_INT_CLEAR) {
        s->parf[PARF_INT_STATUS / 4] &= ~val;
    }
}

static const MemoryRegionOps parf_ops = {
    .read = parf_read,
    .write = parf_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 8 },
    .impl = { .min_access_size = 1, .max_access_size = 8 },
};

static uint64_t dbi_read(void *opaque, hwaddr off, unsigned size)
{
    Sm8250MhiState *s = opaque;
    uint32_t val;

    trace_first(s, 6, "dbi read", off, 0);

    if ((off & ~3ULL) == 0x80) {
        /* Link control (low) + status (high): DLLLA bit29,
         * negotiated width x1 bits[25:20], speed gen1
         * bits[19:16], only while link is up. */
        val = s->rp_cfg[0x80 / 4] & 0xffff;
        if (s->link_up) {
            val |= (1u << 29) | (1u << 20) | (1u << 16);
        }
    } else if (off < 0x100) {
        val = s->rp_cfg[(off & ~3ULL) / 4]; /* root port via DBI */
    } else if (off == DBI_DEBUG0) {
        val = s->link_up ? LTSSM_L0 : 0;
    } else if (off == ELBI_OFF + ELBI_SYS_STTS) {
        /* PCIE20_ELBI_SYS_STTS: XMLH_LINK_UP BIT(10),
         * LTSSM state bits[17:12], L0 = 0x11 (pci-msm
         * msm_pcie_link_train poll). */
        val = s->link_up ? (1u << 10) | (LTSSM_L0 << 12) : 0;
    } else {
        val = s->dbi[(off & ~3ULL) / 4];
        if (off >= ATU_OFF) {
            qemu_log_mask(LOG_UNIMP,
                          "sm8250-mhi: ATU read off=0x%" HWADDR_PRIx
                          " (stored, not modelled)\n", off - ATU_OFF);
        }
    }
    if (size == 8) {
        return val | ((uint64_t)dbi_read(s, off + 4, 4) << 32);
    }
    if (size < 4) {
        val = (val >> ((off & 3) * 8)) & ((1u << (size * 8)) - 1);
    }
    return val;
}

static void dbi_write(void *opaque, hwaddr off, uint64_t val, unsigned size)
{
    Sm8250MhiState *s = opaque;

    trace_first(s, 7, "dbi write", off, val);

    if (size == 8) {
        dbi_write(s, off, val, 4);
        dbi_write(s, off + 4, val >> 32, 4);
        return;
    }
    if (size < 4) {
        uint32_t cur = dbi_read(s, off & ~3ULL, 4);
        unsigned shift = (off & 3) * 8;
        uint32_t mask = ((1u << (size * 8)) - 1) << shift;

        val = (cur & ~mask) | (val << shift);
        off &= ~3ULL;
    }
    if (off < 0x100) {
        if (off == 0x04) {
            s->rp_cfg[1] = (s->rp_cfg[1] & ~0xffffu) | (val & 0xffff);
        } else if (off == 0x18) { /* bus numbers */
            s->rp_cfg[0x18 / 4] = val;
        } else {
            s->dbi[off / 4] = val; /* shadow, RP ids stay RO */
        }
    } else {
        s->dbi[off / 4] = val;
        if (off >= ATU_OFF) {
            qemu_log_mask(LOG_UNIMP,
                          "sm8250-mhi: ATU write off=0x%" HWADDR_PRIx
                          " val=0x%" PRIx64 " (stored, not modelled)\n",
                          off - ATU_OFF, val);
        }
    }
}

static const MemoryRegionOps dbi_ops = {
    .read = dbi_read,
    .write = dbi_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 8 },
    .impl = { .min_access_size = 1, .max_access_size = 8 },
};

/* ---- device ---- */

static void perst_gpio(void *opaque, int n, int level)
{
    Sm8250MhiState *s = opaque;

    if (s->perst_asserted == !level) {
        return; /* TLMM re-drives every pin on any write */
    }
    s->perst_asserted = !level; /* PERST# active low */
    link_update(s);
    if (s->external_modem) {
        modem_control_sync(s);
    }
}

static void power_gpio(void *opaque, int n, int level)
{
    Sm8250MhiState *s = opaque;

    if (s->esoc_handshake) {
        return; /* ap2mdm-status governs, see esoc_eval() */
    }
    esoc_set_power(s, level);
}

static void ap2mdm_status_gpio(void *opaque, int n, int level)
{
    Sm8250MhiState *s = opaque;

    if (s->ap2mdm_status == !!level) {
        return; /* TLMM re-drives every pin on any write */
    }
    s->ap2mdm_status = level;
    esoc_eval(s);
}

static void ap2mdm_errfatal_gpio(void *opaque, int n, int level)
{
    Sm8250MhiState *s = opaque;

    if (s->ap2mdm_errfatal == !!level) {
        return;
    }
    s->ap2mdm_errfatal = level;
    esoc_eval(s);
}

static void sm8250_mhi_realize(DeviceState *dev, Error **errp)
{
    Sm8250MhiState *s = SM8250_MHI(dev);
    SysBusDevice *sbd = SYS_BUS_DEVICE(dev);

    if (s->exec_env > 7 || !s->max_chan ||
        s->max_chan > SM8250_MHI_MAX_CHAN ||
        !s->num_er || s->num_er > SM8250_MHI_MAX_ER) {
        error_setg(errp, "sm8250-mhi: max-channels/num-event-rings "
                   "out of range");
        return;
    }
    memory_region_init_io(&s->parf_io, OBJECT(dev), &parf_ops, s,
                          "sm8250-pcie2-parf", SM8250_PCIE2_PARF_SIZE);
    sysbus_init_mmio(sbd, &s->parf_io);
    memory_region_init_io(&s->dbi_io, OBJECT(dev), &dbi_ops, s,
                          "sm8250-pcie2-dbi", SM8250_PCIE2_DBI_SIZE);
    sysbus_init_mmio(sbd, &s->dbi_io);
    memory_region_init_io(&s->config_io, OBJECT(dev), &config_ops, s,
                          "sm8250-pcie2-config", SM8250_PCIE2_CONFIG_SIZE);
    sysbus_init_mmio(sbd, &s->config_io);
    memory_region_init_io(&s->mem_io, OBJECT(dev), &mem_ops, s,
                          "sm8250-pcie2-mem", SM8250_PCIE2_MEM_SIZE);
    sysbus_init_mmio(sbd, &s->mem_io);
    sysbus_init_irq(sbd, &s->irq);
    qdev_init_gpio_in_named(dev, perst_gpio, "perst-n", 1);
    qdev_init_gpio_in_named(dev, power_gpio, "esoc-power", 1);
    qdev_init_gpio_in_named(dev, ap2mdm_status_gpio,
                            "ap2mdm-status", 1);
    qdev_init_gpio_in_named(dev, ap2mdm_errfatal_gpio,
                            "ap2mdm-errfatal", 1);
    qdev_init_gpio_out_named(dev, &s->link_irq, "link-up", 1);
    qdev_init_gpio_out_named(dev, &s->mdm2ap_status_irq,
                             "mdm2ap-status", 1);
    qdev_init_gpio_out_named(dev, &s->mdm2ap_errfatal_irq,
                             "mdm2ap-errfatal", 1);
    qdev_init_gpio_out_named(dev, &s->mdm2ap_wake_irq,
                             "mdm2ap-wake", 1);
    qdev_init_gpio_out_named(dev, s->mbi_irq, "mbi-spi", 32);
    s->esoc_timer = timer_new_ms(QEMU_CLOCK_VIRTUAL,
                                 esoc_timer_cb, s);
    s->modem_wake_n = true;
    s->modem_tick_timer = timer_new_ms(QEMU_CLOCK_VIRTUAL,
                                       modem_tick_cb, s);
    if (s->external_modem) {
        timer_mod(s->modem_tick_timer,
                  qemu_clock_get_ms(QEMU_CLOCK_VIRTUAL) + 10);
    }
    /* Handlers even with no backend yet: late connects. */
    qemu_chr_fe_set_handlers(&s->modem_chr, modem_chr_can_read,
                             modem_chr_read, modem_chr_event,
                             NULL, s, NULL, true);
}

static void sm8250_mhi_reset_hold(Object *obj, ResetType type)
{
    Sm8250MhiState *s = SM8250_MHI(obj);

    memset(s->parf, 0, sizeof(s->parf));
    memset(s->dbi, 0, sizeof(s->dbi));
    ep_cfg_reset(s);
    rp_cfg_reset(s);
    s->ccabap = s->ecabap = s->crcbap = 0;
    s->ctrlbase = s->ctrllimit = s->database = s->datalimit = 0;
    s->crdb_wp = 0;
    s->bhi_imgaddr_lo = s->bhi_imgaddr_hi = s->bhi_imgsize = 0;
    s->bhi_intvec = 0;
    memset(s->chan_db, 0, sizeof(s->chan_db));
    memset(s->er_db, 0, sizeof(s->er_db));
    s->ltssm_en = s->auto_link;
    timer_del(s->esoc_timer);
    s->ap2mdm_status = false;
    s->ap2mdm_errfatal = false;
    if (s->esoc_handshake) {
        /* Modem off, PERST# held, until the guest drives
         * TLMM 56/85; matches TLMM reset pin levels either
         * reset order. */
        s->perst_asserted = true;
        s->esoc_power = false;
    } else {
        s->perst_asserted = false;
        s->esoc_power = true;
    }
    if (s->external_modem) {
        s->modem_link_ready = false;
        s->modem_status = false;
        s->modem_errfatal = false;
        s->modem_wake_n = true;
        s->bhi_pending = false;
        s->ee = SM8250_MHI_EE_PBL;
        if (s->esoc_handshake) {
            s->perst_asserted = true;
            s->esoc_power = false;
        }
    }
    s->link_up = false;
    link_update(s); /* sets link_up + MHI READY/RESET */
    if (!s->link_up) {
        mhi_reset_state(s);
    }
    qemu_set_irq(s->link_irq, s->link_up);
    esoc_drive_outputs(s);
}

static int sm8250_mhi_post_load(void *opaque, int version_id)
{
    Sm8250MhiState *s = opaque;
    int i;

    /* Pending payload queues are not migrated; drop them. */
    for (i = 0; i < SM8250_MHI_MAX_CHAN; i++) {
        pending_clear(s, i);
    }
    /*
     * Snapshot ep_cfg predates the MMC=5 cap (run156 still
     * presented MMC=4, alloc 18 -ENOSPC).  Cap identity is
     * silicon, not guest state: refresh MMC/64-bit bits,
     * preserve enable/MME and BAR/command programming.
     */
    s->ep_cfg[0x40 / 4] = (s->ep_cfg[0x40 / 4] & (0x71u << 16)) |
        (0x008au << 16) | (0x60u << 8) | 0x05;
    s->link_up = link_up(s);
    qemu_set_irq(s->link_irq, s->link_up);
    esoc_drive_outputs(s);
    esoc_eval(s); /* re-arm / re-sync external modem state */
    update_irq(s);
    error_report("sm8250-mhi: post_load link=%d ltssm=%d "
                 "perst=%d esoc=%d mhi_state=%u ee=%u",
                 s->link_up, s->ltssm_en, s->perst_asserted,
                 s->esoc_power, s->mhi_state, s->ee);
    return 0;
}

/* Subsection so pre-esoc snapshots (no handshake quirk)
 * still load; esoc snapshots pin the quirk set anyway. */
static bool vmstate_esoc_needed(void *opaque)
{
    return SM8250_MHI(opaque)->esoc_handshake;
}

static const VMStateDescription vmstate_sm8250_mhi_esoc = {
    .name = "sm8250-pcie2-sdx55-mhi/esoc",
    .version_id = 1,
    .minimum_version_id = 1,
    .needed = vmstate_esoc_needed,
    .fields = (const VMStateField[]) {
        VMSTATE_BOOL(ap2mdm_status, Sm8250MhiState),
        VMSTATE_BOOL(ap2mdm_errfatal, Sm8250MhiState),
        VMSTATE_END_OF_LIST()
    },
};

static const VMStateDescription vmstate_sm8250_mhi = {
    .name = "sm8250-pcie2-sdx55-mhi",
    .version_id = 1,
    .minimum_version_id = 1,
    .post_load = sm8250_mhi_post_load,
    .subsections = (const VMStateDescription * const []) {
        &vmstate_sm8250_mhi_esoc,
        NULL
    },
    .fields = (const VMStateField[]) {
        VMSTATE_BOOL(ltssm_en, Sm8250MhiState),
        VMSTATE_BOOL(perst_asserted, Sm8250MhiState),
        VMSTATE_BOOL(esoc_power, Sm8250MhiState),
        VMSTATE_UINT32_ARRAY(parf, Sm8250MhiState, 0x3000 / 4),
        VMSTATE_UINT32_ARRAY(dbi, Sm8250MhiState, 0x2000 / 4),
        VMSTATE_UINT32_ARRAY(ep_cfg, Sm8250MhiState, 0x100 / 4),
        VMSTATE_UINT32_ARRAY(ep_ext, Sm8250MhiState, 0x100 / 4),
        VMSTATE_UINT32_ARRAY(rp_cfg, Sm8250MhiState, 0x100 / 4),
        VMSTATE_UINT32(mhi_state, Sm8250MhiState),
        VMSTATE_UINT32(ee, Sm8250MhiState),
        VMSTATE_BOOL(syserr, Sm8250MhiState),
        VMSTATE_UINT64(ccabap, Sm8250MhiState),
        VMSTATE_UINT64(ecabap, Sm8250MhiState),
        VMSTATE_UINT64(crcbap, Sm8250MhiState),
        VMSTATE_UINT64(ctrlbase, Sm8250MhiState),
        VMSTATE_UINT64(ctrllimit, Sm8250MhiState),
        VMSTATE_UINT64(database, Sm8250MhiState),
        VMSTATE_UINT64(datalimit, Sm8250MhiState),
        VMSTATE_UINT64(crdb_wp, Sm8250MhiState),
        VMSTATE_UINT32(bhi_imgaddr_lo, Sm8250MhiState),
        VMSTATE_UINT32(bhi_imgaddr_hi, Sm8250MhiState),
        VMSTATE_UINT32(bhi_imgsize, Sm8250MhiState),
        VMSTATE_UINT32(bhi_status, Sm8250MhiState),
        VMSTATE_UINT32(bhi_intvec, Sm8250MhiState),
        VMSTATE_UINT8_ARRAY(chan_state, Sm8250MhiState,
                            SM8250_MHI_MAX_CHAN),
        VMSTATE_UINT64_ARRAY(chan_db, Sm8250MhiState, SM8250_MHI_MAX_CHAN),
        VMSTATE_UINT64_ARRAY(er_db, Sm8250MhiState, SM8250_MHI_MAX_ER),
        VMSTATE_UINT32_ARRAY(er_pending, Sm8250MhiState, SM8250_MHI_MAX_ER),
        VMSTATE_END_OF_LIST()
    },
};

static const Property sm8250_mhi_properties[] = {
    DEFINE_PROP_BOOL("esoc-handshake", Sm8250MhiState,
                     esoc_handshake, false),
    DEFINE_PROP_BOOL("external-modem", Sm8250MhiState,
                     external_modem, false),
    DEFINE_PROP_BOOL("smmu-translate", Sm8250MhiState,
                     smmu_translate, false),
    DEFINE_PROP_BOOL("auto-link", Sm8250MhiState, auto_link, false),
    DEFINE_PROP_BOOL("loopback", Sm8250MhiState, loopback, true),
    DEFINE_PROP_UINT32("exec-env", Sm8250MhiState, exec_env,
                       SM8250_MHI_EE_AMSS),
    DEFINE_PROP_UINT32("max-channels", Sm8250MhiState, max_chan,
                       SM8250_MHI_MAX_CHAN),
    DEFINE_PROP_UINT32("num-event-rings", Sm8250MhiState, num_er,
                       SM8250_MHI_MAX_ER),
    DEFINE_PROP_UINT32("vendor-id", Sm8250MhiState, vendor_id, 0x17cb),
    DEFINE_PROP_UINT32("device-id", Sm8250MhiState, device_id, 0x0306),
    DEFINE_PROP_UINT32("subsystem-vendor-id", Sm8250MhiState,
                       subsys_vendor_id, 0x17cb),
    DEFINE_PROP_UINT32("subsystem-id", Sm8250MhiState, subsys_id, 0x010c),
    DEFINE_PROP_CHR("modem-chardev", Sm8250MhiState, modem_chr),
};

static void sm8250_mhi_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    ResettableClass *rc = RESETTABLE_CLASS(klass);

    dc->realize = sm8250_mhi_realize;
    dc->vmsd = &vmstate_sm8250_mhi;
    device_class_set_props(dc, sm8250_mhi_properties);
    rc->phases.hold = sm8250_mhi_reset_hold;
    set_bit(DEVICE_CATEGORY_MISC, dc->categories);
}

static const TypeInfo sm8250_mhi_info = {
    .name = TYPE_SM8250_MHI,
    .parent = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(Sm8250MhiState),
    .class_init = sm8250_mhi_class_init,
};

static void sm8250_mhi_register_types(void)
{
    type_register_static(&sm8250_mhi_info);
}

type_init(sm8250_mhi_register_types)
