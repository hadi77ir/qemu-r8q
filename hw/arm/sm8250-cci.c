/*
 * Qualcomm SM8250 camera CCI + TLMM GPIO subset.  See
 * include/hw/arm/sm8250-cci.h for wiring and verified/unverified map.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * CCI semantics (mainline i2c-qcom-cci): 2 masters x 2 queues.
 * Software loads command words via Qn_LOAD_DATA, writes the word
 * count to Qn_EXEC_WORD_CNT, then strobes QUEUE_START bit
 * (master*2+queue).  This model executes synchronously at the
 * strobe against internal synthetic sensor slaves; completion and
 * errors latch in IRQ_STATUS_0 and raise the summary IRQ while
 * unmasked.  Unknown slave address is a truthful NACK error, never
 * a faked ACK.  Read data lands in the per-master FIFO behind
 * READ_DATA (first byte is the slave-id echo mainline skips) with
 * READ_BUF_LEVEL in words.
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
#include "hw/arm/sm8250-cci.h"

/* CCI registers (mainline i2c-qcom-cci.c) */
#define CCI_HW_VERSION      0x000
#define CCI_RESET_CMD       0x004
#define CCI_RESET_M0_MASK   0x000003f1
#define CCI_RESET_M1_MASK   0x0003f001
#define CCI_QUEUE_START     0x008
#define CCI_HALT_REQ        0x034
#define CCI_Mm_TIMING(m)    (0x100u + 0x100u * (m)) /* SCL/SDA/MISC x6 */
#define CCI_Mm_READ_DATA(m) (0x118u + 0x100u * (m))
#define CCI_Mm_READ_LEVEL(m) (0x11cu + 0x100u * (m))
#define CCI_Mm_RD_THRESH(m) (0x120u + 0x100u * (m)) /* v1.7+, stored */
#define CCI_Qn_EXEC_CNT(m, n)   (0x300u + 0x200u * (m) + 0x100u * (n))
#define CCI_Qn_CUR_CNT(m, n)    (0x304u + 0x200u * (m) + 0x100u * (n))
#define CCI_Qn_CUR_CMD(m, n)    (0x308u + 0x200u * (m) + 0x100u * (n))
#define CCI_Qn_REPORT_ST(m, n)  (0x30cu + 0x200u * (m) + 0x100u * (n))
#define CCI_Qn_LOAD_DATA(m, n)  (0x310u + 0x200u * (m) + 0x100u * (n))
#define CCI_IRQ_GLOBAL_CLEAR 0xc00
#define CCI_IRQ_MASK_0      0xc04
#define CCI_IRQ_CLEAR_0     0xc08
#define CCI_IRQ_STATUS_0    0xc0c
#define CCI_IRQ_MASK_1      0xc10
#define CCI_IRQ_CLEAR_1     0xc14
#define CCI_IRQ_STATUS_1    0xc18

/* IRQ_STATUS_0 bits: per-master block of 12, then global bits. */
#define CCI_ST(m, b)        (1u << ((m) * 12 + (b)))
#define CCI_ST_RD_DONE(m)   CCI_ST(m, 0)
#define CCI_ST_RD_UNDER(m)  CCI_ST(m, 1)
#define CCI_ST_RD_OVER(m)   CCI_ST(m, 2)
#define CCI_ST_REPORT(m, n) CCI_ST(m, 4 + 4 * (n))
#define CCI_ST_UNDER(m, n)  CCI_ST(m, 5 + 4 * (n))
#define CCI_ST_OVER(m, n)   CCI_ST(m, 6 + 4 * (n))
#define CCI_ST_NACK(m, n)   CCI_ST(m, 7 + 4 * (n))
#define CCI_ST_RST_DONE     (1u << 24)
#define CCI_ST_HALT_ACK(m)  (1u << (25 + (m)))

/* Queue command opcodes, low nibble of the command word. */
#define CCI_CMD_SET_PARAM 1   /* addr in bits 10:4 */
#define CCI_CMD_LOCK      6
#define CCI_CMD_UNLOCK    7
#define CCI_CMD_REPORT    8   /* IRQ_EN bit 8 */
#define CCI_CMD_WRITE     9   /* len bits 7:4, payload bytes follow */
#define CCI_CMD_READ      10  /* len bits 19:4 */

static void cci_update_irq(Sm8250CciState *s)
{
    bool level = (s->irq_status[0] & s->irq_mask[0]) ||
                 (s->irq_status[1] & s->irq_mask[1]);
    qemu_set_irq(s->irq, level);
}

static Sm8250CciSlave *cci_slave(Sm8250CciState *s, uint8_t addr)
{
    unsigned i;
    for (i = 0; i < s->num_slaves; i++) {
        if (s->slaves[i].addr == addr) {
            return &s->slaves[i];
        }
    }
    return NULL;
}

bool sm8250_cci_sensor_poke(Sm8250CciState *s, uint8_t addr,
                            uint16_t reg, uint8_t val)
{
    Sm8250CciSlave *sl = cci_slave(s, addr);
    if (!sl) {
        return false;
    }
    sl->regs[reg] = val;
    return true;
}

