/*
 * Samsung Galaxy S20 FE 5G (r8q, SM8250/kona) peripheral models.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * See include/hw/arm/r8q-peripherals.h for the address/IRQ/register
 * map and for which parts are functional vs. truthful stubs.  In
 * short:
 *   functional:  splash framebuffer scanout (S6E3FC3 1080x2400),
 *                FTS5CU56A touch via QEMU input, CS35L41/WCD938x PCM
 *                ring -> QEMU audio backend, synthetic camera frames
 *                (imx616/s5k3l6/imx555/hi847 labels) into guest RAM.
 *   stub+log:    MDSS/DSI regs, QCA6390 Wi-Fi/BT (PCIe0), SDX55 modem
 *                (PCIe1/MHI), KGSL GPU, CAMCC/VIDEOCC, MAX77705
 *                charger/fuel-gauge, GW9558 fingerprint, SN100U NFC,
 *                SLPI sensors.
 * Touch/audio/camera/charger/fingerprint/NFC/sensor register maps are
 * invented bring-up harness maps, NOT hardware maps (real parts sit
 * behind I2C/SPI/SoundWire/CSI-2); each device logs that fact.
 */

#include "qemu/osdep.h"
#include "qapi/error.h"
#include "qemu/log.h"
#include "qemu/module.h"
#include "qemu/timer.h"
#include "qemu/audio.h"
#include "hw/core/sysbus.h"
#include "hw/core/qdev-properties.h"
#include "hw/core/irq.h"
#include "hw/arm/r8q-panel.h"
#include "hw/arm/r8q-peripherals.h"
#include "hw/quirks.h"
#include "qemu/bswap.h"
#include "qemu/error-report.h"
#include "system/address-spaces.h"
#include "system/dma.h"
#include "ui/console.h"
#include "ui/input.h"
#include "ui/surface.h"

/* ------------------------------------------------------------------ */
/* Generic logging stub                                               */
/* ------------------------------------------------------------------ */

enum R8QStubKind {
    R8Q_STUB_GENERIC = 0,
    R8Q_STUB_QCA6390,
    R8Q_STUB_SDX55,
    R8Q_STUB_KGSL,
    R8Q_STUB_CAMCC,
    R8Q_STUB_VIDEOCC,
    R8Q_STUB_MAX77705,
    R8Q_STUB_FINGERPRINT,
    R8Q_STUB_NFC,
    R8Q_STUB_SLPI,
};

#define TYPE_R8Q_STUB "r8q-stub"
OBJECT_DECLARE_SIMPLE_TYPE(R8QStubState, R8Q_STUB)

#define R8Q_STUB_REGFILE_WORDS 1024 /* first 4 KiB stored/read back */

struct R8QStubState {
    SysBusDevice parent_obj;
    MemoryRegion iomem;
    MemoryRegion iomem2;
    char *name;          /* property: device name for logging */
    uint64_t size;       /* property */
    uint64_t size2;      /* property: optional second window */
    uint32_t kind;       /* property: enum R8QStubKind */
    uint32_t regs[R8Q_STUB_REGFILE_WORDS];
};

static uint64_t r8q_stub_read(void *opaque, hwaddr offset, unsigned size)
{
    R8QStubState *s = opaque;
    uint64_t val = 0;

    qemu_log_mask(LOG_UNIMP,
                  "r8q-stub %s: read  off=0x%" HWADDR_PRIx " size=%u\n",
                  s->name ? s->name : "?", offset, size);
    if (offset < sizeof(s->regs) && size <= 4) {
        val = s->regs[offset / 4];
        if (size < 4) {
            val = (val >> ((offset & 3) * 8)) & ((1u << (size * 8)) - 1);
        }
    }
    return val;
}

static void r8q_stub_write(void *opaque, hwaddr offset, uint64_t val,
                           unsigned size)
{
    R8QStubState *s = opaque;

    qemu_log_mask(LOG_UNIMP,
                  "r8q-stub %s: write off=0x%" HWADDR_PRIx
                  " size=%u val=0x%" PRIx64 "\n",
                  s->name ? s->name : "?", offset, size, val);
    if (offset < sizeof(s->regs)) {
        if (size == 4 && !(offset & 3)) {
            s->regs[offset / 4] = val;
        } else if (size < 4) {
            uint32_t *w = &s->regs[offset / 4];
            unsigned shift = (offset & 3) * 8;
            uint32_t mask = ((1u << (size * 8)) - 1) << shift;
            *w = (*w & ~mask) | ((uint32_t)val << shift);
        }
        /* 8-byte writes to the regfile are logged and dropped. */
    }
}

static const MemoryRegionOps r8q_stub_ops = {
    .read = r8q_stub_read,
    .write = r8q_stub_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 8 },
    .impl = { .min_access_size = 1, .max_access_size = 4 },
};

static void r8q_stub_realize(DeviceState *dev, Error **errp)
{
    R8QStubState *s = R8Q_STUB(dev);
    SysBusDevice *sbd = SYS_BUS_DEVICE(dev);

    if (!s->size) {
        error_setg(errp, "r8q-stub %s: size property not set",
                   s->name ? s->name : "?");
        return;
    }
    /* Plausible power-on values; everything else reads back stored/0. */
    s->regs[0x00 / 4] = 0x53385152; /* 'R8QS' LE */
    s->regs[0x04 / 4] = s->kind;
    switch (s->kind) {
    case R8Q_STUB_MAX77705:
        s->regs[0x08 / 4] = 87;    /* battery % */
        s->regs[0x0c / 4] = 4120;  /* battery mV */
        s->regs[0x10 / 4] = 0x2;   /* present, not charging */
        break;
    case R8Q_STUB_SLPI:
        s->regs[0x08 / 4] = 0;     /* accel x mg */
        s->regs[0x0c / 4] = 0;     /* accel y mg */
        s->regs[0x10 / 4] = 1000;  /* accel z mg (face up) */
        /* gyro xyz mdps at 0x14..0x1c: 0 */
        s->regs[0x20 / 4] = 120;   /* light lux */
        s->regs[0x24 / 4] = 0;     /* proximity: far */
        break;
    default:
        break;
    }
    memory_region_init_io(&s->iomem, OBJECT(dev), &r8q_stub_ops, s,
                          s->name ? s->name : "r8q-stub", s->size);
    sysbus_init_mmio(sbd, &s->iomem);
    if (s->size2) {
        memory_region_init_io(&s->iomem2, OBJECT(dev), &r8q_stub_ops, s,
                              s->name ? s->name : "r8q-stub-win", s->size2);
        sysbus_init_mmio(sbd, &s->iomem2);
    }
}

static const Property r8q_stub_properties[] = {
    DEFINE_PROP_STRING("name", R8QStubState, name),
    DEFINE_PROP_UINT64("size", R8QStubState, size, 0),
    DEFINE_PROP_UINT64("size2", R8QStubState, size2, 0),
    DEFINE_PROP_UINT32("kind", R8QStubState, kind, R8Q_STUB_GENERIC),
};

static void r8q_stub_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);

    dc->realize = r8q_stub_realize;
    dc->desc = "r8q truthful logging stub (name/size/kind properties)";
    device_class_set_props(dc, r8q_stub_properties);
}

static const TypeInfo r8q_stub_info = {
    .name = TYPE_R8Q_STUB,
    .parent = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(R8QStubState),
    .class_init = r8q_stub_class_init,
};

/* ------------------------------------------------------------------ */
/* Display: splash framebuffer scanout + MDSS/DSI logging stub        */
/* ------------------------------------------------------------------ */

#define TYPE_R8Q_DISPLAY "r8q-display"
OBJECT_DECLARE_SIMPLE_TYPE(R8QDisplayState, R8Q_DISPLAY)

