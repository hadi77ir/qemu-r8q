/*
 * Qualcomm GENI Serial Engine, UART FIFO mode, chardev-backed.
 * See include/hw/arm/sm8250-geni-uart.h for wiring.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * Register sources (clean-room, semantics only, no driver code):
 *  - GENI SE common layout, IRQ bits, FIFO status fields,
 *    summary SE_IRQ_EN: Samsung kernel tree
 *    include/linux/qcom-geni-se.h and
 *    drivers/soc/qcom/qcom-geni-se.c; identical layout to the
 *    sibling GENI I2C model (hw/arm/sm8250-geni-i2c.c).
 *  - SE window/IRQ: kona-qupv3.dtsi qupv3_se2_2uart
 *    qcom,qup_uart@988000 reg 0x4000, GIC_SPI 603, clocks
 *    GCC_QUPV3_WRAP0_S2_CLK + wrap M/S AHB (GCC not modelled;
 *    dev DT substitutes fixed clocks, labelled as stand-ins).
 *  - Protocol field of GENI_FW_REVISION_RO: se_protocol_types
 *    in qcom-geni-se.h (UART = 2, I2C = 3 as in the I2C model).
 *  - TX is the master sequencer, RX the secondary: M_CMD0
 *    opcode 1 = START_TX (contrib/r8q/STRICT-VALIDATION.md
 *    section 4.4), S_CMD0 opcode 1 = START_READ, opcode 3 =
 *    STOP_READ (mainline qcom-geni-serial command set;
 *    opcode 2 on S is also accepted as stop, UNVERIFIED which
 *    of 2/3 a given driver uses).  TX/RX transfer-length
 *    registers sit at the protocol offsets 0x26c/0x270 shared
 *    with I2C; UART parity/stop/stale config at 0x274..0x280
 *    is stored, not interpreted (chardev has no wire format).
 *  - S_GP_IRQ_0 is treated as the RX-stale indication (data
 *    sitting below the RX watermark), as in the mainline
 *    driver's RX handling; exact GP bit assignment beyond
 *    that is UNVERIFIED.
 *
 * Execution is synchronous: TX FIFO words are consumed as
 * written and emitted to the chardev (little-endian byte
 * packing, final word truncated to the transfer length), so
 * TX_FIFO_STATUS always reads 0 words and poll loops on
 * CMD_DONE / FIFO space never hang, with or without a
 * chardev (absent chardev drops TX bytes).  A TX FIFO write
 * with no active START_TX still emits its access-size bytes:
 * stock SBL1 drives its GENI UART SE that way
 * (0xa90000+0x700, NEXT-SURFACES.md).  RX bytes from the
 * chardev are buffered whether or not START_READ has been
 * issued yet (deviation from wire behaviour, so console
 * input typed before probe is not lost) and surface through
 * RX_FIFO_STATUS / S IRQ watermark+last+stale bits, which
 * are level-like: they re-latch after S_IRQ_CLEAR while
 * undrained data remains.  DMA/GPI mode is not modelled:
 * DMA_MODE_EN is stored and logged, FIFO transfers still
 * work.  Unmodelled offsets are stored.
 */
#include "qemu/osdep.h"
#include "qapi/error.h"
#include "qemu/log.h"
#include "qemu/module.h"
#include "hw/core/sysbus.h"
#include "hw/core/qdev-properties.h"
#include "hw/core/qdev-properties-system.h"
#include "hw/core/irq.h"
#include "migration/vmstate.h"
#include "hw/arm/sm8250-geni-uart.h"