bool sm8250_cci_sensor_peek(Sm8250CciState *s, uint8_t addr,
                            uint16_t reg, uint8_t *val)
{
    Sm8250CciSlave *sl = cci_slave(s, addr);
    if (!sl) {
        return false;
    }
    *val = sl->regs[reg];
    return true;
}

/* Execute one loaded queue synchronously.  Errors latch status and
 * drop the rest of the queue, as a halted hardware queue would. */
static void cci_exec_queue(Sm8250CciState *s, unsigned m, unsigned n)
{
    Sm8250CciMaster *mst = &s->master[m];
    Sm8250CciQueue *q = &mst->queue[n];
    uint32_t total = MIN(q->exec_cnt, q->cur_cnt);
    uint32_t i = 0;

    if (q->exec_cnt > q->cur_cnt) {
        s->irq_status[0] |= CCI_ST_UNDER(m, n);
    }
    while (i < total) {
        uint32_t word = q->words[i];
        uint32_t op = word & 0xf;
        q->cur_cmd = word;
        if (op == CCI_CMD_SET_PARAM) {
            q->slave_addr = (word >> 4) & 0x7f;
            q->slave_valid = true;
            i++;
        } else if (op == CCI_CMD_LOCK || op == CCI_CMD_UNLOCK) {
            i++;                /* burst framing: no bus effect */
        } else if (op == CCI_CMD_REPORT) {
            q->report_status = 1; /* model-defined: report reached */
            if (word & (1u << 8)) {
                s->irq_status[0] |= CCI_ST_REPORT(m, n);
            }
            i++;
        } else if (op == CCI_CMD_WRITE) {
            uint32_t len = (word >> 4) & 0xf;
            uint32_t words = (1 + len + 3) / 4;
            uint8_t payload[15];
            Sm8250CciSlave *sl;
            uint32_t j;
            if (i + words > total) {
                s->irq_status[0] |= CCI_ST_UNDER(m, n);
                break;
            }
            for (j = 0; j < len; j++) {
                uint32_t byte_idx = 1 + j;
                payload[j] = q->words[i + byte_idx / 4] >>
                             (8 * (byte_idx % 4));
            }
            sl = q->slave_valid ? cci_slave(s, q->slave_addr) : NULL;
            if (!sl) {
                s->irq_status[0] |= CCI_ST_NACK(m, n);
                qemu_log_mask(LOG_GUEST_ERROR,
                              "sm8250-cci %s: write NACK addr=0x%02x\n",
                              s->name_prop ? s->name_prop : "?",
                              q->slave_addr);
                break;
            }
            if (len >= s->reg_addr_bytes) {
                sl->ptr = s->reg_addr_bytes == 2 ?
                          (payload[0] << 8) | payload[1] : payload[0];
                for (j = s->reg_addr_bytes; j < len; j++) {
                    sl->regs[sl->ptr++] = payload[j];
                }
            } else if (len) {
                sl->ptr = payload[0];
            }
            i += words;
        } else if (op == CCI_CMD_READ) {
            uint32_t len = (word >> 4) & 0xffff;
            Sm8250CciSlave *sl =
                q->slave_valid ? cci_slave(s, q->slave_addr) : NULL;
            uint32_t j;
            if (!sl) {
                s->irq_status[0] |= CCI_ST_NACK(m, n);
                qemu_log_mask(LOG_GUEST_ERROR,
                              "sm8250-cci %s: read NACK addr=0x%02x\n",
                              s->name_prop ? s->name_prop : "?",
                              q->slave_addr);
                break;
            }
            if (len + 1 > SM8250_CCI_FIFO_MAX_BYTES) {
                s->irq_status[0] |= CCI_ST_RD_OVER(m);
                len = SM8250_CCI_FIFO_MAX_BYTES - 1;
            }
            mst->fifo[0] = (q->slave_addr << 1) | 1; /* id echo */
            for (j = 0; j < len; j++) {
                mst->fifo[1 + j] = sl->regs[sl->ptr++];
            }
            mst->fifo_len = len + 1;
            mst->fifo_pos = 0;
            s->irq_status[0] |= CCI_ST_RD_DONE(m);
            i++;
        } else {
            qemu_log_mask(LOG_UNIMP,
                          "sm8250-cci %s: opcode %u word=0x%08x\n",
                          s->name_prop ? s->name_prop : "?", op, word);
            s->irq_status[0] |= CCI_ST_OVER(m, n);
            break;
        }
    }
    q->cur_cnt = 0;
    cci_update_irq(s);
}

static void cci_reset_master(Sm8250CciState *s, unsigned m)
{
    memset(&s->master[m], 0, sizeof(s->master[m]));
}