struct R8QDisplayState {
    SysBusDevice parent_obj;
    MemoryRegion fb_ram;
    MemoryRegion mdss;
    MemoryRegion dsi_io;
    QemuConsole *con;
    qemu_irq irq;
    uint32_t fb_format;      /* harness reg, see header */
    uint32_t presented_format;
    bool surface_valid;
    uint32_t vsync_count;
    uint32_t irq_status;
    uint32_t irq_enable;
    uint32_t mdss_regs[0x100]; /* stored values for low MDSS offsets */
    /* DSI panel-ID surface (dsi-panel-id-* quirks only;
     * panel_id 0 = stub behaviour unchanged). */
    uint32_t panel_id;
    uint32_t dsi_regs[R8Q_DSI_REGION_SIZE / 4];
    uint32_t dsi_rdbk[4];
    uint32_t dsi_rdbk_cnt;
    uint32_t dsi_ack_err;
    uint32_t dsi_int_status;
    uint32_t dsi_int_enable;
    uint32_t dsi_max_return;
    unsigned dsi_trace_n;
    /* Bounded reg trace (panel-id quirks only): first
     * read/write per region offset, plus a capped count
     * of completion/RDBK reads.  Stage 221: run260 XBL
     * read_ddi_id DMA shape differs from the kernel
     * embedded-packet model (01/DA, 01/DB, 01/DC pairs,
     * lcd_id=0xffffff, mipi error), so the trace must
     * name ctrl, raw buffer and the regs XBL polls. */
    uint8_t dsi_trace_seen_r[R8Q_DSI_REGION_SIZE / 4];
    uint8_t dsi_trace_seen_w[R8Q_DSI_REGION_SIZE / 4];
    uint32_t dsi_trace_last_r[R8Q_DSI_REGION_SIZE / 4];
    uint32_t dsi_trace_last_w[R8Q_DSI_REGION_SIZE / 4];
    hwaddr dsi_trace_prev_off;
    bool dsi_trace_prev_write;
    bool dsi_trace_prev_valid;
    unsigned dsi_reg_trace_n;
    unsigned mdss_trace_n;
    uint8_t mdss_seen_r[R8Q_MDSS_SIZE / 32];
};

static pixman_format_code_t r8q_display_pixman_format(uint32_t fmt)
{
    switch (fmt) {
    case 1:
        return PIXMAN_a8r8g8b8; /* BGRA bytes in memory */
    case 2:
        return PIXMAN_x8r8g8b8; /* XRGB8888 LE word */
    case 0:
    default:
        return PIXMAN_a8b8g8r8; /* RGBA bytes in memory (Android) */
    }
}

static bool r8q_display_gfx_update(void *opaque)
{
    R8QDisplayState *s = opaque;
    DirtyBitmapSnapshot *snap;
    int y, ys = -1;

    if (!s->con) {
        return true;
    }
    if (!s->surface_valid || s->presented_format != s->fb_format) {
        DisplaySurface *ds = qemu_create_displaysurface_from(
            R8Q_PANEL_WIDTH, R8Q_PANEL_HEIGHT,
            r8q_display_pixman_format(s->fb_format), R8Q_PANEL_STRIDE,
            memory_region_get_ram_ptr(&s->fb_ram));
        qemu_console_set_surface(s->con, ds);
        s->presented_format = s->fb_format;
        s->surface_valid = true;
        qemu_console_update_full(s->con);
    } else {
        snap = memory_region_snapshot_and_clear_dirty(
            &s->fb_ram, 0,
            (hwaddr)R8Q_PANEL_STRIDE * R8Q_PANEL_HEIGHT, DIRTY_MEMORY_VGA);
        for (y = 0; y < R8Q_PANEL_HEIGHT; y++) {
            bool dirty = memory_region_snapshot_get_dirty(
                &s->fb_ram, snap, (hwaddr)R8Q_PANEL_STRIDE * y,
                R8Q_PANEL_STRIDE);
            if (dirty && ys < 0) {
                ys = y;
            }
            if (!dirty && ys >= 0) {
                qemu_console_update(s->con, 0, ys, R8Q_PANEL_WIDTH, y - ys);
                ys = -1;
            }
        }
        if (ys >= 0) {
            qemu_console_update(s->con, 0, ys, R8Q_PANEL_WIDTH,
                                R8Q_PANEL_HEIGHT - ys);
        }
        g_free(snap);
    }
    s->vsync_count++;
    if (s->irq_enable & 1) {
        s->irq_status |= 1;
        qemu_irq_raise(s->irq);
    }
    return true;
}

static void r8q_display_invalidate(void *opaque)
{
    R8QDisplayState *s = opaque;

    s->surface_valid = false;
}

static const GraphicHwOps r8q_display_gfx_ops = {
    .invalidate = r8q_display_invalidate,
    .gfx_update = r8q_display_gfx_update,
};

/*
 * DSI0 controller + panel-ID read surface (touch slice):
 * only under dsi-panel-id-{stm,zinitix}.  Evidence:
 *  - kona-sde.dtsi mdss_dsi0 reg 0xae94000/0x400 (inside
 *    the MDSS window at +0x94000), dsi1 0xae96000.
 *  - Register offsets + DMA/RDBK semantics:
 *    techpack/display/msm/dsi/dsi_ctrl_reg.h,
 *    dsi_ctrl_hw_cmn.c (kickoff embedded/non-embedded,
 *    clear_rdbk, get_cmd_read_data packing),
 *    dsi_ctrl.c (embedded packet header+payload padded
 *    to 4, short/long read response parse).
 *  - Panel manufacture ID: AMS646YD01 dtsi
 *    manufacture_id{0,1,2}_rx_cmds = DCS read DA/DB/DC,
 *    1 byte each; ss_dsi_panel_common.c assembles
 *    (b0<<16)|(b1<<8)|b2 and __setup("lcd_id=0x") parses
 *    the ABL cmdline.  ABL is therefore the reader that
 *    must see DA/DB/DC replies here; with the stub
 *    reading 0 it wrote lcd_id=0x000000 (run255) and
 *    both touch drivers failed their panel gate.
 *  - Fitted variant unknown (dual-source): the quirk
 *    selects which accepted lcdtype the simulated panel
 *    presents -- STM 0x805080 (driver also accepts
 *    0x805081) or Zinitix 0x800000 ((lcdtype>>8) 0x8000;
 *    0x8040xx is ZT7650M, low byte unverified either
 *    way).  Pair with the matching tsp-se5-* quirk.
 * Stage 221 live trace (run260/261): the reader is XBL
 * DisplayDxe read_ddi_id, not ABL.  Embedded packets
 * are header [data0, data1, type, flags] (dsi_ctrl.c
 * copy_and_pad: type at buf[2], last BIT(7), payload
 * BIT(6), BTA BIT(5) in buf[3]): set-max-return
 * 01 00 37 80, DCS read da 01 06 a0 (DB/DC likewise),
 * display-on long write 02 00 29 c0 + payload, DMA
 * ctrl 0x14000000 (embedded|LPM), one packet per DMA.
 * XBL then polls INT_CTRL for BTA_DONE (status BIT(20)
 * in dsi_ctrl_hw_cmn get_interrupt_status; DMA_DONE
 * BIT(0), enables are the odd bits).  The first model
 * parsed [type, data0, ...] and put BTA at BIT(5), so
 * no reply latched, XBL timed out polling INT_CTRL=1,
 * dump_dsi ERROR x3, lcd_id=0xffffff.  Bounded
 * error_report trace (DMA ctrl/buffer/packet, first-
 * touch regs, completion/RDBK value changes) stays.
 * Other DCS reads reply simulated-panel state (RDDPM
 * display-on) or zero; writes ACK.  DSI state is
 * transient and not migrated (panel id re-derives
 * from the quirk at realize).
 */
#define R8Q_DSI0_OFF   0x0ULL     /* region base 0xae94000 */
#define R8Q_DSI1_OFF   0x2000ULL  /* 0xae96000 */
#define R8Q_DSI_SIZE   0x400ULL
#define DSI_STATUS_REG        0x008
#define DSI_CMD_DMA_CTRL      0x03c
#define DSI_DMA_CMD_OFFSET    0x048
#define DSI_DMA_CMD_LENGTH    0x04c
#define DSI_ACK_ERR_STATUS    0x068
#define DSI_RDBK_DATA0        0x06c
#define DSI_RDBK_DATATYPE0    0x07c
#define DSI_CMD_DMA_TRIGGER   0x090
#define DSI_CMD_BTA_TRIGGER   0x098
#define DSI_INT_CTRL          0x110
#define DSI_RDBK_DATA_CTRL    0x1d4
/* INT_CTRL status bits (dsi_ctrl_hw_cmn.c): DMA_DONE
 * BIT(0), BTA_DONE BIT(20); enables are status+1. */
#define DSI_INT_DMA_DONE      (1u << 0)
#define DSI_INT_BTA_DONE      (1u << 20)
#define DSI_INT_ENABLE_MASK   ((1u << 1) | (1u << 9) | \
                               (1u << 11) | (1u << 13) | \
                               (1u << 15) | (1u << 17) | \
                               (1u << 21) | (1u << 25) | \
                               (1u << 29) | (1u << 31))

