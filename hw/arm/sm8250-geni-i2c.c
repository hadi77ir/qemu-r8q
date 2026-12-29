/*
 * Qualcomm GENI Serial Engine, I2C master FIFO mode, with a
 * MAX77705 companion PMIC slave presenting VBUS attached.
 * See include/hw/arm/sm8250-geni-i2c.h for wiring.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * Register sources (clean-room, mainline only):
 *  - GENI SE common + I2C: drivers/i2c/busses/i2c-qcom-geni.c
 *    and include/linux/qcom-geni-se.h (offsets, M_CMD opcode /
 *    parameter encoding, IRQ bits, FIFO packing little-endian
 *    per word, GP_IRQ_1 = NACK with SE_GENI_M_GP_LENGTH 0 for
 *    address NACK).  Summary SE_IRQ_EN/SE_GSI_EVENT_EN from
 *    drivers/soc/qcom/qcom-geni-se.c.
 *  - MAX77705: include/linux/mfd/max77705-private.h (PMIC,
 *    charger, LED register offsets, INTSRC source bits, PMICREV
 *    PASS fields) via the mainline MFD/charger series.
 *    CHG_INT_OK/CHG_DETAILS_00 bit meanings are INFERRED from
 *    the sibling MAX77759 charger driver and are consistent
 *    with an observed Samsung full/VBUS register dump
 *    (INT_OK 0xdf, DETAILS_00 0xe0, DETAILS_01 0x38,
 *    DETAILS_02 0x00, DTLS_03 0xff, CNFG_00..12 as seeded);
 *    those seeds are observed configured state, not proven
 *    reset defaults.  PMICID1/PMICREV: stock
 *    max77705_i2c_probe reads regs 0/1 and accepts ID 0x05
 *    (rev&7==3 -> pass3, rev&7==4 -> pass4) or ID 0x15
 *    (rev&7==2 -> pass5), else probe fails -19 before any
 *    MFD cell registers (run140: ID 0, psy never appears).
 *    Seed the coherent ID 0x05 + PASS3 pair; which pass
 *    r8q silicon is remains unverified.
 *
 * Execution is synchronous: M_CMD0 latches the command, TX
 * FIFO words are consumed as written (TX watermark IRQ while
 * bytes are owed), RX FIFO words are produced for READ /
 * WRITE_READ and CMD_DONE latches once the guest has drained
 * the last RX word (or the last TX byte for WRITE).  Unknown
 * slave addresses NACK (GP_IRQ_1 + CMD_FAILURE, GP_LENGTH 0),
 * never a faked ACK.  DMA/GPI mode is not modelled: DMA_MODE_EN
 * is stored and logged, FIFO transfers still work; if the
 * stock driver selects DMA the composed boot will show it.
 * Unmodelled GENI offsets are stored; unmodelled MAX77705
 * registers are stored.  Status/detail/INT_OK registers are
 * read-only so the guest cannot erase VBUS-present truth;
 * INTSRC/SYSTEM_INT/CHG_INT are write-1-to-clear (assumed,
 * mainline regmap-irq style).
 */
#include "qemu/osdep.h"
#include "qapi/error.h"
#include "qemu/log.h"
#include "qemu/error-report.h"
#include "qemu/module.h"
#include "hw/core/sysbus.h"
#include "hw/core/qdev-properties.h"
#include "hw/core/irq.h"
#include "migration/vmstate.h"
#include "hw/arm/sm8250-geni-i2c.h"
#include "hw/quirks.h"

/* GENI SE common registers (qcom-geni-se.h) */
#define GENI_FORCE_DEFAULT_REG   0x020
#define SE_GENI_STATUS           0x040
#define GENI_SER_M_CLK_CFG       0x048
#define GENI_SER_S_CLK_CFG       0x04c
#define GENI_IF_DISABLE_RO       0x064
#define GENI_FW_REVISION_RO      0x068
#define SE_GENI_CLK_SEL          0x07c
#define SE_I2C_TX_TRANS_LEN      0x26c
#define SE_I2C_RX_TRANS_LEN      0x270
#define SE_I2C_SCL_COUNTERS      0x278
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
#define SE_GENI_IOS              0x908
#define SE_GENI_M_GP_LENGTH      0x910
#define SE_GENI_S_GP_LENGTH      0x914
#define SE_GSI_EVENT_EN          0xe18
#define SE_IRQ_EN                0xe1c
#define SE_HW_PARAM_0            0xe24
#define SE_HW_PARAM_1            0xe28

#define SE_GENI_STATUS_M_CMD_ACTIVE (1u << 0)
#define RX_FIFO_LAST                (1u << 31)
#define RX_FIFO_LAST_BYTE_VALID_SHIFT 28
#define RX_FIFO_WC_MASK             0x01ffffffu
#define TX_FIFO_WC_MASK             0x0fffffffu
#define WATERMARK_MASK              0x3fu

/* Summary IRQ enables (qcom-geni-se.c) */
#define SE_IRQ_DMA_RX_EN (1u << 0)
#define SE_IRQ_DMA_TX_EN (1u << 1)
#define SE_IRQ_GENI_M_EN (1u << 2)
#define SE_IRQ_GENI_S_EN (1u << 3)

/* Master IRQ status/enable bits (qcom-geni-se.h) */
#define M_CMD_DONE        (1u << 0)
#define M_CMD_OVERRUN     (1u << 1)
#define M_ILLEGAL_CMD     (1u << 2)
#define M_CMD_FAILURE     (1u << 3)
#define M_CMD_CANCEL      (1u << 4)
#define M_CMD_ABORT       (1u << 5)
#define M_GP_IRQ_1        (1u << 10) /* I2C NACK */
#define M_GP_IRQ_3        (1u << 12) /* bus protocol error */
#define M_GP_IRQ_4        (1u << 13) /* arbitration lost */
#define M_RX_FIFO_WATERMARK (1u << 26)
#define M_RX_FIFO_LAST      (1u << 27)
#define M_TX_FIFO_WATERMARK (1u << 30)

/* M_CMD0 encoding (i2c-qcom-geni.c) */
#define M_CMD_OPCODE_SHIFT 27
#define M_CMD_PARAMS_MASK  0x07ffffffu
#define I2C_OP_WRITE       1
#define I2C_OP_READ        2
#define I2C_OP_WRITE_READ  3
#define I2C_OP_ADDR_ONLY   4
#define I2C_OP_BUS_CLEAR   6
#define I2C_OP_STOP_ON_BUS 7
#define I2C_PARAM_STOP_STRETCH    (1u << 2) /* i2c-qcom-geni */
#define I2C_PARAM_IGNORE_ADD_NACK (1u << 6)
#define I2C_SLV_ADDR_SHIFT 9
#define I2C_SLV_ADDR_MASK  (0x7fu << I2C_SLV_ADDR_SHIFT)

/* M_CMD_CTRL bits */
#define M_GENI_DISABLE    (1u << 0)
#define M_GENI_CMD_ABORT  (1u << 1)
#define M_GENI_CMD_CANCEL (1u << 2)

/* MAX77705 slaves */
#define MAX77705_PMIC_ADDR 0x66
#define MAX77705_FG_ADDR   0x36 /* inferred, see header */
#define MAX77705_MUIC_ADDR 0x25 /* 8-bit 0x4a, run115 trace */
#define MAX77705_CHG_ADDR  0x69 /* 8-bit 0xd2, run115 trace */