/* GENI SE common registers (qcom-geni-se.h) */
#define SE_GENI_STATUS           0x040
#define GENI_IF_DISABLE_RO       0x064
#define GENI_FW_REVISION_RO      0x068
#define SE_UART_TX_TRANS_LEN     0x26c
#define SE_UART_RX_TRANS_LEN     0x270
#define SE_GENI_DMA_MODE_EN      0x258
#define SE_GENI_M_CMD0           0x600
#define SE_GENI_M_CMD_CTRL_REG   0x604
#define SE_GENI_M_IRQ_STATUS     0x610
#define SE_GENI_M_IRQ_EN         0x614
#define SE_GENI_M_IRQ_CLEAR      0x618
#define SE_GENI_M_IRQ_EN_SET     0x61c
#define SE_GENI_M_IRQ_EN_CLEAR   0x620
#define SE_GENI_S_CMD0           0x630
#define SE_GENI_S_CMD_CTRL_REG   0x634
#define SE_GENI_S_IRQ_STATUS     0x640
#define SE_GENI_S_IRQ_EN         0x644
#define SE_GENI_S_IRQ_CLEAR      0x648
#define SE_GENI_S_IRQ_EN_SET     0x64c
#define SE_GENI_S_IRQ_EN_CLEAR   0x650
#define SE_GENI_TX_FIFOn         0x700
#define SE_GENI_RX_FIFOn         0x780
#define SE_GENI_TX_FIFO_STATUS   0x800
#define SE_GENI_RX_FIFO_STATUS   0x804
#define SE_GENI_TX_WATERMARK_REG 0x80c
#define SE_GENI_RX_WATERMARK_REG 0x810
#define SE_GENI_RX_RFR_WATERMARK_REG 0x814
#define SE_GENI_M_GP_LENGTH      0x910
#define SE_GENI_S_GP_LENGTH      0x914
#define SE_IRQ_EN                0xe1c
#define SE_HW_PARAM_0            0xe24
#define SE_HW_PARAM_1            0xe28

#define SE_GENI_STATUS_M_CMD_ACTIVE (1u << 0)
#define SE_GENI_STATUS_S_CMD_ACTIVE (1u << 12)
#define RX_FIFO_LAST                (1u << 31)
#define RX_FIFO_LAST_BYTE_VALID_SHIFT 28
#define RX_FIFO_WC_MASK             0x01ffffffu
#define WATERMARK_MASK              0x3fu

/* Summary IRQ enables (qcom-geni-se.c) */
#define SE_IRQ_DMA_RX_EN (1u << 0)
#define SE_IRQ_DMA_TX_EN (1u << 1)
#define SE_IRQ_GENI_M_EN (1u << 2)
#define SE_IRQ_GENI_S_EN (1u << 3)

/* Master/secondary IRQ status/enable bits (qcom-geni-se.h) */
#define CMD_DONE          (1u << 0)
#define CMD_OVERRUN       (1u << 1)
#define ILLEGAL_CMD       (1u << 2)
#define CMD_FAILURE       (1u << 3)
#define CMD_CANCEL        (1u << 4)
#define CMD_ABORT         (1u << 5)
#define GP_IRQ_0          (1u << 9)  /* S: RX stale, see header */
#define RX_FIFO_WATERMARK (1u << 26)
#define RX_FIFO_LAST_IRQ  (1u << 27)
#define TX_FIFO_WATERMARK (1u << 30)

/* M_CMD0/S_CMD0 encoding (qcom-geni-se.h) */
#define CMD_OPCODE_SHIFT 27
#define UART_START_TX    1
#define UART_START_READ  1
#define UART_STOP_READ   3
#define UART_STOP_READ_ALT 2 /* accepted too, UNVERIFIED */

/* M/S_CMD_CTRL bits */
#define GENI_DISABLE    (1u << 0)
#define GENI_CMD_ABORT  (1u << 1)
#define GENI_CMD_CANCEL (1u << 2)

static void geni_uart_update_irq(Sm8250GeniUartState *s)
{
    bool level = false;

    if ((s->se_irq_en & SE_IRQ_GENI_M_EN) &&
        (s->m_irq_status & s->m_irq_en)) {
        level = true;
    }
    if ((s->se_irq_en & SE_IRQ_GENI_S_EN) &&
        (s->s_irq_status & s->s_irq_en)) {
        level = true;
    }
    qemu_set_irq(s->irq, level);
}

static uint32_t geni_uart_rx_bytes(Sm8250GeniUartState *s)
{
    return s->rx_total - s->rx_pos;
}

/*
 * Watermark/last/stale bits are level-like: they reflect
 * FIFO state, so they re-latch after IRQ_CLEAR while the
 * condition holds (driver drains in its handler, then
 * clears).  Same discipline as the GENI I2C model.
 */
static void geni_uart_refresh(Sm8250GeniUartState *s)
{
    uint32_t left = geni_uart_rx_bytes(s);
    uint32_t words = (left + 3) / 4;

    if (s->tx_active && s->tx_got < s->tx_need &&
        s->tx_watermark) {
        s->m_irq_status |= TX_FIFO_WATERMARK;
    } else {
        s->m_irq_status &= ~TX_FIFO_WATERMARK;
    }
    if (left && s->rx_watermark && words >= s->rx_watermark) {
        s->s_irq_status |= RX_FIFO_WATERMARK;
    } else {
        s->s_irq_status &= ~RX_FIFO_WATERMARK;
    }
    if (left && left <= 4) {
        s->s_irq_status |= RX_FIFO_LAST_IRQ;
    } else {
        s->s_irq_status &= ~RX_FIFO_LAST_IRQ;
    }
    if (left) {
        s->s_irq_status |= GP_IRQ_0; /* stale: data waiting */
    } else {
        s->s_irq_status &= ~GP_IRQ_0;
    }
    geni_uart_update_irq(s);
}