static uint32_t r8q_panel_id_from_quirks(void)
{
    bool stm = quirks_enabled("dsi-panel-id-stm");
    bool zt = quirks_enabled("dsi-panel-id-zinitix");

    /* panel=/touch= configuration wins; quirks are the
     * alias surface when panel= is unset (r8q_init
     * refuses both together). */
    if (r8q_panel_configured()) {
        return r8q_panel_lcd_id();
    }

    if (stm && zt) {
        error_report("r8q-dsi: both panel-id quirks set, "
                     "presenting no panel id");
        return 0;
    }
    if (stm) {
        return 0x805080;
    }
    if (zt) {
        return 0x800000;
    }
    return 0;
}

static void r8q_dsi_trace(R8QDisplayState *s, const char *what,
                          uint32_t a, uint32_t b)
{
    if (s->dsi_trace_n < 200) {
        s->dsi_trace_n++;
        error_report("r8q-dsi: %s a=0x%x b=0x%x panel_id=0x%x",
                     what, a, b, s->panel_id);
    }
}

/*
 * Reg trace: first touch per offset/direction, then
 * repeats only on value change (poll loops repeat one
 * value; run261: 764 INT_CTRL reads), capped in total.
 * All offsets, not just completion/RDBK: run262-265
 * XBL response_size stayed 0 for every RDBK packing,
 * so the size source is another reg in the sequence.
 */
static void r8q_dsi_reg_trace(R8QDisplayState *s, bool write,
                              hwaddr offset, unsigned size,
                              uint64_t val)
{
    uint8_t *seen = write ? s->dsi_trace_seen_w :
                            s->dsi_trace_seen_r;
    uint32_t *last = write ? s->dsi_trace_last_w :
                             s->dsi_trace_last_r;
    bool first = offset / 4 < R8Q_DSI_REGION_SIZE / 4 &&
                 !seen[offset / 4];
    bool changed = first ||
                   offset / 4 >= R8Q_DSI_REGION_SIZE / 4 ||
                   last[offset / 4] != val ||
                   /* Interleaved sequence: show an access
                    * that is not a repeat of the previous
                    * one, even at the same value. */
                   !s->dsi_trace_prev_valid ||
                   s->dsi_trace_prev_off != offset ||
                   s->dsi_trace_prev_write != write;

    if (offset / 4 < R8Q_DSI_REGION_SIZE / 4) {
        seen[offset / 4] = 1;
        last[offset / 4] = val;
    }
    s->dsi_trace_prev_off = offset;
    s->dsi_trace_prev_write = write;
    s->dsi_trace_prev_valid = true;
    if (changed && s->dsi_reg_trace_n < 800) {
        s->dsi_reg_trace_n++;
        error_report("r8q-dsi: reg %s off=0x%" HWADDR_PRIx
                     " size=%u val=0x%" PRIx64 "%s",
                     write ? "wr" : "rd", offset, size, val,
                     first ? " first" : "");
    }
}

/* Panel reply byte for a DCS/generic read command. */
static uint8_t r8q_dsi_panel_byte(R8QDisplayState *s, uint8_t cmd)
{
    switch (cmd) {
    case 0xda: return s->panel_id >> 16;
    case 0xdb: return s->panel_id >> 8;
    case 0xdc: return s->panel_id;
    case 0x0a: return 0x9c; /* RDDPM: display on, simulated */
    case 0x0c: return 0x77; /* RDDCOLMOD 24bpp, simulated */
    default:   return 0;    /* unverified, zero */
    }
}

/*
 * Latch a read response into RDBK exactly as
 * get_cmd_read_data() unpacks it: packet right-aligned
 * in a 16-byte buffer, read_cnt (RDBK_DATA_CTRL>>16) is
 * the packet length, DATAi holds bswap32 of the word
 * the driver reconstructs at buff[(3-i)*4].
 */
static void r8q_dsi_latch_rdbk(R8QDisplayState *s,
                               const uint8_t *pkt, uint32_t len)
{
    uint8_t buf[16] = {0};
    int i;

    if (len > sizeof(buf)) {
        len = sizeof(buf);
    }
    memcpy(buf + sizeof(buf) - len, pkt, len);
    for (i = 0; i < 4; i++) {
        uint32_t w;

        memcpy(&w, buf + (3 - i) * 4, 4);
        s->dsi_rdbk[i] = bswap32(w);
    }
    s->dsi_rdbk_cnt = len;
    r8q_dsi_trace(s, "rdbk", pkt[0], len);
}

/*
 * MIPI DSI header ECC over the first 3 header bytes.
 * Stage 221: XBL HAL_DSI_ReadPacket validates it in
 * software (short datatypes 01/02/11/12/21/22/28/31/32
 * at RDBK buffer+12, long 1a/1c scanned from +10);
 * with ECC 0 every reply was rejected, response_size
 * 0, lcd_id 0 (run262-277).  Table is the standard
 * DSI ECC generator table.
 */
static uint8_t r8q_dsi_ecc(const uint8_t hdr[3])
{
    static const uint8_t tab[24] = {
        0x07, 0x0b, 0x0d, 0x0e, 0x13, 0x15, 0x16, 0x19,
        0x1a, 0x1c, 0x23, 0x25, 0x26, 0x29, 0x2a, 0x2c,
        0x31, 0x32, 0x34, 0x38, 0x1f, 0x2f, 0x37, 0x3b,
    };
    uint8_t ecc = 0;
    int i, bit;

    for (i = 0; i < 3; i++) {
        for (bit = 0; bit < 8; bit++) {
            if (hdr[i] & (1u << bit)) {
                ecc ^= tab[i * 8 + bit];
            }
        }
    }
    return ecc;
}

static void r8q_dsi_read_reply(R8QDisplayState *s, uint8_t cmd)
{
    uint32_t want = s->dsi_max_return;

    if (want <= 1) {
        uint8_t pkt[4] = {0x21, r8q_dsi_panel_byte(s, cmd),
                          0, 0}; /* DCS short read 1 byte */

        pkt[3] = r8q_dsi_ecc(pkt);
        r8q_dsi_latch_rdbk(s, pkt, sizeof(pkt));
    } else if (want == 2) {
        uint8_t pkt[4] = {0x22, r8q_dsi_panel_byte(s, cmd),
                          0, 0}; /* DCS short read 2 bytes */

        pkt[3] = r8q_dsi_ecc(pkt);
        r8q_dsi_latch_rdbk(s, pkt, sizeof(pkt));
    } else {
        uint8_t pkt[16] = {0};
        uint32_t n = MIN(want, 10u);
        uint32_t i;

        pkt[0] = 0x1c; /* DCS long read response */
        pkt[1] = n;
        pkt[2] = n >> 8;
        pkt[3] = r8q_dsi_ecc(pkt);
        for (i = 0; i < n; i++) {
            pkt[4 + i] = i == 0 ?
                r8q_dsi_panel_byte(s, cmd) : 0;
        }
        /* CRC bytes zero: kernel/XBL parse ignore them. */
        r8q_dsi_latch_rdbk(s, pkt, 4 + n + 2);
    }
}

/*
 * One embedded-mode packet: header [data0, data1, type,
 * flags] + payload padded to 4 (stage 221 trace above).
 * Flags: last BIT(7), payload BIT(6), BTA BIT(5).
 */
static void r8q_dsi_packet(R8QDisplayState *s,
                           const uint8_t *p, uint32_t avail)
{
    uint8_t dtype = avail > 2 ? p[2] & 0x3f : 0;
    uint8_t flags = avail > 3 ? p[3] : 0;
    bool read = false;

    if (s->dsi_trace_n < 200) {
        s->dsi_trace_n++;
        error_report("r8q-dsi: packet dtype=0x%x raw=%02x %02x "
                     "%02x %02x avail=%u panel_id=0x%x",
                     dtype, p[0], avail > 1 ? p[1] : 0,
                     avail > 2 ? p[2] : 0,
                     avail > 3 ? p[3] : 0, avail, s->panel_id);
    }
    switch (dtype) {
    case 0x06: /* DCS read, data0 = command */
    case 0x14: /* generic read 1 param */
    case 0x24: /* generic read 2 param */
        r8q_dsi_read_reply(s, p[0]);
        read = true;
        break;
    case 0x04: /* generic read 0 param */
        r8q_dsi_read_reply(s, 0);
        read = true;
        break;
    case 0x37: /* set maximum return packet size */
        s->dsi_max_return = p[0] | (p[1] << 8);
        break;
    default:
        /* DCS/generic writes: simulated panel ACKs. */
        break;
    }
    if (read || (flags & (1u << 5))) {
        /* Embedded BTA completes with the reply; XBL
         * polls INT_CTRL BTA_DONE after a read. */
        s->dsi_int_status |= DSI_INT_BTA_DONE;
    }
}