/* MAX77705 PMIC registers (max77705-private.h) */
#define MAX77705_PMICID1       0x00
#define MAX77705_PMICREV       0x01
#define MAX77705_MAINCTRL1     0x02
#define MAX77705_INTSRC        0x22
#define MAX77705_INTSRC_MASK   0x23
#define MAX77705_SYSTEM_INT    0x24
#define MAX77705_SYSTEM_INT_MASK 0x26
#define MAX77705_SW_RESET      0x50
#define MAX77705_USBC_RESET    0x51
#define MAX77705_SRC_IRQ_CHG   (1u << 0)
#define MAX77705_SRC_IRQ_TOP   (1u << 1)
#define MAX77705_SRC_IRQ_FG    (1u << 2)
#define MAX77705_SRC_IRQ_USBC  (1u << 3)
#define MAX77705_PASS3         3 /* PMICREV revision field */

/* MAX77705 charger registers, base 0xb0 (max77705-private.h) */
#define MAX77705_CHG_INT       0xb0
#define MAX77705_CHG_INT_MASK  0xb1
#define MAX77705_CHG_INT_OK    0xb2
#define MAX77705_CHG_DETAILS_00 0xb3
#define MAX77705_CHG_DETAILS_01 0xb4
#define MAX77705_CHG_DETAILS_02 0xb5
#define MAX77705_CHG_DTLS_03   0xb6
#define MAX77705_CHG_CNFG_00   0xb7

/* Fuel-gauge registers (MAX17042 family, 16-bit) */
#define MAX17042_STATUS   0x00
#define MAX17042_SOCREP   0x06
#define MAX17042_TEMPERATURE 0x08
#define MAX17042_VCELL    0x09
#define MAX17042_SOCAV    0x0e

/* Bounded IRQ/cmd/FIFO trace, quirk geni-irq-trace. */
static unsigned geni_irq_trace_n;

static bool geni_irq_trace(void)
{
    return quirks_enabled("geni-irq-trace") &&
           geni_irq_trace_n < 3000;
}

static void geni_i2c_update_irq(Sm8250GeniI2cState *s)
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

static uint32_t geni_i2c_rx_words(Sm8250GeniI2cState *s)
{
    uint32_t left = s->rx_total - s->rx_pos;

    return (left + 3) / 4;
}

/*
 * Watermark status bits are level-like: they reflect FIFO
 * state, so they re-latch after M_IRQ_CLEAR while the
 * condition holds, matching the driver flow (fill/drain in
 * the IRQ handler, then clear).
 */
static void geni_i2c_refresh_watermarks(Sm8250GeniI2cState *s)
{
    if (s->cmd_active && s->tx_got < s->tx_need &&
        s->tx_watermark) {
        s->m_irq_status |= M_TX_FIFO_WATERMARK;
    } else {
        s->m_irq_status &= ~M_TX_FIFO_WATERMARK;
    }
    if (s->rx_pos < s->rx_total) {
        uint32_t words = geni_i2c_rx_words(s);

        /*
         * Watermark is a threshold, not last-word: run123
         * trace, 2-byte RX with watermark 15 latched both
         * RX_WATERMARK and RX_LAST, handler cleared without
         * draining (FIFO wc below watermark) and the level
         * re-asserted forever (geni_i2c_irq storm, freeze
         * t=31.3).  RX_LAST alone covers the final word.
         */
        if (s->rx_watermark && words >= s->rx_watermark) {
            s->m_irq_status |= M_RX_FIFO_WATERMARK;
        } else {
            s->m_irq_status &= ~M_RX_FIFO_WATERMARK;
        }
        /*
         * RX_LAST is edge-latched at RX-ready (start_rx),
         * never re-latched here: run126 handler cleared
         * CMD_DONE|RX_LAST without draining and the level
         * re-asserted forever.  Refresh only clears it
         * once drained (below).
         */
    } else {
        s->m_irq_status &= ~(M_RX_FIFO_WATERMARK | M_RX_FIFO_LAST);
    }
    geni_i2c_update_irq(s);
}

/* ---- MAX77705 slave register files ---- */

static bool max77705_pmic_readonly(uint8_t reg)
{
    return reg == MAX77705_PMICID1 || reg == MAX77705_PMICREV ||
           reg == MAX77705_CHG_INT_OK ||
           (reg >= MAX77705_CHG_DETAILS_00 &&
            reg <= MAX77705_CHG_DTLS_03);
}

static bool max77705_pmic_w1c(uint8_t reg)
{
    return reg == MAX77705_INTSRC ||
           reg == MAX77705_SYSTEM_INT ||
           reg == MAX77705_CHG_INT;
}

static void max77705_update_int(Sm8250GeniI2cState *s)
{
    bool asserted = s->pmic_regs[MAX77705_INTSRC] &
                    ~s->pmic_regs[MAX77705_INTSRC_MASK];

    if (s->max77705_int_n) {
        qemu_set_irq(s->max77705_int_n, !asserted);
    }
}

/* INTSRC.USBC tracks pending nested UIC/CC/PD/VDM ints
 * (Samsung guest never W1C-acks INTSRC; sub-ints are
 * read-clear, so the source must drain with them). */
static void max77705_sync_intsrc(Sm8250GeniI2cState *s)
{
    if (s->muic_regs[0x02] || s->muic_regs[0x03] ||
        s->muic_regs[0x04] || s->muic_regs[0x05]) {
        s->pmic_regs[MAX77705_INTSRC] |= MAX77705_SRC_IRQ_USBC;
    } else {
        s->pmic_regs[MAX77705_INTSRC] &= ~MAX77705_SRC_IRQ_USBC;
    }
    max77705_update_int(s);
}

static void max77705_muic_seed(Sm8250GeniI2cState *s);

static void max77705_cable_attach(void *opaque, int n, int level)
{
    Sm8250GeniI2cState *s = opaque;
    bool attached = level != 0;

    if (s->slave_set != GENI_I2C_SLAVES_MAX77705) {
        return; /* cable truth is an SE0/MAX77705 surface */
    }

    if (attached == s->vbus_present) {
        return;
    }
    /* One cable truth: the usb-peer ATTACH drives VBUS/CC
     * status and the latched USBC/CHG interrupt sources the
     * guest Type-C manager reads; no static VBUS claim. */
    s->vbus_present = attached;
    max77705_muic_seed(s);
    /* Nested ints (Samsung max77705.h): UIC VBUSDetI|
     * CHGTypI, CC CCPinStatI|CCIStatI|CCStatI, PD
     * DataRole (attach only; detach DataRole unverified).
     * Without these the irq thread bulk-reads zeros and
     * ATTACH_UFP never fires (run167 cable_type=0). */
    s->muic_regs[0x02] |= 0x22;
    s->muic_regs[0x03] |= 0x0d;
    if (attached) {
        s->muic_regs[0x04] |= 0x20;
        s->pmic_regs[MAX77705_INTSRC] |= MAX77705_SRC_IRQ_CHG;
        s->chg_regs[MAX77705_CHG_INT] |=
            (1u << 6) | (1u << 4) | (1u << 2);
        s->pmic_regs[MAX77705_CHG_INT] =
            s->chg_regs[MAX77705_CHG_INT];
    }
    error_report("sm8250-geni-i2c: cable %s, VBUS %s",
                 attached ? "attached" : "detached",
                 attached ? "present" : "absent");
    max77705_sync_intsrc(s);
}

static void max77705_muic_seed(Sm8250GeniI2cState *s)
{
    /* UIC_FW_REV/MINOR = PASS3 embedded header (0x29/0x00):
     * Samsung max77705_usbc_fw_update then takes the
     * "Don't need to update!" exit; 0x01 entered secure
     * flashing and blocked MFD probe before cells. */
    s->muic_regs[0x01] = 0x29;
    s->muic_regs[0x09] = 0x00;
    s->muic_regs[0x06] = s->vbus_present ? 0x27 : 0x07;
    s->muic_regs[0x07] = 0x00; /* SYSMsg none */
    s->muic_regs[0x08] = s->vbus_present ? 0x81 : 0x00;
    /* CC_STATUS0: CC1|CCI_500mA|cc_SINK attached (pin/
     * current peer-dependent, labelled), no-conn detached.
     * ccstat + datarole handlers gate on cc_SINK. */
    s->muic_regs[0x0a] = s->vbus_present ? 0x51 : 0x00;
    s->muic_regs[0x0b] = 0x00;
    s->muic_regs[0x0c] = 0x00;
    s->muic_regs[0x0d] = 0x00; /* PD DataRole=UFP */
}