static int geni_uart_can_receive(void *opaque)
{
    Sm8250GeniUartState *s = opaque;

    if (s->rx_pos == s->rx_total) {
        s->rx_pos = s->rx_total = 0;
    }
    return GENI_UART_RX_MAX_BYTES - s->rx_total;
}

static void geni_uart_receive(void *opaque, const uint8_t *buf,
                              int size)
{
    Sm8250GeniUartState *s = opaque;
    int room = geni_uart_can_receive(s);

    size = MIN(size, room);
    if (size <= 0) {
        return;
    }
    memcpy(s->rx_buf + s->rx_total, buf, size);
    s->rx_total += size;
    geni_uart_refresh(s);
}

static void geni_uart_tx_finish(Sm8250GeniUartState *s)
{
    s->tx_active = false;
    s->gp_length = s->tx_got;
    s->m_irq_status |= CMD_DONE;
    geni_uart_refresh(s);
}

static void geni_uart_start_tx(Sm8250GeniUartState *s, uint32_t val)
{
    s->m_cmd0 = val;
    if ((val >> CMD_OPCODE_SHIFT) != UART_START_TX) {
        s->tx_active = false;
        s->m_irq_status |= ILLEGAL_CMD | CMD_FAILURE;
        qemu_log_mask(LOG_UNIMP,
                      "sm8250-geni-uart: illegal M_CMD opcode %u\n",
                      val >> CMD_OPCODE_SHIFT);
        geni_uart_refresh(s);
        return;
    }
    s->tx_need = s->tx_trans_len;
    s->tx_got = 0;
    s->tx_active = true;
    if (!s->tx_need) {
        geni_uart_tx_finish(s);
    } else {
        geni_uart_refresh(s);
    }
}

static void geni_uart_start_s_cmd(Sm8250GeniUartState *s,
                                  uint32_t val)
{
    uint32_t opcode = val >> CMD_OPCODE_SHIFT;

    s->s_cmd0 = val;
    switch (opcode) {
    case UART_START_READ:
        s->rx_active = true;
        geni_uart_refresh(s);
        break;
    case UART_STOP_READ:
    case UART_STOP_READ_ALT:
        s->rx_active = false;
        s->s_gp_length = geni_uart_rx_bytes(s);
        s->s_irq_status |= CMD_DONE;
        geni_uart_refresh(s);
        break;
    default:
        s->s_irq_status |= ILLEGAL_CMD | CMD_FAILURE;
        qemu_log_mask(LOG_UNIMP,
                      "sm8250-geni-uart: illegal S_CMD opcode %u\n",
                      opcode);
        geni_uart_refresh(s);
        break;
    }
}

static void geni_uart_tx_fifo_write(Sm8250GeniUartState *s,
                                    uint32_t val, unsigned size)
{
    uint8_t bytes[4];
    unsigned i, n;

    if (s->tx_active) {
        n = MIN(4u, s->tx_need - s->tx_got);
    } else {
        n = MIN(size, 4u); /* direct FIFO drive, see header */
    }
    for (i = 0; i < n; i++) {
        bytes[i] = (val >> (8 * i)) & 0xff;
    }
    if (n && qemu_chr_fe_backend_connected(&s->chr)) {
        qemu_chr_fe_write_all(&s->chr, bytes, n);
    }
    if (s->tx_active) {
        s->tx_got += n;
        if (s->tx_got >= s->tx_need) {
            geni_uart_tx_finish(s);
            return;
        }
    }
    geni_uart_refresh(s);
}

static uint32_t geni_uart_rx_fifo_read(Sm8250GeniUartState *s)
{
    uint32_t val = 0;
    unsigned i;

    for (i = 0; i < 4 && s->rx_pos < s->rx_total; i++) {
        val |= (uint32_t)s->rx_buf[s->rx_pos++] << (8 * i);
    }
    if (s->rx_pos == s->rx_total) {
        s->rx_pos = s->rx_total = 0;
        qemu_chr_fe_accept_input(&s->chr);
    }
    geni_uart_refresh(s);
    return val;
}