static uint64_t cci_read(void *opaque, hwaddr offset, unsigned size)
{
    Sm8250CciState *s = opaque;
    unsigned m, n;
    for (m = 0; m < SM8250_CCI_MASTERS; m++) {
        Sm8250CciMaster *mst = &s->master[m];
        if (offset == CCI_Mm_READ_DATA(m)) {
            uint32_t val = 0;
            int j;
            if (mst->fifo_pos >= mst->fifo_len) {
                s->irq_status[0] |= CCI_ST_RD_UNDER(m);
                cci_update_irq(s);
                return 0;
            }
            for (j = 0; j < 4 && mst->fifo_pos < mst->fifo_len; j++) {
                val |= (uint32_t)mst->fifo[mst->fifo_pos++] << (8 * j);
            }
            return val;
        }
        if (offset == CCI_Mm_READ_LEVEL(m)) {
            uint32_t left = mst->fifo_len - mst->fifo_pos;
            return (left + 3) / 4;
        }
        if (offset == CCI_Mm_RD_THRESH(m)) {
            return mst->rd_threshold;
        }
        if (offset >= CCI_Mm_TIMING(m) &&
            offset < CCI_Mm_TIMING(m) + 6 * 4 && !(offset & 3)) {
            return s->timing[m][(offset - CCI_Mm_TIMING(m)) / 4];
        }
        for (n = 0; n < SM8250_CCI_QUEUES; n++) {
            Sm8250CciQueue *q = &mst->queue[n];
            if (offset == CCI_Qn_EXEC_CNT(m, n)) {
                return q->exec_cnt;
            }
            if (offset == CCI_Qn_CUR_CNT(m, n)) {
                return q->cur_cnt;
            }
            if (offset == CCI_Qn_CUR_CMD(m, n)) {
                return q->cur_cmd;
            }
            if (offset == CCI_Qn_REPORT_ST(m, n)) {
                return q->report_status;
            }
        }
    }
    switch (offset) {
    case CCI_HW_VERSION:   return s->hw_version;
    case CCI_IRQ_MASK_0:   return s->irq_mask[0];
    case CCI_IRQ_STATUS_0: return s->irq_status[0];
    case CCI_IRQ_MASK_1:   return s->irq_mask[1];
    case CCI_IRQ_STATUS_1: return s->irq_status[1];
    default:
        if (offset < SM8250_CCI_MMIO_SIZE && !(offset & 3)) {
            return s->spare[offset / 4];
        }
        qemu_log_mask(LOG_UNIMP, "sm8250-cci: read off=0x%" HWADDR_PRIx
                      " size=%u\n", offset, size);
        return 0;
    }
}

static void cci_write(void *opaque, hwaddr offset, uint64_t val,
                      unsigned size)
{
    Sm8250CciState *s = opaque;
    unsigned m, n;
    for (m = 0; m < SM8250_CCI_MASTERS; m++) {
        if (offset == CCI_Mm_RD_THRESH(m)) {
            s->master[m].rd_threshold = val;
            return;
        }
        if (offset >= CCI_Mm_TIMING(m) &&
            offset < CCI_Mm_TIMING(m) + 6 * 4 && !(offset & 3)) {
            s->timing[m][(offset - CCI_Mm_TIMING(m)) / 4] = val;
            return;
        }
        for (n = 0; n < SM8250_CCI_QUEUES; n++) {
            Sm8250CciQueue *q = &s->master[m].queue[n];
            uint32_t cap = n ? s->q1_words : s->q0_words;
            if (offset == CCI_Qn_LOAD_DATA(m, n)) {
                if (q->cur_cnt >= cap ||
                    q->cur_cnt >= SM8250_CCI_QUEUE_MAX_WORDS) {
                    s->irq_status[0] |= CCI_ST_OVER(m, n);
                    cci_update_irq(s);
                } else {
                    q->words[q->cur_cnt++] = val;
                }
                return;
            }
            if (offset == CCI_Qn_EXEC_CNT(m, n)) {
                q->exec_cnt = val;
                return;
            }
        }
    }
    switch (offset) {
    case CCI_RESET_CMD:
        if (val & CCI_RESET_M0_MASK) {
            cci_reset_master(s, 0);
        }
        if (val & CCI_RESET_M1_MASK) {
            cci_reset_master(s, 1);
        }
        if (val) {
            s->irq_status[0] |= CCI_ST_RST_DONE;
        }
        break;
    case CCI_QUEUE_START:
        for (m = 0; m < SM8250_CCI_MASTERS; m++) {
            for (n = 0; n < SM8250_CCI_QUEUES; n++) {
                if (val & (1u << (m * 2 + n))) {
                    cci_exec_queue(s, m, n);
                }
            }
        }
        break;
    case CCI_HALT_REQ:
        for (m = 0; m < SM8250_CCI_MASTERS; m++) {
            if (val & (1u << m)) {
                cci_reset_master(s, m);
                s->irq_status[0] |= CCI_ST_HALT_ACK(m);
            }
        }
        break;
    case CCI_IRQ_MASK_0:  s->irq_mask[0] = val; break;
    case CCI_IRQ_CLEAR_0: s->irq_clear[0] = val; break;
    case CCI_IRQ_MASK_1:  s->irq_mask[1] = val; break;
    case CCI_IRQ_CLEAR_1: s->irq_clear[1] = val; break;
    case CCI_IRQ_GLOBAL_CLEAR:
        if (val & 1) {
            s->irq_status[0] &= ~s->irq_clear[0];
            s->irq_status[1] &= ~s->irq_clear[1];
            s->irq_clear[0] = s->irq_clear[1] = 0;
        }
        break;
    default:
        if (offset < SM8250_CCI_MMIO_SIZE && !(offset & 3)) {
            s->spare[offset / 4] = val;
            qemu_log_mask(LOG_UNIMP, "sm8250-cci: write off=0x%"
                          HWADDR_PRIx " val=0x%" PRIx64 "\n", offset, val);
            return;
        }
        qemu_log_mask(LOG_UNIMP, "sm8250-cci: write off=0x%" HWADDR_PRIx
                      " size=%u\n", offset, size);
        return;
    }
    cci_update_irq(s);
}

