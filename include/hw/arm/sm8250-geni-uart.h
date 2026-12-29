/*
 * Qualcomm GENI Serial Engine in UART mode, for the r8q
 * console SE (qup_uart@988000, SPI 603).  See
 * hw/arm/sm8250-geni-uart.c for register sources.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * Wiring (parent, unconditional: real SoC block, present
 * under quirks=none): TYPE_SM8250_GENI_UART mmio 0x4000 at
 * 0x00988000, 1 sysbus IRQ = SPI 603 (kona-qupv3.dtsi
 * qupv3_se2_2uart, Samsung kernel tree), chardev backend
 * from the second -serial (serial_hd(1)); the first stays
 * the QEMU-only PL011 dev console.  No chardev: TX bytes
 * are dropped, status still reports ready.
 */
#ifndef HW_ARM_SM8250_GENI_UART_H
#define HW_ARM_SM8250_GENI_UART_H

#include "hw/core/sysbus.h"
#include "hw/core/irq.h"
#include "chardev/char-fe.h"
#include "qom/object.h"

#define TYPE_SM8250_GENI_UART "sm8250-geni-uart"

#define SM8250_GENI_UART_BASE      0x00988000ULL
#define SM8250_GENI_UART_MMIO_SIZE 0x4000
#define SM8250_GENI_UART_SPI       603

#define GENI_UART_RX_MAX_BYTES 4096

struct Sm8250GeniUartState {
    SysBusDevice parent_obj;
    MemoryRegion iomem;
    qemu_irq irq;
    CharFrontend chr;

    /* GENI SE common / UART state */
    uint32_t spare[SM8250_GENI_UART_MMIO_SIZE / 4];
    uint32_t m_cmd0;
    uint32_t s_cmd0;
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
    uint32_t s_gp_length;

    bool tx_active;
    uint32_t tx_need;
    uint32_t tx_got;
    bool rx_active;
    uint8_t rx_buf[GENI_UART_RX_MAX_BYTES];
    uint32_t rx_pos;            /* bytes drained via RX FIFO */
    uint32_t rx_total;          /* bytes buffered from chardev */
};
OBJECT_DECLARE_SIMPLE_TYPE(Sm8250GeniUartState, SM8250_GENI_UART)

#endif /* HW_ARM_SM8250_GENI_UART_H */