static void r8q_dsi_dma_trigger(R8QDisplayState *s)
{
    uint32_t len = s->dsi_regs[DSI_DMA_CMD_LENGTH / 4] &
                   0xffffff;
    uint32_t ctrl = s->dsi_regs[DSI_CMD_DMA_CTRL / 4];
    g_autofree uint8_t *buf = NULL;

    if (s->dsi_trace_n < 200) {
        s->dsi_trace_n++;
        error_report("r8q-dsi: dma-trigger off=0x%x len=0x%x "
                     "ctrl=0x%x panel_id=0x%x",
                     s->dsi_regs[DSI_DMA_CMD_OFFSET / 4], len,
                     ctrl, s->panel_id);
    }
    if (len && len <= 65536) {
        buf = g_malloc(len);
        if (address_space_read(&address_space_memory,
                               s->dsi_regs[DSI_DMA_CMD_OFFSET / 4],
                               MEMTXATTRS_UNSPECIFIED,
                               buf, len) == MEMTX_OK) {
            if (s->dsi_trace_n < 200) {
                char hex[3 * 16 + 1];
                uint32_t i, n = MIN(len, 16u);

                for (i = 0; i < n; i++) {
                    snprintf(hex + i * 3, 4, "%02x ", buf[i]);
                }
                hex[n ? n * 3 - 1 : 0] = 0;
                s->dsi_trace_n++;
                error_report("r8q-dsi: dma-buf %s", hex);
            }
            if (ctrl & (1u << 28)) {
                /* Embedded mode: packet stream, each
                 * header+payload padded to 4 bytes. */
                uint32_t off = 0;

                while (off + 4 <= len) {
                    uint8_t dtype = buf[off + 2] & 0x3f;
                    uint32_t wc = buf[off] |
                                  (buf[off + 1] << 8);
                    uint32_t plen;

                    r8q_dsi_packet(s, buf + off, len - off);
                    if (dtype == 0x39 || dtype == 0x29 ||
                        dtype == 0x0c) {
                        plen = 4 + wc; /* long write */
                    } else {
                        plen = 4; /* short packet */
                    }
                    plen = (plen + 3) & ~3u;
                    if (!plen || off + plen > len + 4) {
                        break;
                    }
                    off += plen;
                    if (buf[off - plen + 3] & 0x80) {
                        break; /* last-command bit */
                    }
                }
            } else {
                /* Non-embedded: datatype in DMA_CTRL
                 * bits 21:16, buffer is raw payload.
                 * Synthesise the embedded header shape. */
                uint8_t hdr[4] = {
                    len > 0 ? buf[0] : 0,
                    len > 1 ? buf[1] : 0,
                    (ctrl >> 16) & 0x3f, 0x80,
                };

                r8q_dsi_packet(s, hdr, sizeof(hdr));
            }
        } else {
            r8q_dsi_trace(s, "dma-read-failed",
                          s->dsi_regs[DSI_DMA_CMD_OFFSET / 4],
                          len);
        }
    }
    s->dsi_int_status |= DSI_INT_DMA_DONE;
}

static bool r8q_dsi_in_window(hwaddr offset, hwaddr *reg)
{
    if (offset >= R8Q_DSI0_OFF &&
        offset < R8Q_DSI0_OFF + R8Q_DSI_SIZE) {
        *reg = offset - R8Q_DSI0_OFF;
        return true;
    }
    if (offset >= R8Q_DSI1_OFF &&
        offset < R8Q_DSI1_OFF + R8Q_DSI_SIZE) {
        *reg = offset - R8Q_DSI1_OFF;
        return true; /* same simulated panel surface */
    }
    return false;
}

static uint64_t r8q_dsi_read(R8QDisplayState *s, hwaddr reg)
{
    switch (reg) {
    case DSI_RDBK_DATA0:
    case DSI_RDBK_DATA0 + 4:
    case DSI_RDBK_DATA0 + 8:
    case DSI_RDBK_DATA0 + 12:
        return s->dsi_rdbk[(reg - DSI_RDBK_DATA0) / 4];
    case 0x000: /* HW_VERSION */
        /* DSI 2.2 encoding (dsi_display.c: version <
         * 0x20020001 is pre-2.2; kona catalog is 2.2).
         * Exact silicon step unverified. */
        return 0x20020001;
    case DSI_ACK_ERR_STATUS:
        /* Error bits 15-24 (dsi_ctrl_hw_cmn.c); the
         * simulated panel reports none. */
        return s->dsi_ack_err;
    case 0x00c: /* FIFO_STATUS */
        /* Lane FIFO empty bits 16/20/24/28
         * (dsi_ctrl_hw_2_0.c fifo_empty_mask); the
         * simulated panel drains instantly, so idle
         * reads empty. */
        return 0x11110000;
    case DSI_RDBK_DATA_CTRL:
        return s->dsi_rdbk_cnt << 16;
    case DSI_INT_CTRL:
        return s->dsi_int_status | s->dsi_int_enable;
    case DSI_STATUS_REG:
        /* Error/contention status, not INT_CTRL;
         * simulated panel reports none. */
        return 0;
    default:
        if (reg < sizeof(s->dsi_regs) && !(reg & 3)) {
            return s->dsi_regs[reg / 4];
        }
        return 0;
    }
}

static void r8q_dsi_write(R8QDisplayState *s, hwaddr reg,
                          uint64_t val)
{
    switch (reg) {
    case DSI_CMD_DMA_TRIGGER:
        if (val & 1) {
            r8q_dsi_dma_trigger(s);
        }
        break;
    case DSI_CMD_BTA_TRIGGER:
        if (val & 1) {
            s->dsi_int_status |= DSI_INT_BTA_DONE;
        }
        break;
    case DSI_RDBK_DATA_CTRL:
        if (val & 1) { /* clear_rdbk_reg */
            memset(s->dsi_rdbk, 0, sizeof(s->dsi_rdbk));
            s->dsi_rdbk_cnt = 0;
        }
        break;
    case DSI_INT_CTRL:
        /* Status bits W1C, enable bits stored: kernel
         * clear reads back status|enable and writes it
         * with the status bit set; XBL clears with the
         * bare status value (run261 wr 0x110=1). */
        s->dsi_int_status &= ~(uint32_t)val;
        s->dsi_int_enable = val & DSI_INT_ENABLE_MASK;
        break;
    case DSI_STATUS_REG:
        break; /* error clear, none latched */
    default:
        if (reg < sizeof(s->dsi_regs) && !(reg & 3)) {
            s->dsi_regs[reg / 4] = val;
        }
        break;
    }
}

static uint64_t r8q_dsi_io_read(void *opaque, hwaddr offset,
                                unsigned size)
{
    R8QDisplayState *s = opaque;
    hwaddr reg;

    if (s->panel_id && r8q_dsi_in_window(offset, &reg)) {
        uint64_t val = r8q_dsi_read(s, reg);

        r8q_dsi_reg_trace(s, false, offset, size, val);
        return val;
    }
    /* Quirk off / gap: plain stored regfile, matching the
     * catch-all ACK behaviour this region overlaps. */
    if (offset < sizeof(s->dsi_regs) && size == 4 &&
        !(offset & 3)) {
        if (s->panel_id) {
            r8q_dsi_reg_trace(s, false, offset, size,
                              s->dsi_regs[offset / 4]);
        }
        return s->dsi_regs[offset / 4];
    }
    if (s->panel_id) {
        r8q_dsi_reg_trace(s, false, offset, size, 0);
    }
    return 0;
}

static void r8q_dsi_io_write(void *opaque, hwaddr offset,
                             uint64_t val, unsigned size)
{
    R8QDisplayState *s = opaque;
    hwaddr reg;

    if (s->panel_id && r8q_dsi_in_window(offset, &reg)) {
        r8q_dsi_reg_trace(s, true, offset, size, val);
        r8q_dsi_write(s, reg, val);
        return;
    }
    if (s->panel_id) {
        r8q_dsi_reg_trace(s, true, offset, size, val);
    }
    if (offset < sizeof(s->dsi_regs) && size == 4 &&
        !(offset & 3)) {
        s->dsi_regs[offset / 4] = val;
    }
}