static uint32_t geni_uart_rx_fifo_status(Sm8250GeniUartState *s)
{
    uint32_t left = geni_uart_rx_bytes(s);
    uint32_t val = ((left + 3) / 4) & RX_FIFO_WC_MASK;

    if (left && left <= 4) {
        val |= RX_FIFO_LAST;
        val |= ((left - 1) & 3) << RX_FIFO_LAST_BYTE_VALID_SHIFT;
    }
    return val;
}

static uint64_t geni_uart_read(void *opaque, hwaddr offset,
                               unsigned size)
{
    Sm8250GeniUartState *s = opaque;

    if (offset >= SE_GENI_RX_FIFOn && offset < SE_GENI_RX_FIFOn + 0x80) {
        return geni_uart_rx_fifo_read(s);
    }
    switch (offset) {
    case SE_GENI_STATUS:
        return (s->tx_active ? SE_GENI_STATUS_M_CMD_ACTIVE : 0) |
               (s->rx_active ? SE_GENI_STATUS_S_CMD_ACTIVE : 0);
    case GENI_IF_DISABLE_RO:
        return 0; /* FIFO interface enabled */
    case GENI_FW_REVISION_RO:
        return 2u << 8; /* protocol UART, version 0 */
    case SE_UART_TX_TRANS_LEN:
        return s->tx_trans_len;
    case SE_UART_RX_TRANS_LEN:
        return s->rx_trans_len;
    case SE_GENI_DMA_MODE_EN:
        return s->dma_mode_en;
    case SE_GENI_M_CMD0:
        return s->m_cmd0;
    case SE_GENI_S_CMD0:
        return s->s_cmd0;
    case SE_GENI_M_CMD_CTRL_REG:
    case SE_GENI_S_CMD_CTRL_REG:
        return 0; /* abort/cancel/disable self-clear */
    case SE_GENI_M_IRQ_STATUS:
        geni_uart_refresh(s);
        return s->m_irq_status;
    case SE_GENI_M_IRQ_EN:
    case SE_GENI_M_IRQ_EN_SET:
    case SE_GENI_M_IRQ_EN_CLEAR:
        return s->m_irq_en;
    case SE_GENI_S_IRQ_STATUS:
        geni_uart_refresh(s);
        return s->s_irq_status;
    case SE_GENI_S_IRQ_EN:
    case SE_GENI_S_IRQ_EN_SET:
    case SE_GENI_S_IRQ_EN_CLEAR:
        return s->s_irq_en;
    case SE_GENI_TX_FIFO_STATUS:
        return 0; /* TX words consumed as written */
    case SE_GENI_RX_FIFO_STATUS:
        return geni_uart_rx_fifo_status(s);
    case SE_GENI_TX_WATERMARK_REG:
        return s->tx_watermark;
    case SE_GENI_RX_WATERMARK_REG:
        return s->rx_watermark;
    case SE_GENI_RX_RFR_WATERMARK_REG:
        return s->rx_rfr_watermark;
    case SE_GENI_M_GP_LENGTH:
        return s->gp_length;
    case SE_GENI_S_GP_LENGTH:
        return s->s_gp_length;
    case SE_IRQ_EN:
        return s->se_irq_en;
    case SE_HW_PARAM_0:
    case SE_HW_PARAM_1:
        /*
         * FIFO width 4 bytes (bits 29:24), depth 16 words
         * (bits 21:16).  Depth UNVERIFIED, same as I2C SE.
         */
        return (4u << 24) | (16u << 16);
    default:
        if (offset < SM8250_GENI_UART_MMIO_SIZE) {
            return s->spare[offset / 4];
        }
        return 0;
    }
}