static const MemoryRegionOps cci_ops = {
    .read = cci_read,
    .write = cci_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .impl = { .min_access_size = 4, .max_access_size = 4 },
};

/* Parse "0x10, 0x20" style lists.  Returns count or -1. */
static int parse_u32_list(const char *str, uint32_t *out, int max)
{
    int count = 0;
    const char *p = str;
    if (!str || !*str) {
        return 0;
    }
    while (*p) {
        char *end;
        long v = strtol(p, &end, 0);
        if (end == p || count >= max) {
            return -1;
        }
        out[count++] = v;
        p = end;
        while (*p == ' ' || *p == ',') {
            p++;
        }
    }
    return count;
}

static void cci_reset_hold(Object *obj, ResetType type)
{
    Sm8250CciState *s = SM8250_CCI(obj);
    unsigned i;
    for (i = 0; i < SM8250_CCI_MASTERS; i++) {
        cci_reset_master(s, i);
    }
    for (i = 0; i < s->num_slaves; i++) {
        s->slaves[i].ptr = 0;   /* regfile retained across SoC reset */
    }
    s->irq_status[0] = s->irq_status[1] = 0;
    s->irq_clear[0] = s->irq_clear[1] = 0;
    /* Mainline waits for RST_DONE_ACK before programming MASK_0, so
     * the mask reset value must let it through.  UNVERIFIED. */
    s->irq_mask[0] = s->irq_mask[1] = 0xffffffffu;
    memset(s->timing, 0, sizeof(s->timing));
    memset(s->spare, 0, sizeof(s->spare));
    cci_update_irq(s);
}

static void cci_realize(DeviceState *dev, Error **errp)
{
    Sm8250CciState *s = SM8250_CCI(dev);
    uint32_t addrs[SM8250_CCI_MAX_SLAVES];
    int count, i;
    if (s->reg_addr_bytes != 1 && s->reg_addr_bytes != 2) {
        error_setg(errp, "sm8250-cci: reg-addr-bytes must be 1 or 2");
        return;
    }
    count = parse_u32_list(s->slaves_prop, addrs, SM8250_CCI_MAX_SLAVES);
    if (count < 0) {
        error_setg(errp, "sm8250-cci: bad slaves list '%s'",
                   s->slaves_prop ? s->slaves_prop : "");
        return;
    }
    s->num_slaves = count;
    for (i = 0; i < count; i++) {
        if (addrs[i] > 0x7f) {
            error_setg(errp, "sm8250-cci: slave addr 0x%x not 7-bit",
                       addrs[i]);
            return;
        }
        s->slaves[i].addr = addrs[i];
        /* Synthetic sensor chip-id at reg 0x0000, big-endian. */
        s->slaves[i].regs[0] = s->chip_id >> 8;
        s->slaves[i].regs[1] = s->chip_id & 0xff;
    }
    qemu_log_mask(LOG_UNIMP,
                  "sm8250-cci %s: %d synthetic sensor slave(s), "
                  "chip-id 0x%04x (model-defined)\n",
                  s->name_prop ? s->name_prop : "?", count, s->chip_id);
}

static void cci_init(Object *obj)
{
    Sm8250CciState *s = SM8250_CCI(obj);
    SysBusDevice *sbd = SYS_BUS_DEVICE(obj);
    memory_region_init_io(&s->iomem, obj, &cci_ops, s, TYPE_SM8250_CCI,
                          SM8250_CCI_MMIO_SIZE);
    sysbus_init_mmio(sbd, &s->iomem);
    sysbus_init_irq(sbd, &s->irq);
}