static int geni_i2c_post_load(void *opaque, int version_id)
{
    Sm8250GeniI2cState *s = opaque;

    if (s->slave_set == GENI_I2C_SLAVES_MAX77705 &&
        quirks_enabled("max77705-muic-charger")) {
        /* Resume-only: MUIC status over restored regs. */
        max77705_muic_seed(s);
    }
    /* Snapshot regfiles predate the PMICID1 seed (run141:
     * restored ID 0, stock probe still failed -19).  ID/REV
     * are read-only silicon identity, re-apply on resume. */
    if (s->slave_set == GENI_I2C_SLAVES_MAX77705) {
        s->pmic_regs[MAX77705_PMICID1] = 0x05;
        s->pmic_regs[MAX77705_PMICREV] = MAX77705_PASS3;
    }
    if (quirks_enabled("snapshot-compat") && s->cmd_active) {
        /*
         * Run124: composed119 snapshot carries an ABL-era
         * active command (got=1 need=1 rx 2 bytes undrained,
         * RX_WATERMARK|RX_LAST latched) from before the
         * identity/MUIC quirks existed.  On resume the kernel
         * driver enables IRQs with no current message, clears
         * RX_LAST without draining, and the level re-latches
         * forever (IRQ storm, freeze t=31.3).  A fresh capture
         * with the quirks completes ABL transfers, so this
         * stale state is a snapshot-compat artefact: drop the
         * restored command, keep slave regfiles.
         */
        error_report("sm8250-geni-i2c: post_load dropping "
                     "stale snapshot command addr=0x%02x op=%u "
                     "rx %u/%u status=0x%x",
                     s->cmd_addr, s->cmd_opcode, s->rx_pos,
                     s->rx_total, s->m_irq_status);
        s->cmd_active = false;
        s->rx_total = 0;
        s->rx_pos = 0;
        s->tx_need = 0;
        s->tx_got = 0;
        s->m_irq_status &= ~(M_RX_FIFO_WATERMARK |
                             M_RX_FIFO_LAST | M_TX_FIFO_WATERMARK);
        geni_i2c_update_irq(s);
    }
    if (s->slave_set == GENI_I2C_SLAVES_MAX77705) {
        max77705_update_int(s);
    }
    return 0;
}

static void max77705_seed(Sm8250GeniI2cState *s)
{
    /*
     * Observed Samsung configured/full/VBUS charger dump
     * (CHG_INT_MASK..CHG_CNFG_12); see file header.  Not
     * proven reset defaults.
     */
    static const uint8_t chg_seed[] = {
        0x32, 0xdf, 0xe0, 0x38, 0x00, 0xff, 0x14, 0x38,
        0x7f, 0x9f, 0x16, 0x6f, 0xec, 0x34, 0x02, 0xc1,
        0x10, 0x00, 0x68,
    };
    unsigned i;

    memset(s->pmic_regs, 0, sizeof(s->pmic_regs));
    memset(s->chg_regs, 0, sizeof(s->chg_regs));
    s->pmic_regs[MAX77705_PMICID1] = 0x05;
    s->pmic_regs[MAX77705_PMICREV] = MAX77705_PASS3;
    s->pmic_regs[MAX77705_INTSRC_MASK] = 0xff;
    s->pmic_regs[MAX77705_SYSTEM_INT_MASK] = 0xff;
    if (s->vbus_present) {
        /* Cable already attached at boot: latched sources. */
        s->pmic_regs[MAX77705_INTSRC] =
            MAX77705_SRC_IRQ_CHG | MAX77705_SRC_IRQ_USBC;
        /*
         * CHG_INT change flags mirroring INT_OK positions
         * (CHGIN/CHG/INLIM): INFERRED from MAX77759.
         */
        s->pmic_regs[MAX77705_CHG_INT] =
            (1u << 6) | (1u << 4) | (1u << 2);
        for (i = 0; i < ARRAY_SIZE(chg_seed); i++) {
            s->pmic_regs[MAX77705_CHG_INT_MASK + i] = chg_seed[i];
            s->chg_regs[MAX77705_CHG_INT_MASK + i] = chg_seed[i];
        }
        s->chg_regs[MAX77705_CHG_INT] =
            s->pmic_regs[MAX77705_CHG_INT];
    } else {
        s->pmic_regs[MAX77705_CHG_INT_MASK] = 0xff;
        s->chg_regs[MAX77705_CHG_INT_MASK] = 0xff;
    }
    s->pmic_ptr = 0;

    /*
     * Fuel gauge: full battery, model-defined seeds
     * (SOCREP 100.00%, VCELL ~4.36 V, 25 C), consistent
     * with the charger-full dump above.
     */
    memset(s->fg_regs, 0, sizeof(s->fg_regs));
    s->fg_regs[MAX17042_SOCREP] = 0x6400;
    s->fg_regs[MAX17042_SOCAV] = 0x6400;
    s->fg_regs[MAX17042_VCELL] = 0xda00;
    s->fg_regs[MAX17042_TEMPERATURE] = 0x1900;
    s->fg_ptr = 0;
    s->fg_lo_phase = false;
    memset(s->muic_regs, 0, sizeof(s->muic_regs));
    /*
     * MUIC/USBC status (Samsung ccic max77705.h/muic.h):
     * 0x01 UIC_FW_REV, 0x02 UIC_INT, 0x06 USBC_STATUS1
     * ([7:4] VBADC, [2:0] UIADC, 7=OPEN), 0x07
     * USBC_STATUS2 SYSMSG (0x05 BOOT_POR), 0x08
     * BC_STATUS (b7 VBUSDet, [1:0] ChgTyp 1=SDP),
     * 0x0b CC_STATUS1 CCStat.  Zero seed decodes as
     * UIADC=GND + FW dead, which ABL polls forever
     * (run117 regs 1/2).  FW_REV 0x29 = PASS3 embedded
     * header, matching PMICID1 PASS3 seed.  SYSMsgI/BOOT_POR
     * timing unverified: present steady state only.
     */
    max77705_muic_seed(s);
    /* INT mask INIT (Samsung): UIC/CC/PD/VDM.  Guest
     * rewrites these; cable/post-load seed must not. */
    s->muic_regs[0x0e] = 0x04;
    s->muic_regs[0x0f] = 0x20;
    s->muic_regs[0x10] = 0x00;
    s->muic_regs[0x11] = 0xf0;
    if (s->vbus_present) {
        s->muic_regs[0x02] |= 0x22;
        s->muic_regs[0x03] |= 0x0d;
        s->muic_regs[0x04] |= 0x20;
    }
    s->muic_ptr = 0;
    s->chg_ptr = 0;
    max77705_update_int(s);
}

static void max77705_pmic_write(Sm8250GeniI2cState *s,
                                const uint8_t *buf, uint32_t len)
{
    uint32_t i;

    if (!len) {
        return;
    }
    s->pmic_ptr = buf[0];
    for (i = 1; i < len; i++) {
        uint8_t reg = s->pmic_ptr;

        if (max77705_pmic_w1c(reg)) {
            s->pmic_regs[reg] &= ~buf[i];
        } else if (!max77705_pmic_readonly(reg)) {
            s->pmic_regs[reg] = buf[i];
        }
        s->pmic_ptr++;
    }
    max77705_update_int(s);
}

