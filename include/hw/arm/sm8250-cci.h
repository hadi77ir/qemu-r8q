/*
 * Qualcomm SM8250 camera CCI (I2C master queues) + TLMM GPIO subset.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * Clean-room from mainline drivers/i2c/busses/i2c-qcom-cci.c register
 * semantics and drivers/pinctrl/qcom/pinctrl-msm.c pin layout.  No
 * Samsung/Qualcomm downstream source used.
 *
 * Wiring (parent, behind the "cam-cci-tlmm" quirk):
 *   TYPE_SM8250_CCI  mmio 0x1000, 1 sysbus IRQ (edge, summary).
 *     SM8250 cci0 base 0x0ac4f000 [mainline sm8250.dtsi, verified].
 *     cci1 base 0x0ac50000 and both SPIs are UNVERIFIED (the
 *     0x0ac4a000/0x0ac4b000 pair in some notes is sc8180x/sdm845,
 *     not SM8250); confirm from the r8q DTB before wiring SPIs.
 *   TYPE_SM8250_TLMM mmio 0x1000000 at 0x0f000000 [r8q DTB map],
 *     1 sysbus IRQ = summary, SPI 0xd0 [r8q DTB map].  Note the
 *     touch harness placeholder also claims SPI 0xd0; only one may
 *     drive it.  Named GPIO out "pin-out"[npins], GPIO in
 *     "pin-in"[npins] (fabric injection; see API below).
 */
#ifndef HW_ARM_SM8250_CCI_H
#define HW_ARM_SM8250_CCI_H

#include "hw/core/sysbus.h"
#include "hw/core/irq.h"
#include "qom/object.h"

#define TYPE_SM8250_CCI  "sm8250-cci"
#define TYPE_SM8250_TLMM "sm8250-tlmm"

#define SM8250_CCI_MMIO_SIZE  0x1000
#define SM8250_TLMM_MMIO_SIZE 0x1000000
#define SM8250_CCI0_BASE      0x0ac4f000ULL /* verified, see above */
#define SM8250_CCI1_BASE      0x0ac50000ULL /* UNVERIFIED */
#define SM8250_TLMM_BASE      0x0f000000ULL
#define SM8250_TLMM_SPI       0xd0

#define SM8250_CCI_MASTERS 2
#define SM8250_CCI_QUEUES  2
#define SM8250_CCI_MAX_SLAVES 8
#define SM8250_CCI_QUEUE_MAX_WORDS 256
#define SM8250_CCI_FIFO_MAX_BYTES 1024
#define SM8250_TLMM_MAX_PINS 256

typedef struct Sm8250CciSlave {
    uint8_t addr;               /* 7-bit */
    uint16_t ptr;               /* sensor register pointer */
    uint8_t regs[0x10000];      /* synthetic sensor regfile */
} Sm8250CciSlave;

typedef struct Sm8250CciQueue {
    uint32_t words[SM8250_CCI_QUEUE_MAX_WORDS];
    uint32_t cur_cnt;           /* loaded, not yet executed */
    uint32_t exec_cnt;          /* EXEC_WORD_CNT as written */
    uint32_t cur_cmd;           /* last executed command word */
    uint32_t report_status;     /* Qn_REPORT_STATUS, model-defined */
    uint8_t slave_addr;         /* SET_PARAM latch */
    bool slave_valid;
} Sm8250CciQueue;

typedef struct Sm8250CciMaster {
    Sm8250CciQueue queue[SM8250_CCI_QUEUES];
    uint8_t fifo[SM8250_CCI_FIFO_MAX_BYTES];
    uint32_t fifo_len;          /* bytes incl. slave-id echo byte */
    uint32_t fifo_pos;          /* bytes drained via READ_DATA */
    uint32_t rd_threshold;
} Sm8250CciMaster;

struct Sm8250CciState {
    SysBusDevice parent_obj;
    MemoryRegion iomem;
    qemu_irq irq;

    /* properties */
    uint32_t hw_version;        /* default 1.4.0 (msm8996 fallback) */
    uint32_t q0_words;          /* queue capacities, UNVERIFIED */
    uint32_t q1_words;
    uint32_t reg_addr_bytes;    /* sensor reg pointer width, 1 or 2 */
    uint32_t chip_id;           /* synthetic sensor id at reg 0 */
    char *slaves_prop;          /* "0x10,0x20" 7-bit addrs */
    char *name_prop;