static const MemoryRegionOps r8q_dsi_ops = {
    .read = r8q_dsi_io_read,
    .write = r8q_dsi_io_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 8 },
    .impl = { .min_access_size = 1, .max_access_size = 4 },
};

/*
 * Bounded MDSS read trace under panel-id quirks:
 * run262-270 XBL response_size stayed 0 for every
 * DSI-window RDBK/ACK_ERR/FIFO value, so name MDSS
 * reads in the sequence.  First touch per offset
 * (SDE init writes would flood a sequence trace).
 */
static void r8q_mdss_trace(R8QDisplayState *s, bool write,
                           hwaddr offset, unsigned size,
                           uint64_t val)
{
    unsigned idx = offset / 4;

    if (!s->panel_id || write || s->mdss_trace_n >= 600 ||
        idx >= R8Q_MDSS_SIZE / 4 ||
        (s->mdss_seen_r[idx / 8] & (1u << (idx % 8)))) {
        return;
    }
    s->mdss_seen_r[idx / 8] |= 1u << (idx % 8);
    s->mdss_trace_n++;
    error_report("r8q-mdss: reg rd off=0x%" HWADDR_PRIx
                 " size=%u val=0x%" PRIx64,
                 offset, size, val);
}

static uint64_t r8q_mdss_read(void *opaque, hwaddr offset, unsigned size)
{
    R8QDisplayState *s = opaque;
    uint64_t val;

    if (offset >= R8Q_MDSS_HARNESS_OFF) {
        switch (offset - R8Q_MDSS_HARNESS_OFF) {
        case 0x00: val = s->fb_format; break;
        case 0x04: val = 0x53364533; break; /* 'S6E3' */
        case 0x08: val = R8Q_PANEL_WIDTH; break;
        case 0x0c: val = R8Q_PANEL_HEIGHT; break;
        case 0x10: val = (uint32_t)R8Q_SPLASH_FB_BASE; break;
        case 0x14: val = s->vsync_count; break;
        case 0x18: val = s->irq_status; break;
        case 0x1c: val = s->irq_enable; break;
        default:   val = 0; break;
        }
        r8q_mdss_trace(s, false, offset, size, val);
        return val;
    }
    if (offset == 0) {
        /*
         * SDE HW revision at MDSS base +0 (Samsung
         * techpack/display/msm/sde/sde_kms.c
         * _sde_kms_core_hw_rev_init: readl(mmio + 0)).
         * Kona is SDE_HW_VER_600 (sde_hw_catalog.h:
         * SDE_HW_VER(6,0,0) = 0x60000000, IS_KONA_TARGET
         * matches major/minor); exact silicon step
         * unverified, reads 0.  Stage 79: stub read 0,
         * "unsupported chipset id:0", catalog init -22,
         * msm_drm_bind error path NULL-derefed in
         * msm_drm_uninit and panicked.  Read-only
         * identity; writes to +0 ignored below.
         */
        val = 0x60000000U;
        r8q_mdss_trace(s, false, offset, size, val);
        return val;
    }
    qemu_log_mask(LOG_UNIMP,
                  "r8q-mdss-dsi (S6E3FC3): read off=0x%" HWADDR_PRIx
                  " size=%u (stub)\n", offset, size);
    val = offset < sizeof(s->mdss_regs) && size == 4 ?
          s->mdss_regs[offset / 4] : 0;
    r8q_mdss_trace(s, false, offset, size, val);
    return val;
}

static void r8q_mdss_write(void *opaque, hwaddr offset, uint64_t val,
                           unsigned size)
{
    R8QDisplayState *s = opaque;

    r8q_mdss_trace(s, true, offset, size, val);
    if (offset >= R8Q_MDSS_HARNESS_OFF) {
        switch (offset - R8Q_MDSS_HARNESS_OFF) {
        case 0x00:
            s->fb_format = val & 3;
            break;
        case 0x18: /* write-1-to-clear */
            s->irq_status &= ~(uint32_t)val;
            if (!s->irq_status) {
                qemu_irq_lower(s->irq);
            }
            break;
        case 0x1c:
            s->irq_enable = val & 1;
            if (!s->irq_enable) {
                qemu_irq_lower(s->irq);
            }
            break;
        default:
            break;
        }
        return;
    }
    qemu_log_mask(LOG_UNIMP,
                  "r8q-mdss-dsi (S6E3FC3): write off=0x%" HWADDR_PRIx
                  " size=%u val=0x%" PRIx64 " (stub)\n",
                  offset, size, val);
    if (offset && offset < sizeof(s->mdss_regs) && size == 4 &&
        !(offset & 3)) {
        s->mdss_regs[offset / 4] = val;
    }
}

static const MemoryRegionOps r8q_mdss_ops = {
    .read = r8q_mdss_read,
    .write = r8q_mdss_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 8 },
    .impl = { .min_access_size = 1, .max_access_size = 4 },
};

static void r8q_display_realize(DeviceState *dev, Error **errp)
{
    R8QDisplayState *s = R8Q_DISPLAY(dev);
    SysBusDevice *sbd = SYS_BUS_DEVICE(dev);

    /* Region 0: splash framebuffer RAM (mapped over the carve-out). */
    memory_region_init_ram(&s->fb_ram, OBJECT(dev), "r8q-splash-fb",
                           R8Q_SPLASH_FB_SIZE, &error_fatal);
    memory_region_set_log(&s->fb_ram, true, DIRTY_MEMORY_VGA);
    sysbus_init_mmio(sbd, &s->fb_ram);
    /* Region 1: MDSS/SDE register stub. */
    memory_region_init_io(&s->mdss, OBJECT(dev), &r8q_mdss_ops, s,
                          "r8q-mdss-dsi", R8Q_MDSS_SIZE);
    sysbus_init_mmio(sbd, &s->mdss);
    /* Region 2: DSI0/DSI1 controllers + panel-ID surface. */
    s->panel_id = r8q_panel_id_from_quirks();
    if (s->panel_id) {
        error_report("r8q-dsi: panel-id quirk, simulated "
                     "panel lcd_id=0x%x (fitted variant "
                     "unknown, dual-source)", s->panel_id);
    }
    memory_region_init_io(&s->dsi_io, OBJECT(dev), &r8q_dsi_ops,
                          s, "r8q-dsi-panel",
                          R8Q_DSI_REGION_SIZE);
    sysbus_init_mmio(sbd, &s->dsi_io);
    sysbus_init_irq(sbd, &s->irq);

    s->con = qemu_graphic_console_create(dev, 0, &r8q_display_gfx_ops, s);
    qemu_console_resize(s->con, R8Q_PANEL_WIDTH, R8Q_PANEL_HEIGHT);
}

static void r8q_display_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);

    set_bit(DEVICE_CATEGORY_DISPLAY, dc->categories);
    dc->realize = r8q_display_realize;
    dc->desc = "r8q S6E3FC3 panel: splash FB scanout + MDSS/DSI stub";
}

static const TypeInfo r8q_display_info = {
    .name = TYPE_R8Q_DISPLAY,
    .parent = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(R8QDisplayState),
    .class_init = r8q_display_class_init,
};

/* ------------------------------------------------------------------ */
/* Touch: FTS5CU56A functional core, invented harness regs            */
/* ------------------------------------------------------------------ */

#define TYPE_R8Q_TOUCH "r8q-touch-fts5cu56a"
OBJECT_DECLARE_SIMPLE_TYPE(R8QTouchState, R8Q_TOUCH)

struct R8QTouchState {
    SysBusDevice parent_obj;
    MemoryRegion iomem;
    qemu_irq irq;
    QemuInputHandlerState *hs;
    uint32_t x, y;
    bool down;
    bool pending;
    uint32_t event_seq;
};

static void r8q_touch_event(DeviceState *dev, QemuConsole *src,
                            QemuInputEvent *evt)
{
    R8QTouchState *s = R8Q_TOUCH(dev);

    switch (evt->type) {
    case INPUT_EVENT_KIND_ABS:
        if (evt->abs.axis == INPUT_AXIS_X) {
            s->x = (uint32_t)evt->abs.value * (R8Q_PANEL_WIDTH - 1) /
                   INPUT_EVENT_ABS_MAX;
        } else if (evt->abs.axis == INPUT_AXIS_Y) {
            s->y = (uint32_t)evt->abs.value * (R8Q_PANEL_HEIGHT - 1) /
                   INPUT_EVENT_ABS_MAX;
        }
        break;
    case INPUT_EVENT_KIND_BTN:
        if (evt->btn.button == INPUT_BUTTON_LEFT) {
            s->down = evt->btn.down;
        }
        break;
    default:
        break;
    }
}