static void max77705_pmic_read(Sm8250GeniI2cState *s,
                               uint8_t *buf, uint32_t len)
{
    uint32_t i;

    for (i = 0; i < len; i++) {
        buf[i] = s->pmic_regs[s->pmic_ptr++];
    }
}

static void max77705_fg_write(Sm8250GeniI2cState *s,
                              const uint8_t *buf, uint32_t len)
{
    uint32_t i;

    if (!len) {
        return;
    }
    s->fg_ptr = buf[0];
    s->fg_lo_phase = false;
    for (i = 1; i < len; i++) {
        if (!s->fg_lo_phase) {
            s->fg_regs[s->fg_ptr] =
                (s->fg_regs[s->fg_ptr] & 0x00ff) | (buf[i] << 8);
            s->fg_lo_phase = true;
        } else {
            s->fg_regs[s->fg_ptr] =
                (s->fg_regs[s->fg_ptr] & 0xff00) | buf[i];
            s->fg_lo_phase = false;
            s->fg_ptr++;
        }
    }
}

static void max77705_fg_read(Sm8250GeniI2cState *s,
                             uint8_t *buf, uint32_t len)
{
    uint32_t i;

    for (i = 0; i < len; i++) {
        if (!s->fg_lo_phase) {
            buf[i] = s->fg_regs[s->fg_ptr] >> 8;
            s->fg_lo_phase = true;
        } else {
            buf[i] = s->fg_regs[s->fg_ptr] & 0xff;
            s->fg_lo_phase = false;
            s->fg_ptr++;
        }
    }
}

static void max77705_regfile_write(uint8_t *regs, uint8_t *ptr,
                                   const uint8_t *buf, uint32_t len)
{
    uint32_t i;

    if (!len) {
        return;
    }
    *ptr = buf[0];
    for (i = 1; i < len; i++) {
        regs[(*ptr)++] = buf[i];
    }
}

static void max77705_regfile_read(uint8_t *regs, uint8_t *ptr,
                                  uint8_t *buf, uint32_t len)
{
    uint32_t i;

    for (i = 0; i < len; i++) {
        buf[i] = regs[(*ptr)++];
    }
}

static void max77705_muic_write(Sm8250GeniI2cState *s,
                                const uint8_t *buf, uint32_t len)
{
    uint32_t i;

    if (!len) {
        return;
    }
    s->muic_ptr = buf[0];
    for (i = 1; i < len; i++) {
        uint8_t reg = s->muic_ptr++;

        s->muic_regs[reg] = buf[i];
        if (reg == 0x41) {
            /* AP opcode END: FW completes, response echoes
             * opcode at AP_DATAIN0 (0x51), APCmdResI +
             * INTSRC.USBC latch.  Payload beyond echo is
             * per-opcode unverified, left as stored/zero. */
            s->muic_regs[0x51] = s->muic_regs[0x21];
            s->muic_regs[0x02] |= 0x80;
        }
    }
    max77705_sync_intsrc(s);
}

static void max77705_muic_read(Sm8250GeniI2cState *s,
                               uint8_t *buf, uint32_t len)
{
    uint32_t i;

    for (i = 0; i < len; i++) {
        uint8_t reg = s->muic_ptr++;

        buf[i] = s->muic_regs[reg];
        if (reg >= 0x02 && reg <= 0x05) {
            s->muic_regs[reg] = 0; /* nested ints read-clear */
        }
    }
    max77705_sync_intsrc(s);
}

/* ---- Slave-set dispatch (stage 217) ----
 * SE0 MAX77705 behaviour is unchanged: same known set,
 * same write/read bodies, reached through the ops table.
 * Touch sets serve SE5: NACK both dual-source addresses,
 * or ACK-id exactly one controller.  Chip-id bytes are
 * driver-source evidence only (Samsung kernel tree,
 * lineage-22.2 pin, drift vs HYJ1 labelled):
 *  - STM fts5cu56a: FTS_READ_DEVICE_ID 0x22 read 5,
 *    val[2]=FTS_ID0 0x48, val[3]=FTS_ID1 0x36 (val[0/1]
 *    chars unverified, zero); hw-id write
 *    {0xfa,0x20,0,0,0} read 8, val[0]=FTS_ID1,
 *    val[1]=FTS_ID0, rest zero/unverified.
 *  - Zinitix zt7650: ic_version_check reads vendor-id
 *    reg 0x001c (2B LE addr), minor-fw 0x0121,
 *    chip-revision 0x0011 (8B); no value check, only
 *    transfer success gates probe, so ACK + zero bytes
 *    (values unverified) moves the probe stop truthfully
 *    to the next stage.  No input device is claimed.
 */
#define TSP_ZINITIX_ADDR 0x20
#define TSP_STM_ADDR     0x49
#define FTS_READ_DEVICE_ID 0x22
#define FTS_ID0 0x48
#define FTS_ID1 0x36

typedef struct GeniI2cSlaveOps {
    bool (*known)(Sm8250GeniI2cState *s, uint32_t addr);
    void (*write)(Sm8250GeniI2cState *s, uint32_t addr,
                  const uint8_t *buf, uint32_t len);
    void (*read)(Sm8250GeniI2cState *s, uint32_t addr,
                 uint8_t *buf, uint32_t len);
} GeniI2cSlaveOps;

static bool max77705_slave_known(Sm8250GeniI2cState *s,
                                 uint32_t addr)
{
    if (addr == MAX77705_PMIC_ADDR || addr == MAX77705_FG_ADDR) {
        return true;
    }
    return quirks_enabled("max77705-muic-charger") &&
           (addr == MAX77705_MUIC_ADDR || addr == MAX77705_CHG_ADDR);
}

static void max77705_slave_write(Sm8250GeniI2cState *s,
                                 uint32_t addr,
                                 const uint8_t *buf, uint32_t len)
{
    if (addr == MAX77705_PMIC_ADDR) {
        max77705_pmic_write(s, buf, len);
    } else if (addr == MAX77705_FG_ADDR) {
        max77705_fg_write(s, buf, len);
    } else if (addr == MAX77705_MUIC_ADDR) {
        max77705_muic_write(s, buf, len);
    } else if (addr == MAX77705_CHG_ADDR) {
        max77705_regfile_write(s->chg_regs, &s->chg_ptr, buf, len);
    }
    /* Unknown address with IGNORE_ADD_NACK: bytes discarded. */
}

static void max77705_slave_read(Sm8250GeniI2cState *s,
                                uint32_t addr,
                                uint8_t *buf, uint32_t len)
{
    if (addr == MAX77705_PMIC_ADDR) {
        max77705_pmic_read(s, buf, len);
    } else if (addr == MAX77705_FG_ADDR) {
        max77705_fg_read(s, buf, len);
    } else if (addr == MAX77705_MUIC_ADDR) {
        max77705_muic_read(s, buf, len);
    } else if (addr == MAX77705_CHG_ADDR) {
        max77705_regfile_read(s->chg_regs, &s->chg_ptr, buf, len);
    } else {
        memset(buf, 0xff, len); /* ignored-NACK read: bus floats */
    }
}

static bool tsp_slave_known(Sm8250GeniI2cState *s, uint32_t addr)
{
    if (s->slave_set == GENI_I2C_SLAVES_TSP_ZINITIX) {
        return addr == TSP_ZINITIX_ADDR;
    }
    if (s->slave_set == GENI_I2C_SLAVES_TSP_STM) {
        return addr == TSP_STM_ADDR;
    }
    return false; /* TSP_NACK: both controllers absent */
}