static void geni_uart_write(void *opaque, hwaddr offset,
                            uint64_t val, unsigned size)
{
    Sm8250GeniUartState *s = opaque;
    uint32_t v = val;

    if (offset >= SE_GENI_TX_FIFOn && offset < SE_GENI_TX_FIFOn + 0x80) {
        geni_uart_tx_fifo_write(s, v, size);
        return;
    }
    switch (offset) {
    case SE_UART_TX_TRANS_LEN:
        s->tx_trans_len = v;
        break;
    case SE_UART_RX_TRANS_LEN:
        s->rx_trans_len = v;
        break;
    case SE_GENI_DMA_MODE_EN:
        s->dma_mode_en = v & 1;
        if (s->dma_mode_en) {
            qemu_log_mask(LOG_UNIMP,
                          "sm8250-geni-uart: DMA mode selected, "
                          "only FIFO mode modelled\n");
        }
        break;
    case SE_GENI_M_CMD0:
        geni_uart_start_tx(s, v);
        break;
    case SE_GENI_S_CMD0:
        geni_uart_start_s_cmd(s, v);
        break;
    case SE_GENI_M_CMD_CTRL_REG:
        if (s->tx_active && (v & GENI_CMD_CANCEL)) {
            s->tx_active = false;
            s->m_irq_status |= CMD_CANCEL;
        }
        if (s->tx_active && (v & GENI_CMD_ABORT)) {
            s->tx_active = false;
            s->m_irq_status |= CMD_ABORT;
        }
        geni_uart_refresh(s);
        break;
    case SE_GENI_S_CMD_CTRL_REG:
        if (s->rx_active && (v & GENI_CMD_CANCEL)) {
            s->rx_active = false;
            s->s_irq_status |= CMD_CANCEL;
        }
        if (s->rx_active && (v & GENI_CMD_ABORT)) {
            s->rx_active = false;
            s->s_irq_status |= CMD_ABORT;
        }
        geni_uart_refresh(s);
        break;
    case SE_GENI_M_IRQ_EN:
        s->m_irq_en = v;
        geni_uart_update_irq(s);
        break;
    case SE_GENI_M_IRQ_EN_SET:
        s->m_irq_en |= v;
        geni_uart_update_irq(s);
        break;
    case SE_GENI_M_IRQ_EN_CLEAR:
        s->m_irq_en &= ~v;
        geni_uart_update_irq(s);
        break;
    case SE_GENI_M_IRQ_CLEAR:
        s->m_irq_status &= ~v;
        geni_uart_refresh(s);
        break;
    case SE_GENI_S_IRQ_EN:
        s->s_irq_en = v;
        geni_uart_update_irq(s);
        break;
    case SE_GENI_S_IRQ_EN_SET:
        s->s_irq_en |= v;
        geni_uart_update_irq(s);
        break;
    case SE_GENI_S_IRQ_EN_CLEAR:
        s->s_irq_en &= ~v;
        geni_uart_update_irq(s);
        break;
    case SE_GENI_S_IRQ_CLEAR:
        s->s_irq_status &= ~v;
        geni_uart_refresh(s);
        break;
    case SE_GENI_TX_WATERMARK_REG:
        s->tx_watermark = v & WATERMARK_MASK;
        geni_uart_refresh(s);
        break;
    case SE_GENI_RX_WATERMARK_REG:
        s->rx_watermark = v & WATERMARK_MASK;
        geni_uart_refresh(s);
        break;
    case SE_GENI_RX_RFR_WATERMARK_REG:
        s->rx_rfr_watermark = v & WATERMARK_MASK;
        break;
    case SE_IRQ_EN:
        s->se_irq_en = v;
        geni_uart_update_irq(s);
        break;
    case SE_GENI_STATUS:
    case GENI_IF_DISABLE_RO:
    case GENI_FW_REVISION_RO:
    case SE_GENI_M_IRQ_STATUS:
    case SE_GENI_S_IRQ_STATUS:
    case SE_GENI_TX_FIFO_STATUS:
    case SE_GENI_RX_FIFO_STATUS:
    case SE_GENI_M_GP_LENGTH:
    case SE_GENI_S_GP_LENGTH:
    case SE_HW_PARAM_0:
    case SE_HW_PARAM_1:
        break; /* read-only */
    default:
        if (offset < SM8250_GENI_UART_MMIO_SIZE) {
            s->spare[offset / 4] = v;
        }
        break;
    }
}

static const MemoryRegionOps geni_uart_ops = {
    .read = geni_uart_read,
    .write = geni_uart_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .impl = { .min_access_size = 1, .max_access_size = 4 },
    .valid = { .min_access_size = 1, .max_access_size = 4 },
};

static void geni_uart_reset_hold(Object *obj, ResetType type)
{
    Sm8250GeniUartState *s = SM8250_GENI_UART(obj);

    memset(s->spare, 0, sizeof(s->spare));
    s->m_cmd0 = s->s_cmd0 = 0;
    s->m_irq_status = s->m_irq_en = 0;
    s->s_irq_status = s->s_irq_en = 0;
    /*
     * Summary enables default on (UNVERIFIED reset value, as
     * in the I2C model) so a driver that only programs
     * M/S_IRQ_EN still gets its IRQ; guest can clear SE_IRQ_EN.
     */
    s->se_irq_en = SE_IRQ_DMA_RX_EN | SE_IRQ_DMA_TX_EN |
                   SE_IRQ_GENI_M_EN | SE_IRQ_GENI_S_EN;
    s->dma_mode_en = 0;
    s->tx_trans_len = s->rx_trans_len = 0;
    s->tx_watermark = s->rx_watermark = s->rx_rfr_watermark = 0;
    s->gp_length = s->s_gp_length = 0;
    s->tx_active = s->rx_active = false;
    s->tx_need = s->tx_got = 0;
    s->rx_pos = s->rx_total = 0;
    geni_uart_update_irq(s);
}