static void r8q_touch_sync(DeviceState *dev)
{
    R8QTouchState *s = R8Q_TOUCH(dev);

    s->event_seq++;
    s->pending = true;
    qemu_irq_raise(s->irq);
}

static const QemuInputHandler r8q_touch_handler = {
    .name = "r8q FTS5CU56A touch (harness)",
    .mask = INPUT_EVENT_MASK_BTN | INPUT_EVENT_MASK_ABS,
    .event = r8q_touch_event,
    .sync = r8q_touch_sync,
};

static uint64_t r8q_touch_read(void *opaque, hwaddr offset, unsigned size)
{
    R8QTouchState *s = opaque;

    switch (offset) {
    case 0x00: return 0x46545335; /* 'FTS5' */
    case 0x04: return (s->down ? 1 : 0) | (s->pending ? 2 : 0);
    case 0x08: return s->x;
    case 0x0c: return s->y;
    case 0x10: return s->down ? 255 : 0; /* no real pressure source */
    case 0x14: return s->event_seq;
    case 0x1c: return R8Q_PANEL_WIDTH - 1;
    case 0x20: return R8Q_PANEL_HEIGHT - 1;
    default:
        qemu_log_mask(LOG_UNIMP,
                      "r8q-touch-fts5cu56a: read off=0x%" HWADDR_PRIx
                      " (harness map, not hardware)\n", offset);
        return 0;
    }
}

static void r8q_touch_write(void *opaque, hwaddr offset, uint64_t val,
                            unsigned size)
{
    R8QTouchState *s = opaque;

    if (offset == 0x18 && (val & 1)) { /* IRQ_ACK */
        s->pending = false;
        qemu_irq_lower(s->irq);
        return;
    }
    qemu_log_mask(LOG_UNIMP,
                  "r8q-touch-fts5cu56a: write off=0x%" HWADDR_PRIx
                  " val=0x%" PRIx64 " (harness map, not hardware)\n",
                  offset, val);
}

static const MemoryRegionOps r8q_touch_ops = {
    .read = r8q_touch_read,
    .write = r8q_touch_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 4 },
    .impl = { .min_access_size = 1, .max_access_size = 4 },
};

static void r8q_touch_realize(DeviceState *dev, Error **errp)
{
    R8QTouchState *s = R8Q_TOUCH(dev);
    SysBusDevice *sbd = SYS_BUS_DEVICE(dev);

    memory_region_init_io(&s->iomem, OBJECT(dev), &r8q_touch_ops, s,
                          "r8q-touch-fts5cu56a", R8Q_TOUCH_SIZE);
    sysbus_init_mmio(sbd, &s->iomem);
    sysbus_init_irq(sbd, &s->irq);
    s->hs = qemu_input_handler_register(dev, &r8q_touch_handler);
    qemu_input_handler_activate(s->hs);
}

static void r8q_touch_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);

    set_bit(DEVICE_CATEGORY_INPUT, dc->categories);
    dc->realize = r8q_touch_realize;
    dc->desc = "r8q FTS5CU56A touch (QEMU input, invented harness regs)";
}

static const TypeInfo r8q_touch_info = {
    .name = TYPE_R8Q_TOUCH,
    .parent = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(R8QTouchState),
    .class_init = r8q_touch_class_init,
};

/* ------------------------------------------------------------------ */
/* Audio: CS35L41/WCD938x PCM ring -> QEMU audio backend              */
/* ------------------------------------------------------------------ */

#define TYPE_R8Q_AUDIO "r8q-audio-cs35l41"
OBJECT_DECLARE_SIMPLE_TYPE(R8QAudioState, R8Q_AUDIO)

struct R8QAudioState {
    SysBusDevice parent_obj;
    MemoryRegion iomem;
    qemu_irq irq;
    AudioBackend *audio_be;
    SWVoiceOut *voice;
    QEMUTimer *timer;
    bool running;
    bool irq_pending;
    uint64_t dma_addr;
    uint32_t dma_len;
    uint32_t period;
    uint32_t pos;
    uint32_t rate;
    uint32_t channels;
    uint32_t volume;
};

static void r8q_audio_cb(void *opaque, int avail)
{
    /* Playback is timer-driven; the backend callback is a no-op. */
}

static bool r8q_audio_open_voice(R8QAudioState *s)
{
    struct audsettings as = {
        .freq = s->rate ? s->rate : 48000,
        .nchannels = s->channels == 1 ? 1 : 2,
        .fmt = AUDIO_FORMAT_S16,
        .big_endian = false,
    };

    if (!s->audio_be) {
        return false;
    }
    if (s->voice) {
        audio_be_close_out(s->audio_be, s->voice);
        s->voice = NULL;
    }
    s->voice = audio_be_open_out(s->audio_be, NULL, "r8q.cs35l41", s,
                                 r8q_audio_cb, &as);
    if (s->voice) {
        audio_be_set_volume_out_lr(s->audio_be, s->voice, s->volume == 0,
                                   s->volume, s->volume);
        audio_be_set_active_out(s->audio_be, s->voice, s->running);
    }
    return s->voice != NULL;
}

static void r8q_audio_timer(void *opaque)
{
    R8QAudioState *s = opaque;
    uint8_t buf[8192];

    if (!s->running) {
        return;
    }
    if (s->dma_len && s->period) {
        uint32_t chunk = MIN(s->period, (uint32_t)sizeof(buf));
        uint32_t first = MIN(chunk, s->dma_len - s->pos);

        if (dma_memory_read(&address_space_memory, s->dma_addr + s->pos,
                            buf, first, MEMTXATTRS_UNSPECIFIED) ==
                MEMTX_OK &&
            first < chunk) {
            dma_memory_read(&address_space_memory, s->dma_addr,
                            buf + first, chunk - first,
                            MEMTXATTRS_UNSPECIFIED);
        }
        if (s->voice) {
            audio_be_write(s->audio_be, s->voice, buf, chunk);
        }
        /* No voice (no audiodev): samples are consumed and dropped,
         * POS/irq still advance so a harness driver makes progress. */
        s->pos = (s->pos + chunk) % s->dma_len;
        s->irq_pending = true;
        qemu_irq_raise(s->irq);
    }
    timer_mod(s->timer,
              qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + 10 * 1000 * 1000);
}

static uint64_t r8q_audio_read(void *opaque, hwaddr offset, unsigned size)
{
    R8QAudioState *s = opaque;

    switch (offset) {
    case 0x00: return 0x43533335; /* 'CS35' */
    case 0x04: return s->running ? 1 : 0;
    case 0x08: return (s->running ? 1 : 0) | (s->voice ? 2 : 0) |
                      (s->irq_pending ? 4 : 0);
    case 0x0c: return (uint32_t)s->dma_addr;
    case 0x10: return (uint32_t)(s->dma_addr >> 32);
    case 0x14: return s->dma_len;
    case 0x18: return s->period;
    case 0x1c: return s->pos;
    case 0x20: return s->rate;
    case 0x24: return s->channels;
    case 0x2c: return s->volume;
    default:
        qemu_log_mask(LOG_UNIMP,
                      "r8q-audio-cs35l41/wcd938x: read off=0x%" HWADDR_PRIx
                      " (harness map, not hardware)\n", offset);
        return 0;
    }
}

static void r8q_audio_write(void *opaque, hwaddr offset, uint64_t val,
                            unsigned size)
{
    R8QAudioState *s = opaque;

    switch (offset) {
    case 0x04: /* CTRL */
        if ((val & 1) && !s->running) {
            s->running = true;
            s->pos = 0;
            r8q_audio_open_voice(s); /* applies RATE/CHANNELS */
            timer_mod(s->timer, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) +
                                    10 * 1000 * 1000);
        } else if (!(val & 1) && s->running) {
            s->running = false;
            timer_del(s->timer);
            if (s->voice) {
                audio_be_set_active_out(s->audio_be, s->voice, false);
            }
        }
        break;
    case 0x0c: s->dma_addr = (s->dma_addr & ~0xffffffffULL) | (uint32_t)val; break;
    case 0x10: s->dma_addr = (s->dma_addr & 0xffffffffULL) | (val << 32); break;
    case 0x14: s->dma_len = val & ~3u; break;
    case 0x18: s->period = val ? (val & ~3u) : 4096; break;
    case 0x20: s->rate = val; break;
    case 0x24: s->channels = val == 1 ? 1 : 2; break;
    case 0x28: /* IRQ_ACK */
        if (val & 1) {
            s->irq_pending = false;
            qemu_irq_lower(s->irq);
        }
        break;
    case 0x2c:
        s->volume = val > 255 ? 255 : val;
        if (s->voice) {
            audio_be_set_volume_out_lr(s->audio_be, s->voice,
                                       s->volume == 0, s->volume, s->volume);
        }
        break;
    default:
        qemu_log_mask(LOG_UNIMP,
                      "r8q-audio-cs35l41/wcd938x: write off=0x%" HWADDR_PRIx
                      " val=0x%" PRIx64 " (harness map, not hardware)\n",
                      offset, val);
        break;
    }
}