static void tsp_slave_write(Sm8250GeniI2cState *s, uint32_t addr,
                            const uint8_t *buf, uint32_t len)
{
    s->tsp_cmd_len = MIN(len, (uint32_t)sizeof(s->tsp_cmd));
    memcpy(s->tsp_cmd, buf, s->tsp_cmd_len);
    error_report("sm8250-geni-i2c: tsp write addr=0x%02x len=%u "
                 "b0=%02x b1=%02x ldo=%d",
                 addr, len, len > 0 ? buf[0] : 0,
                 len > 1 ? buf[1] : 0, s->tsp_ldo_en);
}

static void tsp_slave_read(Sm8250GeniI2cState *s, uint32_t addr,
                           uint8_t *buf, uint32_t len)
{
    memset(buf, 0, len);
    if (addr == TSP_STM_ADDR && s->tsp_cmd_len >= 1 &&
        s->tsp_cmd[0] == FTS_READ_DEVICE_ID && len >= 4) {
        buf[2] = FTS_ID0;
        buf[3] = FTS_ID1;
    } else if (addr == TSP_STM_ADDR && s->tsp_cmd_len >= 2 &&
               s->tsp_cmd[0] == 0xfa && s->tsp_cmd[1] == 0x20 &&
               len >= 2) {
        buf[0] = FTS_ID1;
        buf[1] = FTS_ID0;
    }
    /* Zinitix and all other reads: zero, values unverified. */
    error_report("sm8250-geni-i2c: tsp read addr=0x%02x len=%u "
                 "cmd0=%02x b0=%02x b1=%02x b2=%02x b3=%02x",
                 addr, len, s->tsp_cmd_len ? s->tsp_cmd[0] : 0,
                 len > 0 ? buf[0] : 0, len > 1 ? buf[1] : 0,
                 len > 2 ? buf[2] : 0, len > 3 ? buf[3] : 0);
}

static const GeniI2cSlaveOps geni_i2c_slave_ops[] = {
    [GENI_I2C_SLAVES_MAX77705] = {
        max77705_slave_known, max77705_slave_write,
        max77705_slave_read,
    },
    [GENI_I2C_SLAVES_TSP_NACK] = {
        tsp_slave_known, tsp_slave_write, tsp_slave_read,
    },
    [GENI_I2C_SLAVES_TSP_ZINITIX] = {
        tsp_slave_known, tsp_slave_write, tsp_slave_read,
    },
    [GENI_I2C_SLAVES_TSP_STM] = {
        tsp_slave_known, tsp_slave_write, tsp_slave_read,
    },
};

static const GeniI2cSlaveOps *geni_i2c_ops_for(
    Sm8250GeniI2cState *s)
{
    if (s->slave_set >= ARRAY_SIZE(geni_i2c_slave_ops)) {
        return &geni_i2c_slave_ops[GENI_I2C_SLAVES_TSP_NACK];
    }
    return &geni_i2c_slave_ops[s->slave_set];
}

static bool geni_i2c_slave_known(Sm8250GeniI2cState *s,
                                 uint32_t addr)
{
    return geni_i2c_ops_for(s)->known(s, addr);
}

static void geni_i2c_slave_write(Sm8250GeniI2cState *s,
                                 uint32_t addr,
                                 const uint8_t *buf, uint32_t len)
{
    geni_i2c_ops_for(s)->write(s, addr, buf, len);
}

static void geni_i2c_slave_read(Sm8250GeniI2cState *s,
                                uint32_t addr,
                                uint8_t *buf, uint32_t len)
{
    geni_i2c_ops_for(s)->read(s, addr, buf, len);
}

/* ---- GENI I2C command execution ---- */

/* Bounded command trace (stage 112): ABL max77705 init. */
static void geni_i2c_finish(Sm8250GeniI2cState *s)
{
    if (geni_irq_trace()) {
        geni_irq_trace_n++;
        error_report("geni-trace finish addr=0x%02x op=%u "
                     "status=0x%x en=0x%x se_en=0x%x",
                     s->cmd_addr, s->cmd_opcode,
                     s->m_irq_status, s->m_irq_en, s->se_irq_en);
    }
    s->cmd_active = false;
    s->gp_length = s->tx_need + s->rx_total;
    s->m_irq_status |= M_CMD_DONE;
    geni_i2c_refresh_watermarks(s);
}

static void geni_i2c_start_rx(Sm8250GeniI2cState *s)
{
    s->rx_total = MIN(s->rx_trans_len, GENI_I2C_FIFO_MAX_BYTES);
    s->rx_pos = 0;
    geni_i2c_slave_read(s, s->cmd_addr, s->rx_buf, s->rx_total);
    if (!s->rx_total) {
        geni_i2c_finish(s);
        return;
    }
    /*
     * Run125: stock Samsung driver drains RX only on
     * CMD_DONE; with RX_LAST alone its handler
     * clears RX_LAST without draining and the level
     * re-latches forever (freeze t=31.3).  The bus transfer
     * is complete once RX bytes sit in the FIFO, so latch
     * CMD_DONE with RX_LAST/WATERMARK; FIFO data stays
     * readable after finish until drained.
     */
    geni_i2c_refresh_watermarks(s);
    if (s->rx_total <= 4) {
        s->m_irq_status |= M_RX_FIFO_LAST;
    }
    geni_i2c_finish(s);
}

static void geni_i2c_tx_complete(Sm8250GeniI2cState *s)
{
    if (s->cmd_trace_n < 400) {
        error_report("sm8250-geni-i2c: tx addr=0x%02x len=%u "
                     "b0=%02x b1=%02x b2=%02x b3=%02x",
                     s->cmd_addr, s->tx_need,
                     s->tx_need > 0 ? s->tx_buf[0] : 0,
                     s->tx_need > 1 ? s->tx_buf[1] : 0,
                     s->tx_need > 2 ? s->tx_buf[2] : 0,
                     s->tx_need > 3 ? s->tx_buf[3] : 0);
    }
    geni_i2c_slave_write(s, s->cmd_addr, s->tx_buf, s->tx_need);
    if (s->cmd_opcode == I2C_OP_WRITE_READ) {
        geni_i2c_start_rx(s);
    } else {
        geni_i2c_finish(s);
    }
}