static const Property cci_props[] = {
    DEFINE_PROP_UINT32("hw-version", Sm8250CciState, hw_version,
                       (1u << 28) | (4u << 16)),
    DEFINE_PROP_UINT32("q0-words", Sm8250CciState, q0_words, 64),
    DEFINE_PROP_UINT32("q1-words", Sm8250CciState, q1_words, 16),
    DEFINE_PROP_UINT32("reg-addr-bytes", Sm8250CciState, reg_addr_bytes, 2),
    DEFINE_PROP_UINT32("chip-id", Sm8250CciState, chip_id, 0x8250),
    DEFINE_PROP_STRING("slaves", Sm8250CciState, slaves_prop),
    DEFINE_PROP_STRING("name", Sm8250CciState, name_prop),
};

static const VMStateDescription vmstate_cci_slave = {
    .name = "sm8250-cci/slave", .version_id = 1, .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT8(addr, Sm8250CciSlave),
        VMSTATE_UINT16(ptr, Sm8250CciSlave),
        VMSTATE_UINT8_ARRAY(regs, Sm8250CciSlave, 0x10000),
        VMSTATE_END_OF_LIST()
    }
};
static const VMStateDescription vmstate_cci_queue = {
    .name = "sm8250-cci/queue", .version_id = 1, .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32_ARRAY(words, Sm8250CciQueue,
                             SM8250_CCI_QUEUE_MAX_WORDS),
        VMSTATE_UINT32(cur_cnt, Sm8250CciQueue),
        VMSTATE_UINT32(exec_cnt, Sm8250CciQueue),
        VMSTATE_UINT32(cur_cmd, Sm8250CciQueue),
        VMSTATE_UINT32(report_status, Sm8250CciQueue),
        VMSTATE_UINT8(slave_addr, Sm8250CciQueue),
        VMSTATE_BOOL(slave_valid, Sm8250CciQueue),
        VMSTATE_END_OF_LIST()
    }
};
static const VMStateDescription vmstate_cci_master = {
    .name = "sm8250-cci/master", .version_id = 1, .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_STRUCT_ARRAY(queue, Sm8250CciMaster, SM8250_CCI_QUEUES,
                             1, vmstate_cci_queue, Sm8250CciQueue),
        VMSTATE_UINT8_ARRAY(fifo, Sm8250CciMaster,
                            SM8250_CCI_FIFO_MAX_BYTES),
        VMSTATE_UINT32(fifo_len, Sm8250CciMaster),
        VMSTATE_UINT32(fifo_pos, Sm8250CciMaster),
        VMSTATE_UINT32(rd_threshold, Sm8250CciMaster),
        VMSTATE_END_OF_LIST()
    }
};
static const VMStateDescription vmstate_cci = {
    .name = TYPE_SM8250_CCI, .version_id = 1, .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_STRUCT_ARRAY(master, Sm8250CciState, SM8250_CCI_MASTERS,
                             1, vmstate_cci_master, Sm8250CciMaster),
        VMSTATE_STRUCT_ARRAY(slaves, Sm8250CciState,
                             SM8250_CCI_MAX_SLAVES, 1, vmstate_cci_slave,
                             Sm8250CciSlave),
        VMSTATE_UINT32(num_slaves, Sm8250CciState),
        VMSTATE_UINT32_ARRAY(irq_status, Sm8250CciState, 2),
        VMSTATE_UINT32_ARRAY(irq_mask, Sm8250CciState, 2),
        VMSTATE_UINT32_ARRAY(irq_clear, Sm8250CciState, 2),
        VMSTATE_UINT32_2DARRAY(timing, Sm8250CciState,
                               SM8250_CCI_MASTERS, 6),
        VMSTATE_UINT32_ARRAY(spare, Sm8250CciState,
                             SM8250_CCI_MMIO_SIZE / 4),
        VMSTATE_END_OF_LIST()
    }
};

static void cci_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    ResettableClass *rc = RESETTABLE_CLASS(klass);
    dc->realize = cci_realize;
    dc->vmsd = &vmstate_cci;
    device_class_set_props(dc, cci_props);
    rc->phases.hold = cci_reset_hold;
}

/* ------------------------------------------------------------------ */
/* TLMM GPIO subset: pin stride 0x1000, ctl+0 io+4 intr_cfg+8         */
/* intr_status+0xc (mainline pinctrl-msm).  Exact kona ctl/intr_cfg   */
/* bit positions are UNVERIFIED; the subset below follows the         */
/* pinctrl-msm class layout (mux@2, pull@0, drv@6).                   */
/* ------------------------------------------------------------------ */
#define TLMM_CTL_OE     (1u << 9)
#define TLMM_INTR_EN    (1u << 0)
#define TLMM_INTR_POL   (1u << 1)   /* 1 = high/rising */
#define TLMM_INTR_DETECT_SHIFT 2    /* 0 = level, else edge */

static bool tlmm_pad_level(Sm8250TlmmState *s, unsigned pin)
{
    Sm8250TlmmPin *p = &s->pins[pin];
    return (p->ctl & TLMM_CTL_OE) ? p->out : p->in_level;
}