static const MemoryRegionOps r8q_audio_ops = {
    .read = r8q_audio_read,
    .write = r8q_audio_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 4 },
    .impl = { .min_access_size = 1, .max_access_size = 4 },
};

static void r8q_audio_realize(DeviceState *dev, Error **errp)
{
    R8QAudioState *s = R8Q_AUDIO(dev);
    SysBusDevice *sbd = SYS_BUS_DEVICE(dev);
    Error *local_err = NULL;

    s->period = 4096;
    s->rate = 48000;
    s->channels = 2;
    s->volume = 255;
    memory_region_init_io(&s->iomem, OBJECT(dev), &r8q_audio_ops, s,
                          "r8q-audio-cs35l41", R8Q_AUDIO_SIZE);
    sysbus_init_mmio(sbd, &s->iomem);
    sysbus_init_irq(sbd, &s->irq);
    s->timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, r8q_audio_timer, s);
    /* Audio is best-effort: no audiodev must not fail machine init. */
    if (!audio_be_check(&s->audio_be, &local_err)) {
        qemu_log_mask(LOG_UNIMP,
                      "r8q-audio-cs35l41: no audio backend (%s); "
                      "PCM will be consumed and dropped\n",
                      error_get_pretty(local_err));
        error_free(local_err);
        s->audio_be = NULL;
    }
}

static const Property r8q_audio_properties[] = {
    DEFINE_AUDIO_PROPERTIES(R8QAudioState, audio_be),
};

static void r8q_audio_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);

    set_bit(DEVICE_CATEGORY_SOUND, dc->categories);
    dc->realize = r8q_audio_realize;
    dc->desc = "r8q CS35L41/WCD938x audio (PCM ring harness -> backend)";
    device_class_set_props(dc, r8q_audio_properties);
}

static const TypeInfo r8q_audio_info = {
    .name = TYPE_R8Q_AUDIO,
    .parent = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(R8QAudioState),
    .class_init = r8q_audio_class_init,
};

/* ------------------------------------------------------------------ */
/* Camera: synthetic frame generator, invented harness regs           */
/* ------------------------------------------------------------------ */

#define TYPE_R8Q_CAMERA "r8q-camera-synth"
OBJECT_DECLARE_SIMPLE_TYPE(R8QCameraState, R8Q_CAMERA)

static const char *const r8q_sensor_names[] = {
    "imx616", "s5k3l6", "imx555", "hi847",
};

struct R8QCameraState {
    SysBusDevice parent_obj;
    MemoryRegion iomem;
    qemu_irq irq;
    QEMUTimer *timer;
    bool running;
    bool irq_pending;
    uint64_t buf_addr;
    uint32_t width, height, stride;
    uint32_t frame_count;
    uint32_t sensor;
    uint32_t fps;
};

static void r8q_camera_generate_frame(R8QCameraState *s)
{
    uint32_t w = MIN(s->width, 4096u);
    uint32_t h = MIN(s->height, 4096u);
    uint32_t stride = s->stride ? s->stride : w * 4;
    uint8_t *row;
    uint32_t x, y;

    if (!w || !h || stride < w * 4) {
        qemu_log_mask(LOG_GUEST_ERROR,
                      "r8q-camera-synth (%s): bad geometry %ux%u stride %u\n",
                      r8q_sensor_names[s->sensor & 3], w, h, stride);
        return;
    }
    row = g_malloc(stride);
    for (y = 0; y < h; y++) {
        for (x = 0; x < w; x++) {
            uint8_t *p = row + x * 4;
            p[0] = w > 1 ? x * 255 / (w - 1) : 0;          /* R: x grad */
            p[1] = h > 1 ? y * 255 / (h - 1) : 0;          /* G: y grad */
            p[2] = (s->frame_count + (s->sensor << 6)) & 0xff; /* B */
            p[3] = 0xff;                                   /* A */
        }
        if (y == 0 && w >= 4) {
            /* Frame counter in the first 4 pixels (LE bytes). */
            uint32_t fc = s->frame_count;
            int i;
            for (i = 0; i < 4; i++) {
                row[i * 4 + 0] = (fc >> (i * 8)) & 0xff;
                row[i * 4 + 1] = 0;
                row[i * 4 + 2] = 0;
                row[i * 4 + 3] = 0xff;
            }
        }
        if (dma_memory_write(&address_space_memory,
                             s->buf_addr + (uint64_t)y * stride, row, stride,
                             MEMTXATTRS_UNSPECIFIED) != MEMTX_OK) {
            qemu_log_mask(LOG_GUEST_ERROR,
                          "r8q-camera-synth (%s): frame write to "
                          "0x%" PRIx64 " failed at row %u\n",
                          r8q_sensor_names[s->sensor & 3], s->buf_addr, y);
            break;
        }
    }
    g_free(row);
    s->frame_count++;
    s->irq_pending = true;
    qemu_irq_raise(s->irq);
}

static void r8q_camera_timer(void *opaque)
{
    R8QCameraState *s = opaque;
    uint32_t fps = s->fps ? MIN(s->fps, 120u) : 30;

    if (!s->running) {
        return;
    }
    r8q_camera_generate_frame(s);
    timer_mod(s->timer, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) +
                            NANOSECONDS_PER_SECOND / fps);
}

static uint64_t r8q_camera_read(void *opaque, hwaddr offset, unsigned size)
{
    R8QCameraState *s = opaque;

    switch (offset) {
    case 0x00: return 0x43414d30; /* 'CAM0' */
    case 0x04: return s->running ? 1 : 0;
    case 0x08: return (s->running ? 1 : 0) | (s->irq_pending ? 2 : 0);
    case 0x0c: return (uint32_t)s->buf_addr;
    case 0x10: return (uint32_t)(s->buf_addr >> 32);
    case 0x14: return s->width;
    case 0x18: return s->height;
    case 0x1c: return s->stride;
    case 0x20: return s->frame_count;
    case 0x24: return s->sensor;
    case 0x2c: return s->fps;
    default:
        qemu_log_mask(LOG_UNIMP,
                      "r8q-camera-synth (%s): read off=0x%" HWADDR_PRIx
                      " (harness map, not CAMSS/ISP)\n",
                      r8q_sensor_names[s->sensor & 3], offset);
        return 0;
    }
}

static void r8q_camera_write(void *opaque, hwaddr offset, uint64_t val,
                             unsigned size)
{
    R8QCameraState *s = opaque;

    switch (offset) {
    case 0x04: /* CTRL */
        if (val & 2) { /* single-shot */
            r8q_camera_generate_frame(s);
        }
        if ((val & 1) && !s->running) {
            s->running = true;
            timer_mod(s->timer, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL));
        } else if (!(val & 1) && s->running) {
            s->running = false;
            timer_del(s->timer);
        }
        break;
    case 0x0c: s->buf_addr = (s->buf_addr & ~0xffffffffULL) | (uint32_t)val; break;
    case 0x10: s->buf_addr = (s->buf_addr & 0xffffffffULL) | (val << 32); break;
    case 0x14: s->width = val; break;
    case 0x18: s->height = val; break;
    case 0x1c: s->stride = val; break;
    case 0x24: s->sensor = val & 3; break;
    case 0x28: /* IRQ_ACK */
        if (val & 1) {
            s->irq_pending = false;
            qemu_irq_lower(s->irq);
        }
        break;
    case 0x2c: s->fps = val; break;
    default:
        qemu_log_mask(LOG_UNIMP,
                      "r8q-camera-synth (%s): write off=0x%" HWADDR_PRIx
                      " val=0x%" PRIx64 " (harness map, not CAMSS/ISP)\n",
                      r8q_sensor_names[s->sensor & 3], offset, val);
        break;
    }
}