static void geni_i2c_start_cmd(Sm8250GeniI2cState *s, uint32_t val)
{
    s->m_cmd0 = val;
    s->cmd_opcode = val >> M_CMD_OPCODE_SHIFT;
    s->cmd_params = val & M_CMD_PARAMS_MASK;
    s->cmd_addr = (s->cmd_params & I2C_SLV_ADDR_MASK) >>
                  I2C_SLV_ADDR_SHIFT;
    s->tx_got = 0;
    s->rx_total = 0;
    s->rx_pos = 0;
    s->gp_length = 0;
    if (geni_irq_trace()) {
        geni_irq_trace_n++;
        error_report("geni-trace cmd addr=0x%02x op=%u txlen=%u "
                     "rxlen=%u params=0x%x status=0x%x en=0x%x "
                     "se_en=0x%x txwm=%u rxwm=%u",
                     s->cmd_addr, s->cmd_opcode, s->tx_trans_len,
                     s->rx_trans_len, s->cmd_params,
                     s->m_irq_status, s->m_irq_en, s->se_irq_en,
                     s->tx_watermark, s->rx_watermark);
    }
    if (s->cmd_trace_n < 400) {
        s->cmd_trace_n++;
        error_report("sm8250-geni-i2c: cmd addr=0x%02x op=%u "
                     "txlen=%u rxlen=%u params=0x%x",
                     s->cmd_addr, s->cmd_opcode, s->tx_trans_len,
                     s->rx_trans_len, s->cmd_params);
    }

    switch (s->cmd_opcode) {
    case I2C_OP_WRITE:
    case I2C_OP_WRITE_READ:
        s->tx_need = MIN(s->tx_trans_len, GENI_I2C_FIFO_MAX_BYTES);
        break;
    case I2C_OP_READ:
    case I2C_OP_ADDR_ONLY:
    case I2C_OP_BUS_CLEAR:
    case I2C_OP_STOP_ON_BUS:
        s->tx_need = 0;
        break;
    default:
        s->cmd_active = false;
        s->m_irq_status |= M_ILLEGAL_CMD | M_CMD_FAILURE;
        qemu_log_mask(LOG_UNIMP,
                      "sm8250-geni-i2c: illegal M_CMD opcode %u\n",
                      s->cmd_opcode);
        geni_i2c_refresh_watermarks(s);
        return;
    }

    if (!geni_i2c_slave_known(s, s->cmd_addr) &&
        !(s->cmd_params & I2C_PARAM_IGNORE_ADD_NACK) &&
        s->cmd_opcode != I2C_OP_BUS_CLEAR &&
        s->cmd_opcode != I2C_OP_STOP_ON_BUS) {
        /* Address NACK: GP_IRQ_1, GP_LENGTH stays 0. */
        s->cmd_active = false;
        s->m_irq_status |= M_GP_IRQ_1 | M_CMD_FAILURE;
        qemu_log_mask(LOG_UNIMP,
                      "sm8250-geni-i2c: NACK slave 0x%02x op %u\n",
                      s->cmd_addr, s->cmd_opcode);
        geni_i2c_refresh_watermarks(s);
        return;
    }

    s->cmd_active = true;
    switch (s->cmd_opcode) {
    case I2C_OP_WRITE:
    case I2C_OP_WRITE_READ:
        if (!s->tx_need) {
            geni_i2c_tx_complete(s);
        } else {
            geni_i2c_refresh_watermarks(s);
        }
        break;
    case I2C_OP_READ:
        geni_i2c_start_rx(s);
        break;
    default: /* ADDR_ONLY / BUS_CLEAR / STOP_ON_BUS */
        geni_i2c_finish(s);
        break;
    }
}

static void geni_i2c_tx_fifo_write(Sm8250GeniI2cState *s, uint32_t val)
{
    unsigned i;

    if (geni_irq_trace()) {
        geni_irq_trace_n++;
        error_report("geni-trace txfifo val=0x%x active=%d "
                     "got=%u need=%u status=0x%x en=0x%x",
                     val, s->cmd_active, s->tx_got, s->tx_need,
                     s->m_irq_status, s->m_irq_en);
    }
    if (!s->cmd_active || s->tx_got >= s->tx_need) {
        qemu_log_mask(LOG_UNIMP,
                      "sm8250-geni-i2c: TX FIFO write with no "
                      "command owing bytes\n");
        return;
    }
    for (i = 0; i < 4 && s->tx_got < s->tx_need; i++) {
        s->tx_buf[s->tx_got++] = (val >> (8 * i)) & 0xff;
    }
    if (s->tx_got >= s->tx_need) {
        geni_i2c_tx_complete(s);
    } else {
        geni_i2c_refresh_watermarks(s);
    }
}

static uint32_t geni_i2c_rx_fifo_read(Sm8250GeniI2cState *s)
{
    uint32_t val = 0;
    unsigned i;

    if (geni_irq_trace()) {
        geni_irq_trace_n++;
        error_report("geni-trace rxfifo active=%d pos=%u "
                     "total=%u op=%u status=0x%x en=0x%x",
                     s->cmd_active, s->rx_pos, s->rx_total,
                     s->cmd_opcode, s->m_irq_status, s->m_irq_en);
    }
    for (i = 0; i < 4 && s->rx_pos < s->rx_total; i++) {
        val |= (uint32_t)s->rx_buf[s->rx_pos++] << (8 * i);
    }
    if (s->rx_pos < s->rx_total &&
        s->rx_total - s->rx_pos <= 4) {
        /* Drained into final word: edge-latch RX_LAST. */
        s->m_irq_status |= M_RX_FIFO_LAST;
    }
    if (s->cmd_active && s->rx_total &&
        s->rx_pos >= s->rx_total) {
        /* Any opcode with an RX phase completes on drain,
         * including ABL WRITE+READ-param combined form. */
        geni_i2c_finish(s);
    } else {
        geni_i2c_refresh_watermarks(s);
    }
    return val;
}

static uint32_t geni_i2c_rx_fifo_status(Sm8250GeniI2cState *s)
{
    uint32_t left = s->rx_total - s->rx_pos;
    uint32_t val = geni_i2c_rx_words(s) & RX_FIFO_WC_MASK;

    if (left && left <= 4) {
        val |= RX_FIFO_LAST;
        val |= ((left - 1) & 3) << RX_FIFO_LAST_BYTE_VALID_SHIFT;
    }
    return val;
}


static void geni_trace_first(Sm8250GeniI2cState *s, bool write,
                             hwaddr offset, uint64_t val)
{
    unsigned idx = offset / 4;

    if (idx >= SM8250_GENI_I2C_MMIO_SIZE / 4) {
        return;
    }
    if (!((write ? s->trace_wr : s->trace_rd)[idx / 64] &
          (1ULL << (idx % 64)))) {
        (write ? s->trace_wr : s->trace_rd)[idx / 64] |=
            1ULL << (idx % 64);
        error_report("sm8250-geni-i2c: first %s off=0x%" HWADDR_PRIx
                     " val=0x%" PRIx64,
                     write ? "write" : "read", offset, val);
    }
}

static uint64_t geni_i2c_read_inner(void *opaque, hwaddr offset,
                              unsigned size)
{
    Sm8250GeniI2cState *s = opaque;

    switch (offset) {
    case SE_GENI_STATUS:
        return s->cmd_active ? SE_GENI_STATUS_M_CMD_ACTIVE : 0;
    case GENI_IF_DISABLE_RO:
        return 0; /* FIFO interface enabled */
    case GENI_FW_REVISION_RO:
        /*
         * Protocol field (bits 15:8) = I2C.  Value 3 is
         * UNVERIFIED; version bits read 0.
         */
        return 3u << 8;
    case SE_I2C_TX_TRANS_LEN:
        return s->tx_trans_len;
    case SE_I2C_RX_TRANS_LEN:
        return s->rx_trans_len;
    case SE_GENI_DMA_MODE_EN:
        return s->dma_mode_en;
    case SE_GENI_M_CMD0:
        return s->m_cmd0;
    case SE_GENI_M_CMD_CTRL_REG:
    case SE_GENI_S_CMD_CTRL_REG:
        return 0; /* abort/cancel/disable self-clear */
    case SE_GENI_M_IRQ_STATUS:
        geni_i2c_refresh_watermarks(s);
        return s->m_irq_status;
    case SE_GENI_M_IRQ_EN:
    case SE_GENI_M_IRQ_EN_SET:
    case SE_GENI_M_IRQ_EN_CLEAR:
        return s->m_irq_en;
    case SE_GENI_S_IRQ_STATUS:
        return s->s_irq_status;
    case SE_GENI_S_IRQ_EN:
    case SE_GENI_S_IRQ_EN_SET:
    case SE_GENI_S_IRQ_EN_CLEAR:
        return s->s_irq_en;
    case SE_GENI_RX_FIFOn:
        return geni_i2c_rx_fifo_read(s);
    case SE_GENI_TX_FIFO_STATUS:
        return 0; /* TX words consumed as written */
    case SE_GENI_RX_FIFO_STATUS:
        return geni_i2c_rx_fifo_status(s);
    case SE_GENI_TX_WATERMARK_REG:
        return s->tx_watermark;
    case SE_GENI_RX_WATERMARK_REG:
        return s->rx_watermark;
    case SE_GENI_RX_RFR_WATERMARK_REG:
        return s->rx_rfr_watermark;
    case SE_GENI_M_GP_LENGTH:
        return s->gp_length;
    case SE_IRQ_EN:
        return s->se_irq_en;
    case SE_HW_PARAM_0:
    case SE_HW_PARAM_1:
        /*
         * FIFO width 4 bytes (bits 29:24), depth 16 words
         * (bits 21:16).  Depth UNVERIFIED.
         */
        return (4u << 24) | (16u << 16);
    default:
        if (offset < SM8250_GENI_I2C_MMIO_SIZE) {
            return s->spare[offset / 4];
        }
        return 0;
    }
}