static void tlmm_update(Sm8250TlmmState *s)
{
    bool summary = false;
    unsigned i;
    for (i = 0; i < s->npins && i < SM8250_TLMM_MAX_PINS; i++) {
        if (s->pins[i].intr_status &&
            (s->pins[i].intr_cfg & TLMM_INTR_EN)) {
            summary = true;
        }
        if (s->pin_out) {
            qemu_set_irq(s->pin_out[i], tlmm_pad_level(s, i));
        }
    }
    qemu_set_irq(s->irq, summary);
}

static void tlmm_eval_level(Sm8250TlmmState *s, unsigned pin)
{
    Sm8250TlmmPin *p = &s->pins[pin];
    if (!(p->intr_cfg & TLMM_INTR_EN)) {
        return;
    }
    if (((p->intr_cfg >> TLMM_INTR_DETECT_SHIFT) & 3) == 0 &&
        p->in_level == !!(p->intr_cfg & TLMM_INTR_POL)) {
        p->intr_status = true;
    }
}

void sm8250_tlmm_set_input(Sm8250TlmmState *s, unsigned pin, bool level)
{
    Sm8250TlmmPin *p;
    if (pin >= s->npins || pin >= SM8250_TLMM_MAX_PINS) {
        return;
    }
    p = &s->pins[pin];
    if ((p->intr_cfg & TLMM_INTR_EN) && p->in_level != level) {
        /* Detection field: 0 level, 1 pos edge, 2 neg edge,
         * 3 dual edge (pinctrl-msm INTR_DECT_CTL_*); polarity
         * bit is set for every edge mode, not a level match.
         * Run143: WAKE# cfg 0x7b = neg edge, pad fell, status
         * must latch. */
        unsigned detect = (p->intr_cfg >> TLMM_INTR_DETECT_SHIFT) & 3;

        if (detect == 3 || (detect == 1 && level) ||
            (detect == 2 && !level)) {
            p->intr_status = true;
        }
    }
    p->in_level = level;
    tlmm_eval_level(s, pin);
    if (pin == 1 || pin == 3 || pin == 87) {
        error_report("sm8250-tlmm: pin %u in=%d cfg=0x%x "
                     "status=%d", pin, level, p->intr_cfg,
                     p->intr_status);
        /*
         * Wake-GPIO interrupts do not use TLMM intr_cfg:
         * stock DT irqdomain-map routes pin1->PDC84,
         * pin3->PDC82 and pin87 (PCIe2 WAKE#) ->PDC100;
         * qcom,pdc-ranges <0 480 94>, <94 609 31>, so GIC
         * SPI 564/562/615.  Without the WAKE# line the
         * stock pci-msm driver never enumerates RC2
         * (boot-option NO_PROBE_ENUMERATION, enumeration
         * on WAKE# falling edge only; run142 panic).
         * PDC enable/type
         * regs live in the apss-pdc ack regfile (kernel
         * writes IRQ_ENABLE_BANK/IRQ_i_CFG there); this
         * line follows the pad, GIC enable/type remain
         * the kernel's.  Quirk-gated, labelled.
         */
        if (s->pdc_gpio_wake) {
            qemu_set_irq(s->pdc_irq[pin == 87 ? 2 : pin == 3], level);
        }
    }
    tlmm_update(s);
}

bool sm8250_tlmm_pin_level(Sm8250TlmmState *s, unsigned pin)
{
    if (pin >= s->npins || pin >= SM8250_TLMM_MAX_PINS) {
        return false;
    }
    return tlmm_pad_level(s, pin);
}

bool sm8250_tlmm_pin_is_output(Sm8250TlmmState *s, unsigned pin)
{
    if (pin >= s->npins || pin >= SM8250_TLMM_MAX_PINS) {
        return false;
    }
    return !!(s->pins[pin].ctl & TLMM_CTL_OE);
}

static void tlmm_gpio_in(void *opaque, int line, int level)
{
    sm8250_tlmm_set_input(opaque, line, level);
}

/*
 * Kona TLMM tiles (run112 trace): pin registers live in
 * four tiles at +0x100000/+0x500000/+0x900000/+0xd00000
 * from the 0xf000000 base, pin*0x1000 within the tile
 * (pinctrl-msm MAX_NR_TILES, ctl_reg = REG_SIZE * id).
 * The flat pin*0x1000 decode dropped every guest pin
 * write as out of range, so eSoC/PERST/camera pins never
 * reached the model.  Tile assignment per pin is not
 * modelled: any tile addressing a pin drives that pin.
 * Offsets below the first tile keep the flat decode
 * (xPU window shares the base; qtest/fabric path).
 */
static unsigned tlmm_decode_pin(hwaddr offset)
{
    if (offset >= 0x100000) {
        return ((offset - 0x100000) % 0x400000) / 0x1000;
    }
    return offset / 0x1000;
}