static const MemoryRegionOps r8q_camera_ops = {
    .read = r8q_camera_read,
    .write = r8q_camera_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 4 },
    .impl = { .min_access_size = 1, .max_access_size = 4 },
};

static void r8q_camera_realize(DeviceState *dev, Error **errp)
{
    R8QCameraState *s = R8Q_CAMERA(dev);
    SysBusDevice *sbd = SYS_BUS_DEVICE(dev);

    s->width = 640;
    s->height = 480;
    s->fps = 30;
    memory_region_init_io(&s->iomem, OBJECT(dev), &r8q_camera_ops, s,
                          "r8q-camera-synth", R8Q_CAMERA_SIZE);
    sysbus_init_mmio(sbd, &s->iomem);
    sysbus_init_irq(sbd, &s->irq);
    s->timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, r8q_camera_timer, s);
}

static void r8q_camera_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);

    dc->realize = r8q_camera_realize;
    dc->desc = "r8q synthetic camera (imx616/s5k3l6/imx555/hi847 labels)";
}

static const TypeInfo r8q_camera_info = {
    .name = TYPE_R8Q_CAMERA,
    .parent = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(R8QCameraState),
    .class_init = r8q_camera_class_init,
};

/* ------------------------------------------------------------------ */
/* Instantiation                                                      */
/* ------------------------------------------------------------------ */

typedef struct R8QMapEntry {
    hwaddr addr;
    int priority; /* INT_MIN = plain sysbus_mmio_map (priority 0) */
} R8QMapEntry;

/*
 * Create + realize + map one sysbus device.  Guarded by
 * object_class_by_name so a build without these types (or a duplicate
 * call) logs and skips instead of crashing.  @spi is -1 for no irq.
 * Returns the device or NULL; ownership passes to the sysbus/QOM tree
 * (sysbus_realize_and_unref), callers must not free it.
 */
static DeviceState *r8q_create(const char *type, const R8QMapEntry *maps,
                               int nmaps, int spi, qemu_irq *spi_lines)
{
    DeviceState *dev;
    SysBusDevice *sbd;
    int i;

    if (!object_class_by_name(type)) {
        qemu_log_mask(LOG_UNIMP,
                      "r8q-peripherals: type %s not registered, skipping\n",
                      type);
        return NULL;
    }
    dev = qdev_new(type);
    sbd = SYS_BUS_DEVICE(dev);
    if (!sysbus_realize_and_unref(sbd, &error_fatal)) {
        return NULL; /* unreachable with error_fatal, kept for clarity */
    }
    for (i = 0; i < nmaps; i++) {
        if (maps[i].priority == INT_MIN) {
            sysbus_mmio_map(sbd, i, maps[i].addr);
        } else {
            sysbus_mmio_map_overlap(sbd, i, maps[i].addr, maps[i].priority);
        }
    }
    if (spi >= 0 && spi_lines) {
        sysbus_connect_irq(sbd, 0, spi_lines[spi]);
    }
    return dev;
}

static void r8q_create_stub(const char *name, uint32_t kind,
                            hwaddr base, uint64_t size,
                            hwaddr base2, uint64_t size2)
{
    DeviceState *dev;
    SysBusDevice *sbd;

    if (!object_class_by_name(TYPE_R8Q_STUB)) {
        qemu_log_mask(LOG_UNIMP,
                      "r8q-peripherals: %s stub type missing, skipping %s\n",
                      TYPE_R8Q_STUB, name);
        return;
    }
    dev = qdev_new(TYPE_R8Q_STUB);
    qdev_prop_set_string(dev, "name", name);
    qdev_prop_set_uint64(dev, "size", size);
    qdev_prop_set_uint64(dev, "size2", size2);
    qdev_prop_set_uint32(dev, "kind", kind);
    sbd = SYS_BUS_DEVICE(dev);
    sysbus_realize_and_unref(sbd, &error_fatal);
    /* Priority -1000 (like unimplemented-device): a real model mapped
     * later at the same address wins, the stub only catches accesses
     * nobody else claims. */
    sysbus_mmio_map_overlap(sbd, 0, base, -1000);
    if (size2) {
        sysbus_mmio_map_overlap(sbd, 1, base2, -1000);
    }
}

void r8q_peripherals_init(MemoryRegion *sysmem, qemu_irq *spi)
{
    static bool done;

    (void)sysmem; /* sysbus mapping targets system memory; see header */
    if (done) {
        qemu_log_mask(LOG_UNIMP,
                      "r8q-peripherals: init called twice, ignoring\n");
        return;
    }
    done = true;

    /* Display: FB RAM shadows the splash carve-out (priority 1);
     * MDSS/DSI regs at their DTB address. */
    {
        static const R8QMapEntry maps[] = {
            { R8Q_SPLASH_FB_BASE, 1 },
            { R8Q_MDSS_BASE, INT_MIN },
            /* Overlap the catch-all ACK regfile. */
            { R8Q_DSI_BASE, 1 },
        };
        r8q_create(TYPE_R8Q_DISPLAY, maps, ARRAY_SIZE(maps),
                   R8Q_SPI_MDSS, spi);
    }
    /* Functional harness devices. */
    {
        static const R8QMapEntry touch[] = { { R8Q_TOUCH_BASE, INT_MIN } };
        static const R8QMapEntry audio[] = { { R8Q_AUDIO_BASE, INT_MIN } };
        static const R8QMapEntry camera[] = { { R8Q_CAMERA_BASE, INT_MIN } };
        r8q_create(TYPE_R8Q_TOUCH, touch, ARRAY_SIZE(touch),
                   R8Q_SPI_TOUCH, spi);
        r8q_create(TYPE_R8Q_AUDIO, audio, ARRAY_SIZE(audio),
                   R8Q_SPI_AUDIO, spi);
        r8q_create(TYPE_R8Q_CAMERA, camera, ARRAY_SIZE(camera),
                   R8Q_SPI_CAMERA, spi);
    }
    /* Truthful stubs at DTB addresses. */
    r8q_create_stub("r8q-qca6390-wifi-bt-pcie0", R8Q_STUB_QCA6390,
                    R8Q_QCA6390_CTRL, R8Q_QCA6390_CTRL_SZ,
                    R8Q_QCA6390_WIN, R8Q_QCA6390_WIN_SZ);
    r8q_create_stub("r8q-sdx55-modem-pcie1-mhi", R8Q_STUB_SDX55,
                    R8Q_SDX55_CTRL, R8Q_SDX55_CTRL_SZ,
                    R8Q_SDX55_WIN, R8Q_SDX55_WIN_SZ);
    r8q_create_stub("r8q-kgsl-adreno650", R8Q_STUB_KGSL,
                    R8Q_KGSL_BASE, R8Q_KGSL_SIZE, 0, 0);
    r8q_create_stub("r8q-camcc", R8Q_STUB_CAMCC,
                    R8Q_CAMCC_BASE, R8Q_CC_SIZE, 0, 0);
    r8q_create_stub("r8q-videocc", R8Q_STUB_VIDEOCC,
                    R8Q_VIDEOCC_BASE, R8Q_CC_SIZE, 0, 0);
    /* Truthful stubs for I2C/SPI parts, harness window (invented). */
    r8q_create_stub("r8q-max77705-charger-fuelgauge", R8Q_STUB_MAX77705,
                    R8Q_MAX77705_BASE, R8Q_STUB_HARNESS_SZ, 0, 0);
    r8q_create_stub("r8q-gw9558-fingerprint", R8Q_STUB_FINGERPRINT,
                    R8Q_FINGERPRINT_BASE, R8Q_STUB_HARNESS_SZ, 0, 0);
    r8q_create_stub("r8q-sn100u-nfc", R8Q_STUB_NFC,
                    R8Q_NFC_BASE, R8Q_STUB_HARNESS_SZ, 0, 0);
    r8q_create_stub("r8q-slpi-sensors", R8Q_STUB_SLPI,
                    R8Q_SLPI_BASE, R8Q_STUB_HARNESS_SZ, 0, 0);
}

static void r8q_peripherals_register_types(void)
{
    type_register_static(&r8q_stub_info);
    type_register_static(&r8q_display_info);
    type_register_static(&r8q_touch_info);
    type_register_static(&r8q_audio_info);
    type_register_static(&r8q_camera_info);
}

type_init(r8q_peripherals_register_types)