static uint64_t geni_i2c_read(void *opaque, hwaddr offset,
                              unsigned size)
{
    uint64_t val = geni_i2c_read_inner(opaque, offset, size);

    geni_trace_first(opaque, false, offset, val);
    return val;
}

static void geni_i2c_write(void *opaque, hwaddr offset,
                           uint64_t val, unsigned size)
{
    Sm8250GeniI2cState *s = opaque;
    uint32_t v = val;

    geni_trace_first(s, true, offset, val);
    if (geni_irq_trace() &&
        (offset == SE_GENI_M_IRQ_EN ||
         offset == SE_GENI_M_IRQ_EN_SET ||
         offset == SE_GENI_M_IRQ_EN_CLEAR ||
         offset == SE_GENI_M_IRQ_CLEAR ||
         offset == SE_IRQ_EN ||
         offset == SE_GENI_M_CMD_CTRL_REG ||
         offset == SE_GENI_TX_WATERMARK_REG ||
         offset == SE_GENI_RX_WATERMARK_REG ||
         offset == SE_GENI_DMA_MODE_EN)) {
        geni_irq_trace_n++;
        error_report("geni-trace wr off=0x%" HWADDR_PRIx
                     " val=0x%x status=0x%x en=0x%x se_en=0x%x "
                     "active=%d got=%u need=%u rxpos=%u rxtot=%u",
                     offset, v, s->m_irq_status, s->m_irq_en,
                     s->se_irq_en, s->cmd_active, s->tx_got,
                     s->tx_need, s->rx_pos, s->rx_total);
    }

    switch (offset) {
    case SE_I2C_TX_TRANS_LEN:
        s->tx_trans_len = v;
        break;
    case SE_I2C_RX_TRANS_LEN:
        s->rx_trans_len = v;
        break;
    case SE_GENI_DMA_MODE_EN:
        s->dma_mode_en = v & 1;
        if (s->dma_mode_en) {
            qemu_log_mask(LOG_UNIMP,
                          "sm8250-geni-i2c: DMA mode selected, "
                          "only FIFO mode modelled\n");
        }
        break;
    case SE_GENI_M_CMD0:
        geni_i2c_start_cmd(s, v);
        break;
    case SE_GENI_M_CMD_CTRL_REG:
        if (s->cmd_active && (v & M_GENI_CMD_CANCEL)) {
            s->cmd_active = false;
            s->m_irq_status |= M_CMD_CANCEL;
        }
        if (s->cmd_active && (v & M_GENI_CMD_ABORT)) {
            s->cmd_active = false;
            s->m_irq_status |= M_CMD_ABORT;
        }
        geni_i2c_refresh_watermarks(s);
        break;
    case SE_GENI_M_IRQ_EN:
        s->m_irq_en = v;
        geni_i2c_update_irq(s);
        break;
    case SE_GENI_M_IRQ_EN_SET:
        s->m_irq_en |= v;
        geni_i2c_update_irq(s);
        break;
    case SE_GENI_M_IRQ_EN_CLEAR:
        s->m_irq_en &= ~v;
        geni_i2c_update_irq(s);
        break;
    case SE_GENI_M_IRQ_CLEAR:
        s->m_irq_status &= ~v;
        geni_i2c_refresh_watermarks(s);
        break;
    case SE_GENI_S_IRQ_EN:
        s->s_irq_en = v;
        geni_i2c_update_irq(s);
        break;
    case SE_GENI_S_IRQ_EN_SET:
        s->s_irq_en |= v;
        geni_i2c_update_irq(s);
        break;
    case SE_GENI_S_IRQ_EN_CLEAR:
        s->s_irq_en &= ~v;
        geni_i2c_update_irq(s);
        break;
    case SE_GENI_S_IRQ_CLEAR:
        s->s_irq_status &= ~v;
        geni_i2c_update_irq(s);
        break;
    case SE_GENI_TX_FIFOn:
        geni_i2c_tx_fifo_write(s, v);
        break;
    case SE_GENI_TX_WATERMARK_REG:
        s->tx_watermark = v & WATERMARK_MASK;
        geni_i2c_refresh_watermarks(s);
        break;
    case SE_GENI_RX_WATERMARK_REG:
        s->rx_watermark = v & WATERMARK_MASK;
        geni_i2c_refresh_watermarks(s);
        break;
    case SE_GENI_RX_RFR_WATERMARK_REG:
        s->rx_rfr_watermark = v & WATERMARK_MASK;
        break;
    case SE_IRQ_EN:
        s->se_irq_en = v;
        geni_i2c_update_irq(s);
        break;
    case SE_GENI_STATUS:
    case GENI_IF_DISABLE_RO:
    case GENI_FW_REVISION_RO:
    case SE_GENI_M_IRQ_STATUS:
    case SE_GENI_S_IRQ_STATUS:
    case SE_GENI_RX_FIFOn:
    case SE_GENI_TX_FIFO_STATUS:
    case SE_GENI_RX_FIFO_STATUS:
    case SE_GENI_M_GP_LENGTH:
    case SE_HW_PARAM_0:
    case SE_HW_PARAM_1:
        break; /* read-only */
    default:
        if (offset < SM8250_GENI_I2C_MMIO_SIZE) {
            s->spare[offset / 4] = v;
        }
        break;
    }
}

static const MemoryRegionOps geni_i2c_ops = {
    .read = geni_i2c_read,
    .write = geni_i2c_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .impl = { .min_access_size = 4, .max_access_size = 4 },
};

static void geni_i2c_reset_hold(Object *obj, ResetType type)
{
    Sm8250GeniI2cState *s = SM8250_GENI_I2C(obj);

    memset(s->spare, 0, sizeof(s->spare));
    s->m_cmd0 = 0;
    s->m_irq_status = 0;
    s->m_irq_en = 0;
    s->s_irq_status = 0;
    s->s_irq_en = 0;
    /*
     * Summary enables default on (UNVERIFIED reset value) so a
     * driver that only programs M_IRQ_EN still gets its IRQ;
     * the guest can clear SE_IRQ_EN explicitly.
     */
    s->se_irq_en = SE_IRQ_DMA_RX_EN | SE_IRQ_DMA_TX_EN |
                   SE_IRQ_GENI_M_EN | SE_IRQ_GENI_S_EN;
    s->dma_mode_en = 0;
    s->tx_trans_len = 0;
    s->rx_trans_len = 0;
    s->tx_watermark = 0;
    s->rx_watermark = 0;
    s->rx_rfr_watermark = 0;
    s->gp_length = 0;
    s->cmd_active = false;
    s->cmd_opcode = 0;
    s->cmd_addr = 0;
    s->cmd_params = 0;
    s->tx_need = 0;
    s->tx_got = 0;
    s->rx_total = 0;
    s->rx_pos = 0;
    /* MAX77705 is battery-powered: regfiles survive SoC reset. */
    geni_i2c_update_irq(s);
    if (s->slave_set == GENI_I2C_SLAVES_MAX77705) {
        max77705_update_int(s);
    }
}

