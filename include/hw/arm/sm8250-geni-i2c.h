/*
 * Qualcomm GENI Serial Engine in I2C master mode (FIFO) with a
 * MAX77705 companion PMIC slave, for the r8q USB VBUS/extcon
 * surface.  See hw/arm/sm8250-geni-i2c.c for register sources.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * Wiring (parent, behind the "max77705-vbus-extcon" quirk):
 *   TYPE_SM8250_GENI_I2C mmio 0x4000 at 0x00980000, 1 sysbus
 *     IRQ = SPI 0x259 [r8q DT: i2c@980000 qcom,i2c-geni].
 *     Window size UNVERIFIED (DT reg size not supplied); 0x4000
 *     covers the summary SE_IRQ_EN at +0xe1c.
 *   MAX77705 PMIC/charger slave at 7-bit 0x66 [r8q DT], VBUS
 *     present.  Its active-low INT line (pm8150l gpio11,
 *     SPMI 4,0xca) is the named GPIO output max77705-int-n,
 *     asserted while an unmasked INTSRC source is latched.
 *   MAX77705 fuel-gauge slave at 7-bit 0x36: address INFERRED
 *     (mainline simple-mfd-i2c separate client, MAX17042-family
 *     standard address), not confirmed from the r8q DT.
 *   MAX77705 MUIC/USBC slave 0x25 and charger slave 0x69
 *     (8-bit 0x4a/0xd2 in mainline max77705-private.h; ABL
 *     trace run115: 395 cmds to 0x25, 3 to 0x69, none to
 *     PMIC 0x66 in first 400).  Stored regfiles only;
 *     register semantics UNVERIFIED, seeded zero.
 *     Unknown addresses NACK truthfully.
 */
#ifndef HW_ARM_SM8250_GENI_I2C_H
#define HW_ARM_SM8250_GENI_I2C_H

#include "hw/core/sysbus.h"
#include "hw/core/irq.h"
#include "chardev/char-fe.h"
#include "qom/object.h"

#define TYPE_SM8250_GENI_I2C "sm8250-geni-i2c"

#define SM8250_GENI_I2C_BASE      0x00980000ULL
#define SM8250_GENI_I2C_MMIO_SIZE 0x4000
#define SM8250_GENI_I2C_SPI       0x259
#define SM8250_GENI_SE5_BASE      0x00994000ULL
#define SM8250_GENI_SE5_SPI       606

/* slave-set property values */
#define GENI_I2C_SLAVES_MAX77705 0
#define GENI_I2C_SLAVES_TSP_NACK 1
#define GENI_I2C_SLAVES_TSP_ZINITIX 2
#define GENI_I2C_SLAVES_TSP_STM 3

#define GENI_I2C_FIFO_MAX_BYTES 8192

struct Sm8250GeniI2cState {
    SysBusDevice parent_obj;
    MemoryRegion iomem;
    qemu_irq irq;
    qemu_irq max77705_int_n;
    qemu_irq tsp_irq;

    /* properties */
    bool vbus_present;
    uint32_t slave_set;

    /* GENI SE common / I2C master state */
    uint32_t spare[SM8250_GENI_I2C_MMIO_SIZE / 4];
    uint32_t m_cmd0;
    uint32_t m_irq_status;
    uint32_t m_irq_en;
    uint32_t s_irq_status;
    uint32_t s_irq_en;
    uint32_t se_irq_en;
    uint32_t dma_mode_en;
    uint32_t tx_trans_len;
    uint32_t rx_trans_len;
    uint32_t tx_watermark;
    uint32_t rx_watermark;
    uint32_t rx_rfr_watermark;
    uint32_t gp_length;

    uint64_t trace_rd[SM8250_GENI_I2C_MMIO_SIZE / 256];
    uint64_t trace_wr[SM8250_GENI_I2C_MMIO_SIZE / 256];
    bool cmd_active;
    uint32_t cmd_opcode;
    uint32_t cmd_addr;
    uint32_t cmd_params;
    uint8_t tx_buf[GENI_I2C_FIFO_MAX_BYTES];
    uint32_t tx_need;
    uint32_t tx_got;
    uint8_t rx_buf[GENI_I2C_FIFO_MAX_BYTES];
    uint32_t rx_total;
    uint32_t rx_pos;            /* bytes drained via RX FIFO */

    /* MAX77705 PMIC/charger slave (0x66), 8-bit registers */
    uint8_t pmic_regs[256];
    uint8_t pmic_ptr;

    /* MAX77705 fuel gauge slave (0x36), 16-bit registers */
    uint16_t fg_regs[256];
    uint8_t fg_ptr;
    bool fg_lo_phase;           /* next byte is the low byte */

    /* MAX77705 MUIC (0x25) + charger (0x69) stored regfiles */
    uint8_t muic_regs[256];
    uint8_t muic_ptr;
    uint8_t chg_regs[256];
    uint8_t chg_ptr;

    /* Touch slaves (SE5, stage 217+): dual-source fitted
     * part unknown; exactly one controller ACKs per quirk,
     * the other NACKs truthfully.  Protocol state machines
     * from Samsung driver source (see .c).  tsp-irq is the
     * shared TLMM gpio15 line, idle high, asserted low.
     * Tap/swipe injection arrives as text lines on the
     * tsp-chardev backend (hw-sim inject_touch). */
    CharFrontend tsp_chr;
    char *tsp_chr_id; /* deferred claim: see realize */
    uint8_t tsp_cmd[8];
    uint32_t tsp_cmd_len;
    bool tsp_ldo_en;
    bool tsp_irq_level; /* pad level driven to TLMM gpio15 */
    char tsp_line[128]; /* injection line assembly */
    uint32_t tsp_line_len;
    /* Injected finger (single-touch injection surface). */
    bool tsp_finger_down;
    uint16_t tsp_finger_x, tsp_finger_y;
    /* STM FTS5CU56A: 16-byte event FIFO + stored areas. */
    uint8_t fts_events[32][16];
    uint32_t fts_ev_head, fts_ev_count;
    bool fts_ic_int_en;
    uint8_t fts_sysinfo[256]; /* A4 06 01/90/91 -> A6 read */
    uint8_t fts_sponge[256];  /* AA sponge window */
    /* Zinitix ZT7650: 16-bit LE register file + report. */
    uint16_t zt_regs[0x400];
    uint16_t zt_ptr;
    uint8_t zt_sponge[256];
    uint8_t zt_report[8][16]; /* queued point_info frames */
    uint32_t zt_rep_head, zt_rep_count;
    bool zt_int_pending;
    uint32_t cmd_trace_n; /* per-instance bounded trace */
};
OBJECT_DECLARE_SIMPLE_TYPE(Sm8250GeniI2cState, SM8250_GENI_I2C)

#endif /* HW_ARM_SM8250_GENI_I2C_H */