static void tlmm_trace_first(Sm8250TlmmState *s, bool write,
                             hwaddr offset, uint64_t val)
{
    unsigned pin = tlmm_decode_pin(offset);
    unsigned block = offset / 0x10000;
    uint8_t bit = write ? 2 : 1;

    if (pin < SM8250_TLMM_MAX_PINS &&
        !(s->trace_pin[pin] & bit)) {
        s->trace_pin[pin] |= bit;
        error_report("sm8250-tlmm: first %s pin %u off=0x%"
                     HWADDR_PRIx " val=0x%" PRIx64,
                     write ? "write" : "read", pin, offset, val);
    }
    if (block < ARRAY_SIZE(s->trace_block) &&
        !(s->trace_block[block] & bit)) {
        s->trace_block[block] |= bit;
        error_report("sm8250-tlmm: first %s block 0x%x off=0x%"
                     HWADDR_PRIx " val=0x%" PRIx64,
                     write ? "write" : "read", block, offset, val);
    }
}

uint64_t sm8250_tlmm_mmio_read(Sm8250TlmmState *s, hwaddr offset,
                               unsigned size)
{
    unsigned pin = tlmm_decode_pin(offset);
    unsigned reg = offset % 0x1000;
    Sm8250TlmmPin *p;
    tlmm_trace_first(s, false, offset, 0);
    if (pin >= s->npins || pin >= SM8250_TLMM_MAX_PINS) {
        qemu_log_mask(LOG_UNIMP, "sm8250-tlmm: read pin %u off=0x%"
                      HWADDR_PRIx "\n", pin, offset);
        return 0;
    }
    p = &s->pins[pin];
    switch (reg) {
    case 0x0: return p->ctl;
    case 0x4: return tlmm_pad_level(s, pin) | (p->out << 1);
    case 0x8: return p->intr_cfg;
    case 0xc: return p->intr_status;
    case 0x10: case 0x14: case 0x18: case 0x1c:
        return p->spare[(reg - 0x10) / 4];
    default:
        qemu_log_mask(LOG_UNIMP, "sm8250-tlmm: read pin %u reg 0x%x\n",
                      pin, reg);
        return 0;
    }
}

void sm8250_tlmm_mmio_write(Sm8250TlmmState *s, hwaddr offset,
                            uint64_t val, unsigned size)
{
    unsigned pin = tlmm_decode_pin(offset);
    unsigned reg = offset % 0x1000;
    Sm8250TlmmPin *p;
    tlmm_trace_first(s, true, offset, val);
    if (pin >= s->npins || pin >= SM8250_TLMM_MAX_PINS) {
        qemu_log_mask(LOG_UNIMP, "sm8250-tlmm: write pin %u off=0x%"
                      HWADDR_PRIx " val=0x%" PRIx64 "\n", pin, offset, val);
        return;
    }
    p = &s->pins[pin];
    switch (reg) {
    case 0x0:
        if ((pin == 1 || pin == 3 || pin == 56 || pin == 57 ||
             pin == 85) && p->ctl != val) {
            error_report("sm8250-tlmm: pin %u ctl 0x%x -> 0x%"
                         PRIx64, pin, p->ctl, val);
        }
        p->ctl = val;
        break;
    case 0x4:
        if ((pin == 1 || pin == 3 || pin == 56 || pin == 57 ||
             pin == 85) && s->trace_io_val[pin] != val) {
            error_report("sm8250-tlmm: pin %u io write 0x%x "
                         "-> 0x%" PRIx64 " ctl=0x%x",
                         pin, s->trace_io_val[pin], val, p->ctl);
            s->trace_io_val[pin] = val;
        }
        p->out = !!(val & 2);
        break;
    case 0x8:
        if ((pin == 1 || pin == 3 || pin == 56 || pin == 57 ||
             pin == 85 || pin == 87) && p->intr_cfg != val) {
            error_report("sm8250-tlmm: pin %u intr_cfg 0x%x "
                         "-> 0x%" PRIx64 " in=%d status=%d",
                         pin, p->intr_cfg, val, p->in_level,
                         p->intr_status);
        }
        p->intr_cfg = val;
        tlmm_eval_level(s, pin);
        break;
    case 0xc:
        if (pin == 1 || pin == 3 || pin == 56 || pin == 57 ||
            pin == 85 || pin == 87) {
            error_report("sm8250-tlmm: pin %u intr_status write "
                         "0x%" PRIx64 " in=%d status=%d cfg=0x%x",
                         pin, val, p->in_level, p->intr_status,
                         p->intr_cfg);
        }
        /* Ack polarity is SoC-specific (intr_ack_high):
         * guest writes BIT(0) or 0 to clear.  Accept either;
         * run143 ack looped forever under W1C-only.  Level
         * sources re-latch via tlmm_eval_level. */
        p->intr_status = false;
        tlmm_eval_level(s, pin);
        break;
    case 0x10: case 0x14: case 0x18: case 0x1c:
        p->spare[(reg - 0x10) / 4] = val;
        break;
    default:
        qemu_log_mask(LOG_UNIMP, "sm8250-tlmm: write pin %u reg 0x%x "
                      "val=0x%" PRIx64 "\n", pin, reg, val);
        return;
    }
    tlmm_update(s);
}