static void tsp_ldo_en_in(void *opaque, int n, int level)
{
    Sm8250GeniI2cState *s = opaque;

    if (!!level != s->tsp_ldo_en) {
        s->tsp_ldo_en = !!level;
        error_report("sm8250-geni-i2c: tsp_ldo_en gpio92 %s",
                     level ? "on" : "off");
    }
}

static void geni_i2c_realize(DeviceState *dev, Error **errp)
{
    Sm8250GeniI2cState *s = SM8250_GENI_I2C(dev);

    if (s->slave_set != GENI_I2C_SLAVES_MAX77705) {
        qemu_log_mask(LOG_UNIMP,
                      "sm8250-geni-i2c: touch SE5 slave-set %u "
                      "(1=NACK both, 2=Zinitix 0x20 ACK-id, "
                      "3=STM 0x49 ACK-id); tsp-irq -> TLMM "
                      "gpio15, tsp_ldo_en gpio92 observed\n",
                      s->slave_set);
        return;
    }
    max77705_seed(s);
    qemu_log_mask(LOG_UNIMP,
                  "sm8250-geni-i2c: MAX77705 at 0x%02x, VBUS %s; "
                  "fuel gauge at 0x%02x (address inferred); "
                  "MAX77705 INT on pm8150l gpio11\n",
                  MAX77705_PMIC_ADDR,
                  s->vbus_present ? "present" : "absent",
                  MAX77705_FG_ADDR);
}

static void geni_i2c_init(Object *obj)
{
    Sm8250GeniI2cState *s = SM8250_GENI_I2C(obj);
    SysBusDevice *sbd = SYS_BUS_DEVICE(obj);

    memory_region_init_io(&s->iomem, obj, &geni_i2c_ops, s,
                          TYPE_SM8250_GENI_I2C,
                          SM8250_GENI_I2C_MMIO_SIZE);
    sysbus_init_mmio(sbd, &s->iomem);
    sysbus_init_irq(sbd, &s->irq);
    qdev_init_gpio_out_named(DEVICE(obj), &s->max77705_int_n,
                             "max77705-int-n", 1);
    qdev_init_gpio_in_named(DEVICE(obj), max77705_cable_attach,
                            "cable-attach", 1);
    qdev_init_gpio_out_named(DEVICE(obj), &s->tsp_irq,
                             "tsp-irq", 1);
    qdev_init_gpio_in_named(DEVICE(obj), tsp_ldo_en_in,
                            "tsp-ldo-en", 1);
}

static const Property geni_i2c_props[] = {
    DEFINE_PROP_BOOL("vbus-present", Sm8250GeniI2cState,
                     vbus_present, true),
    DEFINE_PROP_UINT32("slave-set", Sm8250GeniI2cState,
                       slave_set, GENI_I2C_SLAVES_MAX77705),
};

static bool geni_i2c_tsp_needed(void *opaque)
{
    Sm8250GeniI2cState *s = opaque;

    return s->slave_set != GENI_I2C_SLAVES_MAX77705;
}

static const VMStateDescription vmstate_geni_i2c_tsp = {
    .name = TYPE_SM8250_GENI_I2C "/tsp",
    .version_id = 1,
    .minimum_version_id = 1,
    .needed = geni_i2c_tsp_needed,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT8_ARRAY(tsp_cmd, Sm8250GeniI2cState, 8),
        VMSTATE_UINT32(tsp_cmd_len, Sm8250GeniI2cState),
        VMSTATE_BOOL(tsp_ldo_en, Sm8250GeniI2cState),
        VMSTATE_END_OF_LIST()
    }
};

static const VMStateDescription vmstate_geni_i2c = {
    .name = TYPE_SM8250_GENI_I2C,
    .version_id = 2,
    .minimum_version_id = 2,
    .post_load = geni_i2c_post_load,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32_ARRAY(spare, Sm8250GeniI2cState,
                             SM8250_GENI_I2C_MMIO_SIZE / 4),
        VMSTATE_UINT32(m_cmd0, Sm8250GeniI2cState),
        VMSTATE_UINT32(m_irq_status, Sm8250GeniI2cState),
        VMSTATE_UINT32(m_irq_en, Sm8250GeniI2cState),
        VMSTATE_UINT32(s_irq_status, Sm8250GeniI2cState),
        VMSTATE_UINT32(s_irq_en, Sm8250GeniI2cState),
        VMSTATE_UINT32(se_irq_en, Sm8250GeniI2cState),
        VMSTATE_UINT32(dma_mode_en, Sm8250GeniI2cState),
        VMSTATE_UINT32(tx_trans_len, Sm8250GeniI2cState),
        VMSTATE_UINT32(rx_trans_len, Sm8250GeniI2cState),
        VMSTATE_UINT32(tx_watermark, Sm8250GeniI2cState),
        VMSTATE_UINT32(rx_watermark, Sm8250GeniI2cState),
        VMSTATE_UINT32(rx_rfr_watermark, Sm8250GeniI2cState),
        VMSTATE_UINT32(gp_length, Sm8250GeniI2cState),
        VMSTATE_BOOL(cmd_active, Sm8250GeniI2cState),
        VMSTATE_UINT32(cmd_opcode, Sm8250GeniI2cState),
        VMSTATE_UINT32(cmd_addr, Sm8250GeniI2cState),
        VMSTATE_UINT32(cmd_params, Sm8250GeniI2cState),
        VMSTATE_UINT8_ARRAY(tx_buf, Sm8250GeniI2cState,
                            GENI_I2C_FIFO_MAX_BYTES),
        VMSTATE_UINT32(tx_need, Sm8250GeniI2cState),
        VMSTATE_UINT32(tx_got, Sm8250GeniI2cState),
        VMSTATE_UINT8_ARRAY(rx_buf, Sm8250GeniI2cState,
                            GENI_I2C_FIFO_MAX_BYTES),
        VMSTATE_UINT32(rx_total, Sm8250GeniI2cState),
        VMSTATE_UINT32(rx_pos, Sm8250GeniI2cState),
        VMSTATE_UINT8_ARRAY(pmic_regs, Sm8250GeniI2cState, 256),
        VMSTATE_UINT8(pmic_ptr, Sm8250GeniI2cState),
        VMSTATE_UINT16_ARRAY(fg_regs, Sm8250GeniI2cState, 256),
        VMSTATE_UINT8(fg_ptr, Sm8250GeniI2cState),
        VMSTATE_UINT8_ARRAY(muic_regs, Sm8250GeniI2cState, 256),
        VMSTATE_UINT8(muic_ptr, Sm8250GeniI2cState),
        VMSTATE_UINT8_ARRAY(chg_regs, Sm8250GeniI2cState, 256),
        VMSTATE_UINT8(chg_ptr, Sm8250GeniI2cState),
        VMSTATE_BOOL(fg_lo_phase, Sm8250GeniI2cState),
        VMSTATE_END_OF_LIST()
    },
    .subsections = (const VMStateDescription * const []) {
        &vmstate_geni_i2c_tsp,
        NULL
    }
};

static void geni_i2c_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    ResettableClass *rc = RESETTABLE_CLASS(klass);

    dc->realize = geni_i2c_realize;
    dc->vmsd = &vmstate_geni_i2c;
    dc->desc = "Qualcomm GENI I2C SE + MAX77705 (r8q)";
    device_class_set_props(dc, geni_i2c_props);
    rc->phases.hold = geni_i2c_reset_hold;
}

static const TypeInfo geni_i2c_types[] = {
    {
        .name = TYPE_SM8250_GENI_I2C,
        .parent = TYPE_SYS_BUS_DEVICE,
        .instance_size = sizeof(Sm8250GeniI2cState),
        .instance_init = geni_i2c_init,
        .class_init = geni_i2c_class_init,
    },
};

DEFINE_TYPES(geni_i2c_types)