    Sm8250CciMaster master[SM8250_CCI_MASTERS];
    Sm8250CciSlave slaves[SM8250_CCI_MAX_SLAVES];
    uint32_t num_slaves;
    uint32_t irq_status[2];
    uint32_t irq_mask[2];
    uint32_t irq_clear[2];      /* staged, applied by GLOBAL_CLEAR */
    uint32_t timing[SM8250_CCI_MASTERS][6]; /* SCL/SDA/MISC store */
    uint32_t spare[SM8250_CCI_MMIO_SIZE / 4]; /* unmodelled store */
};
OBJECT_DECLARE_SIMPLE_TYPE(Sm8250CciState, SM8250_CCI)

typedef struct Sm8250TlmmPin {
    uint32_t ctl;               /* pull[1:0] mux[5:2] drv[8:6] oe[9] */
    uint32_t intr_cfg;          /* en[0] pol[1] detect[3:2] */
    uint32_t spare[4];          /* +0x10..+0x1c store (intr ext) */
    bool out;                   /* io out bit */
    bool in_level;              /* injected / pad level */
    bool intr_status;           /* latched, W1C via intr_status bit0 */
} Sm8250TlmmPin;

struct Sm8250TlmmState {
    SysBusDevice parent_obj;
    MemoryRegion iomem;
    qemu_irq irq;               /* summary */
    qemu_irq *pin_out;          /* named GPIO out, npins lines */
    qemu_irq pdc_irq[3];        /* mdm2ap errfatal/status/WAKE# via PDC */
    bool pdc_gpio_wake;

    /* properties */
    uint32_t npins;             /* default 176, UNVERIFIED for kona */
    char *cam_reset_pins_prop;  /* pin lists, UNVERIFIED, may be "" */
    char *cam_clk_pins_prop;
    uint32_t cam_reset_pins[SM8250_TLMM_MAX_PINS];
    uint32_t num_cam_reset_pins;
    uint32_t cam_clk_pins[SM8250_TLMM_MAX_PINS];
    uint32_t num_cam_clk_pins;

    Sm8250TlmmPin pins[SM8250_TLMM_MAX_PINS];
    /* First-touch trace (stage 109 probe gate): bit0 read,
     * bit1 write per pin, and per 64K block for offsets
     * outside the pin array (pinctrl group windows).
     * Host-side only, not migrated. */
    uint8_t trace_pin[SM8250_TLMM_MAX_PINS];
    uint8_t trace_block[SM8250_TLMM_MMIO_SIZE / 0x10000];
    /* Last raw io-reg write per pin, for eSoC/PERST trace. */
    uint32_t trace_io_val[SM8250_TLMM_MAX_PINS];
};
OBJECT_DECLARE_SIMPLE_TYPE(Sm8250TlmmState, SM8250_TLMM)

/* Fabric / test API.  All take the realised device object. */
/* MMIO entry points for the TLMM-base xPU secure/NS decode
 * split in sm8250.c (secure: xPU, non-secure: GPIO). */
uint64_t sm8250_tlmm_mmio_read(Sm8250TlmmState *s, hwaddr offset,
                               unsigned size);
void sm8250_tlmm_mmio_write(Sm8250TlmmState *s, hwaddr offset,
                            uint64_t val, unsigned size);
void sm8250_tlmm_set_input(Sm8250TlmmState *s, unsigned pin, bool level);
bool sm8250_tlmm_pin_level(Sm8250TlmmState *s, unsigned pin);
bool sm8250_tlmm_pin_is_output(Sm8250TlmmState *s, unsigned pin);
/* Sensor regfile access; false if addr is not a configured slave. */
bool sm8250_cci_sensor_poke(Sm8250CciState *s, uint8_t addr,
                            uint16_t reg, uint8_t val);
bool sm8250_cci_sensor_peek(Sm8250CciState *s, uint8_t addr,
                            uint16_t reg, uint8_t *val);

#endif /* HW_ARM_SM8250_CCI_H */