static uint64_t tlmm_read(void *opaque, hwaddr offset, unsigned size)
{
    return sm8250_tlmm_mmio_read(opaque, offset, size);
}

static void tlmm_write(void *opaque, hwaddr offset, uint64_t val,
                       unsigned size)
{
    sm8250_tlmm_mmio_write(opaque, offset, val, size);
}

static const MemoryRegionOps tlmm_ops = {
    .read = tlmm_read,
    .write = tlmm_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .impl = { .min_access_size = 4, .max_access_size = 4 },
};

static void tlmm_reset_hold(Object *obj, ResetType type)
{
    Sm8250TlmmState *s = SM8250_TLMM(obj);
    memset(s->pins, 0, sizeof(s->pins));
    tlmm_update(s);
}

static void tlmm_realize(DeviceState *dev, Error **errp)
{
    Sm8250TlmmState *s = SM8250_TLMM(dev);
    int count;
    if (!s->npins || s->npins > SM8250_TLMM_MAX_PINS) {
        error_setg(errp, "sm8250-tlmm: npins must be 1..%d",
                   SM8250_TLMM_MAX_PINS);
        return;
    }
    count = parse_u32_list(s->cam_reset_pins_prop, s->cam_reset_pins,
                           SM8250_TLMM_MAX_PINS);
    if (count < 0) {
        error_setg(errp, "sm8250-tlmm: bad cam-reset-pins list");
        return;
    }
    s->num_cam_reset_pins = count;
    count = parse_u32_list(s->cam_clk_pins_prop, s->cam_clk_pins,
                           SM8250_TLMM_MAX_PINS);
    if (count < 0) {
        error_setg(errp, "sm8250-tlmm: bad cam-clk-pins list");
        return;
    }
    s->num_cam_clk_pins = count;
    s->pin_out = g_new0(qemu_irq, s->npins);
    qdev_init_gpio_out_named(dev, s->pin_out, "pin-out", s->npins);
    qdev_init_gpio_out_named(dev, s->pdc_irq, "pdc-irq", 3);
    qdev_init_gpio_in_named(dev, tlmm_gpio_in, "pin-in", s->npins);
}

static void tlmm_init(Object *obj)
{
    Sm8250TlmmState *s = SM8250_TLMM(obj);
    SysBusDevice *sbd = SYS_BUS_DEVICE(obj);
    memory_region_init_io(&s->iomem, obj, &tlmm_ops, s, TYPE_SM8250_TLMM,
                          SM8250_TLMM_MMIO_SIZE);
    sysbus_init_mmio(sbd, &s->iomem);
    sysbus_init_irq(sbd, &s->irq);
}

static const Property tlmm_props[] = {
    DEFINE_PROP_UINT32("npins", Sm8250TlmmState, npins, 176),
    DEFINE_PROP_STRING("cam-reset-pins", Sm8250TlmmState,
                       cam_reset_pins_prop),
    DEFINE_PROP_STRING("cam-clk-pins", Sm8250TlmmState, cam_clk_pins_prop),
    DEFINE_PROP_BOOL("pdc-gpio-wake", Sm8250TlmmState,
                     pdc_gpio_wake, false),
};

static const VMStateDescription vmstate_tlmm_pin = {
    .name = "sm8250-tlmm/pin", .version_id = 1, .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32(ctl, Sm8250TlmmPin),
        VMSTATE_UINT32(intr_cfg, Sm8250TlmmPin),
        VMSTATE_BOOL(out, Sm8250TlmmPin),
        VMSTATE_BOOL(in_level, Sm8250TlmmPin),
        VMSTATE_BOOL(intr_status, Sm8250TlmmPin),
        VMSTATE_END_OF_LIST()
    }
};
static const VMStateDescription vmstate_tlmm = {
    .name = TYPE_SM8250_TLMM, .version_id = 1, .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_STRUCT_ARRAY(pins, Sm8250TlmmState, SM8250_TLMM_MAX_PINS,
                             1, vmstate_tlmm_pin, Sm8250TlmmPin),
        VMSTATE_END_OF_LIST()
    }
};

static void tlmm_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    ResettableClass *rc = RESETTABLE_CLASS(klass);
    dc->realize = tlmm_realize;
    dc->vmsd = &vmstate_tlmm;
    device_class_set_props(dc, tlmm_props);
    rc->phases.hold = tlmm_reset_hold;
}

static const TypeInfo sm8250_cci_types[] = {
    {
        .name = TYPE_SM8250_CCI,
        .parent = TYPE_SYS_BUS_DEVICE,
        .instance_size = sizeof(Sm8250CciState),
        .instance_init = cci_init,
        .class_init = cci_class_init,
    },
    {
        .name = TYPE_SM8250_TLMM,
        .parent = TYPE_SYS_BUS_DEVICE,
        .instance_size = sizeof(Sm8250TlmmState),
        .instance_init = tlmm_init,
        .class_init = tlmm_class_init,
    },
};
DEFINE_TYPES(sm8250_cci_types)