static void geni_uart_realize(DeviceState *dev, Error **errp)
{
    Sm8250GeniUartState *s = SM8250_GENI_UART(dev);

    qemu_chr_fe_set_handlers(&s->chr, geni_uart_can_receive,
                             geni_uart_receive, NULL, NULL, s,
                             NULL, true);
}

static void geni_uart_init(Object *obj)
{
    Sm8250GeniUartState *s = SM8250_GENI_UART(obj);
    SysBusDevice *sbd = SYS_BUS_DEVICE(obj);

    memory_region_init_io(&s->iomem, obj, &geni_uart_ops, s,
                          TYPE_SM8250_GENI_UART,
                          SM8250_GENI_UART_MMIO_SIZE);
    sysbus_init_mmio(sbd, &s->iomem);
    sysbus_init_irq(sbd, &s->irq);
}

static const Property geni_uart_props[] = {
    DEFINE_PROP_CHR("chardev", Sm8250GeniUartState, chr),
};

static const VMStateDescription vmstate_geni_uart = {
    .name = TYPE_SM8250_GENI_UART,
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32_ARRAY(spare, Sm8250GeniUartState,
                             SM8250_GENI_UART_MMIO_SIZE / 4),
        VMSTATE_UINT32(m_cmd0, Sm8250GeniUartState),
        VMSTATE_UINT32(s_cmd0, Sm8250GeniUartState),
        VMSTATE_UINT32(m_irq_status, Sm8250GeniUartState),
        VMSTATE_UINT32(m_irq_en, Sm8250GeniUartState),
        VMSTATE_UINT32(s_irq_status, Sm8250GeniUartState),
        VMSTATE_UINT32(s_irq_en, Sm8250GeniUartState),
        VMSTATE_UINT32(se_irq_en, Sm8250GeniUartState),
        VMSTATE_UINT32(dma_mode_en, Sm8250GeniUartState),
        VMSTATE_UINT32(tx_trans_len, Sm8250GeniUartState),
        VMSTATE_UINT32(rx_trans_len, Sm8250GeniUartState),
        VMSTATE_UINT32(tx_watermark, Sm8250GeniUartState),
        VMSTATE_UINT32(rx_watermark, Sm8250GeniUartState),
        VMSTATE_UINT32(rx_rfr_watermark, Sm8250GeniUartState),
        VMSTATE_UINT32(gp_length, Sm8250GeniUartState),
        VMSTATE_UINT32(s_gp_length, Sm8250GeniUartState),
        VMSTATE_BOOL(tx_active, Sm8250GeniUartState),
        VMSTATE_UINT32(tx_need, Sm8250GeniUartState),
        VMSTATE_UINT32(tx_got, Sm8250GeniUartState),
        VMSTATE_BOOL(rx_active, Sm8250GeniUartState),
        VMSTATE_UINT8_ARRAY(rx_buf, Sm8250GeniUartState,
                            GENI_UART_RX_MAX_BYTES),
        VMSTATE_UINT32(rx_pos, Sm8250GeniUartState),
        VMSTATE_UINT32(rx_total, Sm8250GeniUartState),
        VMSTATE_END_OF_LIST()
    }
};

static void geni_uart_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    ResettableClass *rc = RESETTABLE_CLASS(klass);

    dc->realize = geni_uart_realize;
    dc->vmsd = &vmstate_geni_uart;
    dc->desc = "Qualcomm GENI UART SE (r8q console)";
    device_class_set_props(dc, geni_uart_props);
    rc->phases.hold = geni_uart_reset_hold;
}

static const TypeInfo geni_uart_types[] = {
    {
        .name = TYPE_SM8250_GENI_UART,
        .parent = TYPE_SYS_BUS_DEVICE,
        .instance_size = sizeof(Sm8250GeniUartState),
        .instance_init = geni_uart_init,
        .class_init = geni_uart_class_init,
    },
};

DEFINE_TYPES(geni_uart_types)
