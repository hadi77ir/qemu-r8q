/*
 * QEMU Universal Flash Storage (UFS) Controller
 *
 * Copyright (c) 2023 Samsung Electronics Co., Ltd. All rights reserved.
 *
 * Written by Jeuk Kim <jeuk20.kim@samsung.com>
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

/**
 * Reference Specs: https://www.jedec.org/, 4.1
 *
 * Usage
 * -----
 *
 * Add options:
 *      -drive file=<file>,if=none,id=<drive_id>
 *      -device ufs,serial=<serial>,id=<bus_name>, \
 *              nutrs=<N[optional]>,nutmrs=<N[optional]>
 *      -device ufs-lu,drive=<drive_id>,bus=<bus_name>
 *
 * This file is the transport-independent core.  The PCI device
 * ("ufs") lives in ufs-pci.c and the SysBus device ("sysbus-ufs",
 * for SoC integration such as SM8250/kona) in ufs-sysbus.c; both
 * embed a UfsHc and attach logical units the same way, through a
 * bus named after the host controller's device id.
 */

#include "qemu/osdep.h"
#include "qapi/error.h"
#include "migration/vmstate.h"
#include "qemu/bitops.h"
#include "qemu/host-utils.h"
#include "qemu/error-report.h"
#include "qemu/aio.h"
#include "qemu/main-loop.h"
#include "scsi/constants.h"
#include "hw/core/irq.h"
#include "system/dma.h"
#include "trace.h"
#include "ufs.h"

/* The QEMU-UFS device follows spec version 4.1 */
#define UFS_SPEC_VER 0x0410
#define UFS_MAX_NUTRS 32
#define UFS_MAX_NUTMRS 8
#define UFS_MCQ_QCFGPTR 2

/* Each value represents the temperature in celsius as (value - 80) */
#define UFS_TEMPERATURE 120
#define UFS_TOO_HIGH_TEMP_BOUNDARY 160
#define UFS_TOO_LOW_TEMP_BOUNDARY 60

#define UFS_HID_DEFRAG_BATCH_DIV 10 /* ~10% of remaining per tick */
#define UFS_HID_PROGRESS_COMPLETE 100

/*
 * Strict-validation ordering FSM (spec section 4.1): reset ->
 * HCE enabled -> link up (DME_LINK_STARTUP) -> transfer list
 * running.  Transitions are permissive where hardware is (HCE
 * clear resets from anywhere, list stop returns to link-up);
 * the S2 rules are doorbell/UIC before enable, checked against
 * current state so the pre-enabled stock state is legal.
 */
enum {
    UFS_STRICT_RESET = 0,
    UFS_STRICT_ENABLED,
    UFS_STRICT_LINK_UP,
    UFS_STRICT_RUNNING,
};
static const char *const ufs_strict_state_names[] = {
    "reset", "enabled", "link-up", "running",
};
static const uint64_t ufs_strict_allowed[] = {
    [UFS_STRICT_RESET] = (1ULL << UFS_STRICT_ENABLED) |
                         (1ULL << UFS_STRICT_LINK_UP),
    [UFS_STRICT_ENABLED] = (1ULL << UFS_STRICT_RESET) |
                           (1ULL << UFS_STRICT_LINK_UP) |
                           (1ULL << UFS_STRICT_RUNNING),
    [UFS_STRICT_LINK_UP] = (1ULL << UFS_STRICT_RESET) |
                           (1ULL << UFS_STRICT_ENABLED) |
                           (1ULL << UFS_STRICT_RUNNING),
    [UFS_STRICT_RUNNING] = (1ULL << UFS_STRICT_RESET) |
                           (1ULL << UFS_STRICT_LINK_UP),
};

static void ufs_exec_req(UfsRequest *req);
static void ufs_clear_req(UfsRequest *req);
static void ufs_process_req(void *opaque);
static void ufs_sendback_req(void *opaque);

static inline uint64_t ufs_mcq_reg_addr(UfsHc *u, int qid)
{
    /* Submission Queue MCQ Registers offset (400h) */
    return (UFS_MCQ_QCFGPTR * 0x200) + qid * 0x40;
}

static inline uint64_t ufs_mcq_op_reg_addr(UfsHc *u, int qid)
{
    /* MCQ Operation & Runtime Registers offset (1000h) */
    return UFS_MCQ_OPR_START + qid * 48;
}

static inline uint64_t ufs_reg_size(UfsHc *u)
{
    /* Total UFS HCI Register size in bytes */
    return ufs_mcq_op_reg_addr(u, 0) + sizeof(u->mcq_op_reg);
}

static inline bool ufs_is_mcq_reg(UfsHc *u, uint64_t addr, unsigned size)
{
    uint64_t mcq_reg_addr;

    if (!u->params.mcq) {
        return false;
    }

    mcq_reg_addr = ufs_mcq_reg_addr(u, 0);
    return (addr >= mcq_reg_addr &&
            addr + size <= mcq_reg_addr + sizeof(u->mcq_reg));
}

static inline bool ufs_is_mcq_op_reg(UfsHc *u, uint64_t addr, unsigned size)
{
    uint64_t mcq_op_reg_addr;

    if (!u->params.mcq) {
        return false;
    }

    mcq_op_reg_addr = ufs_mcq_op_reg_addr(u, 0);
    return (addr >= mcq_op_reg_addr &&
            addr + size <= mcq_op_reg_addr + sizeof(u->mcq_op_reg));
}

static MemTxResult ufs_addr_read(UfsHc *u, hwaddr addr, void *buf, int size)
{
    hwaddr hi = addr + size - 1;

    if (hi < addr) {
        r8q_strict_check_dma(u->strict_origin_pc, "ufs",
                             "dma-overflow", "DMA", 0, addr, size, 1,
                             0, 0, R8Q_STRICT_S2,
                             "descriptor DMA range wraps the "
                             "address space; hw faults the transfer");
        return MEMTX_DECODE_ERROR;
    }

    if (!FIELD_EX32(u->reg.cap, CAP, 64AS) && (hi >> 32)) {
        r8q_strict_check_dma(u->strict_origin_pc, "ufs",
                             "dma-range", "DMA", 0, addr, size, 1,
                             0, 1ULL << 32, R8Q_STRICT_S2,
                             "CAP.64AS=0: DMA above 4 GiB is not "
                             "decoded by the host controller");
        return MEMTX_DECODE_ERROR;
    }

    return dma_memory_read(u->dma_as, addr, buf, size,
                           MEMTXATTRS_UNSPECIFIED);
}

static MemTxResult ufs_addr_write(UfsHc *u, hwaddr addr, const void *buf,
                                  int size)
{
    hwaddr hi = addr + size - 1;
    if (hi < addr) {
        r8q_strict_check_dma(u->strict_origin_pc, "ufs",
                             "dma-overflow", "DMA", 0, addr, size, 1,
                             0, 0, R8Q_STRICT_S2,
                             "descriptor DMA range wraps the "
                             "address space; hw faults the transfer");
        return MEMTX_DECODE_ERROR;
    }

    if (!FIELD_EX32(u->reg.cap, CAP, 64AS) && (hi >> 32)) {
        r8q_strict_check_dma(u->strict_origin_pc, "ufs",
                             "dma-range", "DMA", 0, addr, size, 1,
                             0, 1ULL << 32, R8Q_STRICT_S2,
                             "CAP.64AS=0: DMA above 4 GiB is not "
                             "decoded by the host controller");
        return MEMTX_DECODE_ERROR;
    }

    return dma_memory_write(u->dma_as, addr, buf, size,
                            MEMTXATTRS_UNSPECIFIED);
}

static inline hwaddr ufs_get_utrd_addr(UfsHc *u, uint32_t slot)
{
    hwaddr utrl_base_addr = (((hwaddr)u->reg.utrlbau) << 32) + u->reg.utrlba;
    hwaddr utrd_addr = utrl_base_addr + slot * sizeof(UtpTransferReqDesc);

    return utrd_addr;
}

static inline hwaddr ufs_get_req_upiu_base_addr(const UtpTransferReqDesc *utrd)
{
    uint32_t cmd_desc_base_addr_lo =
        le32_to_cpu(utrd->command_desc_base_addr_lo);
    uint32_t cmd_desc_base_addr_hi =
        le32_to_cpu(utrd->command_desc_base_addr_hi);

    return (((hwaddr)cmd_desc_base_addr_hi) << 32) + cmd_desc_base_addr_lo;
}

static inline hwaddr ufs_get_rsp_upiu_base_addr(const UtpTransferReqDesc *utrd)
{
    hwaddr req_upiu_base_addr = ufs_get_req_upiu_base_addr(utrd);
    uint32_t rsp_upiu_byte_off =
        le16_to_cpu(utrd->response_upiu_offset) * sizeof(uint32_t);
    return req_upiu_base_addr + rsp_upiu_byte_off;
}

static MemTxResult ufs_dma_read_utrd(UfsRequest *req)
{
    UfsHc *u = req->hc;
    hwaddr utrd_addr = ufs_get_utrd_addr(u, req->slot);
    MemTxResult ret;

    ret = ufs_addr_read(u, utrd_addr, &req->utrd, sizeof(req->utrd));
    if (ret) {
        trace_ufs_err_dma_read_utrd(req->slot, utrd_addr);
    }
    return ret;
}

static MemTxResult ufs_dma_read_req_upiu(UfsRequest *req)
{
    UfsHc *u = req->hc;
    hwaddr req_upiu_base_addr = ufs_get_req_upiu_base_addr(&req->utrd);
    UtpUpiuReq *req_upiu = &req->req_upiu;
    uint32_t copy_size;
    uint16_t data_segment_length;
    MemTxResult ret;

    /*
     * To know the size of the req_upiu, we need to read the
     * data_segment_length in the header first.
     */
    ret = ufs_addr_read(u, req_upiu_base_addr, &req_upiu->header,
                        sizeof(UtpUpiuHeader));
    if (ret) {
        trace_ufs_err_dma_read_req_upiu(req->slot, req_upiu_base_addr);
        return ret;
    }
    data_segment_length = be16_to_cpu(req_upiu->header.data_segment_length);

    copy_size = sizeof(UtpUpiuHeader) + UFS_TRANSACTION_SPECIFIC_FIELD_SIZE +
                data_segment_length;

    if (copy_size > sizeof(req->req_upiu)) {
        copy_size = sizeof(req->req_upiu);
    }

    ret = ufs_addr_read(u, req_upiu_base_addr, &req->req_upiu, copy_size);
    if (ret) {
        trace_ufs_err_dma_read_req_upiu(req->slot, req_upiu_base_addr);
    }
    return ret;
}

static MemTxResult ufs_dma_read_prdt(UfsRequest *req)
{
    UfsHc *u = req->hc;
    uint16_t prdt_len = le16_to_cpu(req->utrd.prd_table_length);
    uint16_t prdt_byte_off =
        le16_to_cpu(req->utrd.prd_table_offset) * sizeof(uint32_t);
    uint32_t prdt_size = prdt_len * sizeof(UfshcdSgEntry);
    g_autofree UfshcdSgEntry *prd_entries = NULL;
    hwaddr req_upiu_base_addr, prdt_base_addr;
    int err;

    assert(!req->sg);

    if (prdt_size == 0) {
        return MEMTX_OK;
    }
    prd_entries = g_new(UfshcdSgEntry, prdt_size);

    req_upiu_base_addr = ufs_get_req_upiu_base_addr(&req->utrd);
    prdt_base_addr = req_upiu_base_addr + prdt_byte_off;

    err = ufs_addr_read(u, prdt_base_addr, prd_entries, prdt_size);
    if (err) {
        trace_ufs_err_dma_read_prdt(req->slot, prdt_base_addr);
        return err;
    }

    req->sg = g_malloc0(sizeof(QEMUSGList));
    qemu_sglist_init(req->sg, u->dev, prdt_len, u->dma_as);
    req->data_len = 0;

    for (uint16_t i = 0; i < prdt_len; ++i) {
        hwaddr data_dma_addr = le64_to_cpu(prd_entries[i].addr);
        uint32_t data_byte_count =
            (le32_to_cpu(prd_entries[i].size) & 0x3ffff) + 1;
        qemu_sglist_add(req->sg, data_dma_addr, data_byte_count);
        req->data_len += data_byte_count;
    }
    return MEMTX_OK;
}

/*
 * Fit the SG list built from the PRDT to the len bytes that the command of
 * req moves: keep only the first len bytes of a longer list. Return false if
 * the PRDT describes fewer than len bytes.
 */
bool ufs_fit_data_buffer(UfsRequest *req, uint64_t len)
{
    QEMUSGList *prdt_sg = req->sg;
    uint64_t prdt_size = prdt_sg ? prdt_sg->size : 0;
    QEMUSGList *sg;
    int i;

    if (prdt_size < len) {
        trace_ufs_err_mismatch_data_buf(req->slot,
                                        req->req_upiu.header.task_tag, len,
                                        prdt_size);
        return false;
    }
    if (prdt_size == len) {
        return true;
    }

    sg = g_new0(QEMUSGList, 1);
    qemu_sglist_init(sg, prdt_sg->dev, prdt_sg->nsg, prdt_sg->as);
    for (i = 0; i < prdt_sg->nsg && sg->size < len; i++) {
        qemu_sglist_add(sg, prdt_sg->sg[i].base,
                        MIN(prdt_sg->sg[i].len, len - sg->size));
    }
    qemu_sglist_destroy(prdt_sg);
    g_free(prdt_sg);
    req->sg = sg;
    req->data_len = sg->size;
    return true;
}

static MemTxResult ufs_dma_read_upiu(UfsRequest *req)
{
    MemTxResult ret;

    /*
     * In case of MCQ, UTRD has already been read from a SQ, so skip it.
     */
    if (!ufs_mcq_req(req)) {
        ret = ufs_dma_read_utrd(req);
        if (ret) {
            return ret;
        }
    }

    ret = ufs_dma_read_req_upiu(req);
    if (ret) {
        return ret;
    }

    ret = ufs_dma_read_prdt(req);
    if (ret) {
        return ret;
    }

    return 0;
}

static MemTxResult ufs_dma_write_utrd(UfsRequest *req)
{
    UfsHc *u = req->hc;
    hwaddr utrd_addr = ufs_get_utrd_addr(u, req->slot);
    MemTxResult ret;

    ret = ufs_addr_write(u, utrd_addr, &req->utrd, sizeof(req->utrd));
    if (ret) {
        trace_ufs_err_dma_write_utrd(req->slot, utrd_addr);
    }
    return ret;
}

static MemTxResult ufs_dma_write_rsp_upiu(UfsRequest *req)
{
    UfsHc *u = req->hc;
    hwaddr rsp_upiu_base_addr = ufs_get_rsp_upiu_base_addr(&req->utrd);
    uint32_t rsp_upiu_byte_len =
        le16_to_cpu(req->utrd.response_upiu_length) * sizeof(uint32_t);
    uint16_t data_segment_length =
        be16_to_cpu(req->rsp_upiu.header.data_segment_length);
    uint32_t copy_size = sizeof(UtpUpiuHeader) +
                         UFS_TRANSACTION_SPECIFIC_FIELD_SIZE +
                         data_segment_length;
    MemTxResult ret;

    if (copy_size > rsp_upiu_byte_len) {
        copy_size = rsp_upiu_byte_len;
    }

    if (copy_size > sizeof(req->rsp_upiu)) {
        copy_size = sizeof(req->rsp_upiu);
    }

    ret = ufs_addr_write(u, rsp_upiu_base_addr, &req->rsp_upiu, copy_size);
    if (ret) {
        trace_ufs_err_dma_write_rsp_upiu(req->slot, rsp_upiu_base_addr);
    }
    return ret;
}

static MemTxResult ufs_dma_write_upiu(UfsRequest *req)
{
    MemTxResult ret;

    ret = ufs_dma_write_rsp_upiu(req);
    if (ret) {
        return ret;
    }

    return ufs_dma_write_utrd(req);
}

static void ufs_irq_check(UfsHc *u)
{
    /*
     * u->irq is pci_allocate_irq() on PCI (whose handler is exactly
     * pci_irq_assert()/deassert()) and the SysBus IRQ line on SysBus,
     * so driving it directly covers both transports.
     */
    if (!u->irq) {
        return;
    }

    if ((u->reg.is & UFS_INTR_MASK) & u->reg.ie) {
        trace_ufs_irq_raise();
        qemu_set_irq(u->irq, 1);
    } else {
        trace_ufs_irq_lower();
        qemu_set_irq(u->irq, 0);
    }
}

static bool ufs_any_outstanding(UfsHc *u)
{
    int slot;

    for (slot = 0; slot < u->params.nutrs; slot++) {
        UfsRequestState state = u->req_list[slot].state;

        if (state == UFS_REQUEST_READY || state == UFS_REQUEST_RUNNING ||
            state == UFS_REQUEST_COMPLETE) {
            return true;
        }
    }
    return false;
}

/*
 * sync-completion: the doorbell write does not return until every
 * transfer-list request has been sent back (UTRLDBR cleared,
 * UTRLCNR/IS.UTRCS set, response DMA visible).  Boot firmware
 * (SBL1/ABL) polls IS.UTRCS against a timer that runs on host
 * wall time; under CPU throttling the vCPU can be descheduled
 * between two polls for longer than the firmware timeout while
 * the doorbell/complete bottom halves and the block completion
 * are still queued on the main loop, so an identical boot
 * nondeterministically times out (boot_sdcc_coldplug.c:326,
 * boot_elf_loader.c) even though the request completes moments
 * later.  Completing before the write returns removes host
 * scheduling from the guest-visible latency entirely; the guest
 * already handles completion visible at its first IS poll.
 *
 * The vCPU thread cannot aio_poll() the main AioContext (it is
 * not its home thread), so it sleeps on sync_cond with the BQL
 * released, letting the main loop run the block completion and
 * the sendback, which broadcasts sync_cond.  A doorbell written
 * from the main thread itself (qtest) polls the context instead.
 */
static void ufs_wait_sync_completion(UfsHc *u)
{
    if (qemu_in_main_thread()) {
        while (ufs_any_outstanding(u)) {
            aio_poll(qemu_get_aio_context(), true);
        }
    } else {
        while (ufs_any_outstanding(u)) {
            qemu_cond_wait_bql(&u->sync_cond);
        }
    }
}

/*
 * @val is the set of newly rung doorbell bits; the caller has
 * already set them in UTRLDBR, so a synchronous sendback clearing
 * a bit is not undone by the caller afterwards (that ordering bug
 * left the bit stuck set and masked every later request on the
 * slot when synchronous completion was first tried).
 */
static void ufs_process_db(UfsHc *u, uint32_t val)
{
    DECLARE_BITMAP(doorbell, UFS_MAX_NUTRS);
    uint32_t slot;
    uint32_t nutrs = u->params.nutrs;
    UfsRequest *req;

    if (!val) {
        return;
    }

    u->strict_origin_pc = r8q_strict_guest_pc();
    if (!FIELD_EX32(u->reg.hce, HCE, HCE)) {
        r8q_strict_fsm_expect(&u->strict_fsm,
                              (1ULL << UFS_STRICT_ENABLED) |
                              (1ULL << UFS_STRICT_LINK_UP) |
                              (1ULL << UFS_STRICT_RUNNING),
                              "doorbell-before-enable", "UTRLDBR",
                              A_UTRLDBR, val);
    }
    if (nutrs < 32 && (val >> nutrs)) {
        r8q_strict_check_reserved("ufs", "doorbell-slot-range",
                                  "UTRLDBR", A_UTRLDBR, val,
                                  (1u << nutrs) - 1,
                                  "UTRLDBR bits beyond CAP.NUTRS "
                                  "have no slot; hw ignores them");
    }

    doorbell[0] = val;
    slot = find_first_bit(doorbell, nutrs);

    while (slot < nutrs) {
        req = &u->req_list[slot];
        if (req->state != UFS_REQUEST_IDLE) {
            /*
             * Guest rang a busy/errored slot: drop this bit
             * instead of leaving it set in UTRLDBR (which would
             * mask the slot forever) or abandoning the other
             * slots rung in the same write.
             */
            if (req->state == UFS_REQUEST_ERROR) {
                trace_ufs_err_utrl_slot_error(req->slot);
            } else {
                trace_ufs_err_utrl_slot_busy(req->slot);
            }
            r8q_strict_violation_pc(u->strict_origin_pc,
                                    R8Q_STRICT_KIND_ORDERING,
                                    R8Q_STRICT_S2, "ufs",
                                    "doorbell-busy-slot", "UTRLDBR",
                                    A_UTRLDBR, 0, 1u << slot,
                                    "slot already RUNNING: hw "
                                    "ignores the second doorbell; "
                                    "guest must wait for UTRCS/UTRLCNR");
            u->reg.utrldbr &= ~(1u << slot);
            slot = find_next_bit(doorbell, nutrs, slot + 1);
            continue;
        }

        trace_ufs_process_db(slot);
        req->state = UFS_REQUEST_READY;
        slot = find_next_bit(doorbell, nutrs, slot + 1);
    }

    if (u->params.sync_completion) {
        ufs_process_req(u);
        ufs_wait_sync_completion(u);
    } else {
        qemu_bh_schedule(u->doorbell_bh);
    }
}

/*
 * Return canned PA layer attribute values. The emulated link has no PHY,
 * so these are purely declarative: a single lane in HS-Gear 4, FAST_MODE.
 */
static uint32_t ufs_uic_dme_get_value(uint16_t attr_id)
{
    switch (attr_id) {
    case UFS_ATTR_PA_AVAILTXDATALANES:
    case UFS_ATTR_PA_AVAILRXDATALANES:
    case UFS_ATTR_PA_CONNECTEDTXDATALANES:
    case UFS_ATTR_PA_CONNECTEDRXDATALANES:
        return 1;
    case UFS_ATTR_PA_MAXRXHSGEAR:
    case UFS_ATTR_PA_MAXRXPWMGEAR:
        return 4;
    case UFS_ATTR_PA_PWRMODE:
        return (1 << 4) | 1;
    case 0x0041: /* M-TX FSM state: HIBERN8 */
    case 0x00c1: /* M-RX FSM state: HIBERN8 */
        return 1;
    default:
        return 0;
    }
}

static void ufs_process_uiccmd(UfsHc *u, uint32_t val)
{
    uint16_t attr_id;

    trace_ufs_process_uiccmd(val, u->reg.ucmdarg1, u->reg.ucmdarg2,
                             u->reg.ucmdarg3);
    /*
     * Only the essential uic commands for running drivers on Linux and Windows
     * are implemented.
     */
    if (!FIELD_EX32(u->reg.hce, HCE, HCE)) {
        r8q_strict_fsm_expect(&u->strict_fsm,
                              (1ULL << UFS_STRICT_ENABLED) |
                              (1ULL << UFS_STRICT_LINK_UP) |
                              (1ULL << UFS_STRICT_RUNNING),
                              "uic-before-enable", "UICCMD",
                              A_UICCMD, val);
    }
    switch (val) {
    case UFS_UIC_CMD_DME_LINK_STARTUP:
        r8q_strict_fsm_transition(&u->strict_fsm, UFS_STRICT_LINK_UP,
                                  "UICCMD", A_UICCMD);
        u->reg.hcs = FIELD_DP32(u->reg.hcs, HCS, DP, 1);
        u->reg.hcs = FIELD_DP32(u->reg.hcs, HCS, UTRLRDY, 1);
        u->reg.hcs = FIELD_DP32(u->reg.hcs, HCS, UTMRLRDY, 1);
        u->reg.ucmdarg2 = UFS_UIC_CMD_RESULT_SUCCESS;
        break;
    case UFS_UIC_CMD_DME_GET:
    case UFS_UIC_CMD_DME_PEER_GET:
        attr_id = (u->reg.ucmdarg1 >> 16) & 0xFFFF;
        u->reg.ucmdarg3 = ufs_uic_dme_get_value(attr_id);
        u->reg.ucmdarg2 = UFS_UIC_CMD_RESULT_SUCCESS;
        break;
    case UFS_UIC_CMD_DME_SET:
    case UFS_UIC_CMD_DME_PEER_SET:
        attr_id = (u->reg.ucmdarg1 >> 16) & 0xFFFF;
        u->reg.ucmdarg2 = UFS_UIC_CMD_RESULT_SUCCESS;
        /* DME_SET(PA_PWRMODE) is a power-mode-change trigger. */
        if (val == UFS_UIC_CMD_DME_SET && attr_id == UFS_ATTR_PA_PWRMODE) {
            u->reg.is = FIELD_DP32(u->reg.is, IS, UPMS, 1);
            u->reg.hcs = FIELD_DP32(u->reg.hcs, HCS, UPMCRS, UFS_PWR_LOCAL);
        }
        break;
    /*
     * TODO: Revisit after PM implementation
     * Power Management is not supported in current QEMU-UFS,
     * So Write Booster's Flush during Hibern8 operation is also remained
     * as not considered.
     */
    case UFS_UIC_CMD_DME_HIBER_ENTER:
        u->reg.is = FIELD_DP32(u->reg.is, IS, UHES, 1);
        u->reg.hcs = FIELD_DP32(u->reg.hcs, HCS, UPMCRS, UFS_PWR_LOCAL);
        u->reg.ucmdarg2 = UFS_UIC_CMD_RESULT_SUCCESS;
        break;
    case UFS_UIC_CMD_DME_HIBER_EXIT:
        u->reg.is = FIELD_DP32(u->reg.is, IS, UHXS, 1);
        u->reg.hcs = FIELD_DP32(u->reg.hcs, HCS, UPMCRS, UFS_PWR_LOCAL);
        u->reg.ucmdarg2 = UFS_UIC_CMD_RESULT_SUCCESS;
        break;
    default:
        u->reg.ucmdarg2 = UFS_UIC_CMD_RESULT_FAILURE;
    }

    u->reg.is = FIELD_DP32(u->reg.is, IS, UCCS, 1);

    ufs_irq_check(u);
}

static void ufs_mcq_init_req(UfsHc *u, UfsRequest *req, UfsSq *sq)
{
    memset(req, 0, sizeof(*req));

    req->hc = u;
    req->state = UFS_REQUEST_IDLE;
    req->slot = UFS_INVALID_SLOT;
    req->sq = sq;
}

static void ufs_mcq_process_sq(void *opaque)
{
    UfsSq *sq = opaque;
    UfsHc *u = sq->u;
    UfsSqEntry sqe;
    UfsRequest *req;
    hwaddr addr;
    uint16_t head = ufs_mcq_sq_head(u, sq->sqid);
    int err;

    while (!(ufs_mcq_sq_empty(u, sq->sqid) || QTAILQ_EMPTY(&sq->req_list))) {
        addr = sq->addr + head;
        err = ufs_addr_read(sq->u, addr, (void *)&sqe, sizeof(sqe));
        if (err) {
            trace_ufs_err_dma_read_sq(sq->sqid, addr);
            return;
        }

        head = (head + sizeof(sqe)) % (sq->size * sizeof(sqe));
        ufs_mcq_update_sq_head(u, sq->sqid, head);

        req = QTAILQ_FIRST(&sq->req_list);
        QTAILQ_REMOVE(&sq->req_list, req, entry);

        ufs_mcq_init_req(sq->u, req, sq);
        memcpy(&req->utrd, &sqe, sizeof(req->utrd));

        req->state = UFS_REQUEST_RUNNING;
        ufs_exec_req(req);
    }
}

static void ufs_mcq_process_cq(void *opaque)
{
    UfsCq *cq = opaque;
    UfsHc *u = cq->u;
    UfsRequest *req, *next;
    MemTxResult ret;
    uint32_t tail = ufs_mcq_cq_tail(u, cq->cqid);

    QTAILQ_FOREACH_SAFE(req, &cq->req_list, entry, next)
    {
        if (ufs_mcq_cq_full(u, cq->cqid)) {
            break;
        }

        ufs_dma_write_rsp_upiu(req);

        /* UTRD/CQE are LE; round-trip through host to keep BE correct. */
        uint64_t ucdba =
            ((uint64_t)le32_to_cpu(req->utrd.command_desc_base_addr_hi)
             << 32ULL) |
            le32_to_cpu(req->utrd.command_desc_base_addr_lo);
        uint16_t resp_len = le16_to_cpu(req->utrd.response_upiu_length);
        uint16_t resp_off = le16_to_cpu(req->utrd.response_upiu_offset);
        uint16_t prdt_len = le16_to_cpu(req->utrd.prd_table_length);
        uint16_t prdt_off = le16_to_cpu(req->utrd.prd_table_offset);
        uint8_t status = le32_to_cpu(req->utrd.header.dword_2) & UFS_MASK_OCS;

        ucdba |= req->sq->sqid;
        req->cqe.utp_addr = cpu_to_le64(ucdba);
        req->cqe.resp_len = cpu_to_le16(resp_len);
        req->cqe.resp_off = cpu_to_le16(resp_off);
        req->cqe.prdt_len = cpu_to_le16(prdt_len);
        req->cqe.prdt_off = cpu_to_le16(prdt_off);
        req->cqe.status = status;
        req->cqe.error = 0;
        /*
         * From UFSHCI 4.1 the host derives the request tag from cqe.task_tag
         * rather than decoding it from utp_addr.
         */
        req->cqe.task_tag = req->req_upiu.header.task_tag;
        req->cqe.lun = req->req_upiu.header.lun;

        ret = ufs_addr_write(u, cq->addr + tail, &req->cqe, sizeof(req->cqe));
        if (ret) {
            trace_ufs_err_dma_write_cq(cq->cqid, cq->addr + tail);
        }
        QTAILQ_REMOVE(&cq->req_list, req, entry);

        tail = (tail + sizeof(req->cqe)) % (cq->size * sizeof(req->cqe));
        ufs_mcq_update_cq_tail(u, cq->cqid, tail);

        if (QTAILQ_EMPTY(&req->sq->req_list) &&
            !ufs_mcq_sq_empty(u, req->sq->sqid)) {
            /* Dequeueing from SQ was blocked due to lack of free requests */
            qemu_bh_schedule(req->sq->bh);
        }

        ufs_clear_req(req);
        QTAILQ_INSERT_TAIL(&req->sq->req_list, req, entry);
    }

    if (!ufs_mcq_cq_empty(u, cq->cqid)) {
        u->mcq_op_reg[cq->cqid].cq_int.is =
            FIELD_DP32(u->mcq_op_reg[cq->cqid].cq_int.is, CQIS, TEPS, 1);

        u->reg.is = FIELD_DP32(u->reg.is, IS, CQES, 1);
        ufs_irq_check(u);
    }
}

static bool ufs_mcq_create_sq(UfsHc *u, uint8_t qid, uint32_t attr)
{
    UfsMcqReg *reg = &u->mcq_reg[qid];
    UfsSq *sq;
    uint8_t cqid = FIELD_EX32(attr, SQATTR, CQID);
    uint16_t qsize =
        ((FIELD_EX32(attr, SQATTR, SIZE) + 1) << 2) / sizeof(UfsSqEntry);

    if (qid >= u->params.mcq_maxq) {
        trace_ufs_err_mcq_create_sq_invalid_sqid(qid);
        return false;
    }

    if (u->sq[qid]) {
        trace_ufs_err_mcq_create_sq_already_exists(qid);
        return false;
    }

    if (cqid >= u->params.mcq_maxq) {
        trace_ufs_err_mcq_create_sq_invalid_cqid(cqid);
        return false;
    }

    if (!u->cq[cqid]) {
        trace_ufs_err_mcq_create_sq_invalid_cqid(cqid);
        return false;
    }

    if (!qsize) {
        trace_ufs_err_mcq_create_sq_invalid_size(qid);
        return false;
    }

    sq = g_malloc0(sizeof(*sq));
    sq->u = u;
    sq->sqid = qid;
    sq->cq = u->cq[cqid];
    sq->addr = ((uint64_t)reg->squba << 32) | reg->sqlba;
    sq->size = qsize;

    sq->bh = qemu_bh_new_guarded(ufs_mcq_process_sq, sq,
                                 &u->dev->mem_reentrancy_guard);
    sq->req = g_new0(UfsRequest, sq->size);
    QTAILQ_INIT(&sq->req_list);
    for (int i = 0; i < sq->size; i++) {
        ufs_mcq_init_req(u, &sq->req[i], sq);
        QTAILQ_INSERT_TAIL(&sq->req_list, &sq->req[i], entry);
    }

    u->sq[qid] = sq;

    trace_ufs_mcq_create_sq(sq->sqid, sq->cq->cqid, sq->addr, sq->size);
    return true;
}

static bool ufs_mcq_sq_has_outstanding_req(UfsSq *sq)
{
    UfsRequest *req;
    uint16_t free_reqs = 0;

    QTAILQ_FOREACH(req, &sq->req_list, entry)
    {
        free_reqs++;
    }

    return free_reqs != sq->size;
}

static void ufs_mcq_free_sq(UfsSq *sq)
{
    qemu_bh_delete(sq->bh);

    for (int i = 0; i < sq->size; i++) {
        ufs_clear_req(&sq->req[i]);
    }

    g_free(sq->req);
    g_free(sq);
}

static bool ufs_mcq_delete_sq(UfsHc *u, uint8_t qid)
{
    UfsSq *sq;

    if (qid >= u->params.mcq_maxq) {
        trace_ufs_err_mcq_delete_sq_invalid_sqid(qid);
        return false;
    }

    if (!u->sq[qid]) {
        trace_ufs_err_mcq_delete_sq_not_exists(qid);
        return false;
    }

    sq = u->sq[qid];

    if (ufs_mcq_sq_has_outstanding_req(sq)) {
        trace_ufs_err_mcq_delete_sq_busy(qid);
        return false;
    }

    ufs_mcq_free_sq(sq);
    u->sq[qid] = NULL;
    return true;
}

static bool ufs_mcq_create_cq(UfsHc *u, uint8_t qid, uint32_t attr)
{
    UfsMcqReg *reg = &u->mcq_reg[qid];
    UfsCq *cq;
    uint16_t qsize =
        ((FIELD_EX32(attr, CQATTR, SIZE) + 1) << 2) / sizeof(UfsCqEntry);

    if (qid >= u->params.mcq_maxq) {
        trace_ufs_err_mcq_create_cq_invalid_cqid(qid);
        return false;
    }

    if (u->cq[qid]) {
        trace_ufs_err_mcq_create_cq_already_exists(qid);
        return false;
    }

    if (!qsize) {
        trace_ufs_err_mcq_create_cq_invalid_size(qid);
        return false;
    }

    cq = g_malloc0(sizeof(*cq));
    cq->u = u;
    cq->cqid = qid;
    cq->addr = ((uint64_t)reg->cquba << 32) | reg->cqlba;
    cq->size = qsize;

    cq->bh = qemu_bh_new_guarded(ufs_mcq_process_cq, cq,
                                 &u->dev->mem_reentrancy_guard);
    QTAILQ_INIT(&cq->req_list);

    u->cq[qid] = cq;

    trace_ufs_mcq_create_cq(cq->cqid, cq->addr, cq->size);
    return true;
}

static void ufs_mcq_free_cq(UfsCq *cq)
{
    qemu_bh_delete(cq->bh);
    g_free(cq);
}

static bool ufs_mcq_delete_cq(UfsHc *u, uint8_t qid)
{
    UfsCq *cq;

    if (qid >= u->params.mcq_maxq) {
        trace_ufs_err_mcq_delete_cq_invalid_cqid(qid);
        return false;
    }

    if (!u->cq[qid]) {
        trace_ufs_err_mcq_delete_cq_not_exists(qid);
        return false;
    }

    for (int i = 0; i < ARRAY_SIZE(u->sq); i++) {
        if (u->sq[i] && u->sq[i]->cq->cqid == qid) {
            trace_ufs_err_mcq_delete_cq_sq_not_deleted(i, qid);
            return false;
        }
    }

    cq = u->cq[qid];

    ufs_mcq_free_cq(cq);
    u->cq[qid] = NULL;
    return true;
}

static void ufs_write_reg(UfsHc *u, hwaddr offset, uint32_t data, unsigned size)
{
    switch (offset) {
    case A_IS:
        /* W1C ack: ack-all is harmless, reserved bits are not. */
        r8q_strict_check_irq_ack("ufs", "is-ack", "IS", offset, data,
                                 u->reg.is, UFS_INTR_MASK, false,
                                 "IS is write-1-to-clear over the "
                                 "defined interrupt bits only");
        u->reg.is &= ~data;
        ufs_irq_check(u);
        break;
    case A_IE:
        r8q_strict_check_reserved("ufs", "ie-reserved", "IE", offset,
                                  data, UFS_INTR_MASK,
                                  "IE enables only the defined IS "
                                  "sources; reserved bits ignored by hw");
        u->reg.ie = data;
        ufs_irq_check(u);
        break;
    case A_HCE:
        r8q_strict_check_reserved("ufs", "hce-reserved", "HCE",
                                  offset, data, 0x3,
                                  "HCE has HCE/CGE only; reserved "
                                  "bits ignored by hw");
        if (!FIELD_EX32(u->reg.hce, HCE, HCE) && FIELD_EX32(data, HCE, HCE)) {
            r8q_strict_fsm_transition(&u->strict_fsm,
                                      UFS_STRICT_ENABLED,
                                      "HCE", offset);
            u->reg.hcs = FIELD_DP32(u->reg.hcs, HCS, UCRDY, 1);
            u->reg.hce = FIELD_DP32(u->reg.hce, HCE, HCE, 1);
        } else if (FIELD_EX32(u->reg.hce, HCE, HCE) &&
                   !FIELD_EX32(data, HCE, HCE)) {
            r8q_strict_fsm_transition(&u->strict_fsm,
                                      UFS_STRICT_RESET, "HCE", offset);
            u->reg.hcs = 0;
            u->reg.hce = FIELD_DP32(u->reg.hce, HCE, HCE, 0);
        }
        break;
    case A_CAP:
    case A_MCQCAP:
    case A_VER:
    case A_HCPID:
    case A_HCMID:
    case A_HCS:
    case A_CCAP:
        r8q_strict_check_readonly("ufs", "ro-write", "CAP/VER/HCS",
                                  offset, data,
                                  "capability/ID/status registers "
                                  "are read-only; hw ignores writes");
        break;
    case A_UTRLBA:
        r8q_strict_check_reserved("ufs", "utrlba-align", "UTRLBA",
                                  offset, data, R_UTRLBA_UTRLBA_MASK,
                                  "UTP transfer list base is 1 KiB "
                                  "aligned; low bits are reserved");
        u->reg.utrlba = data & R_UTRLBA_UTRLBA_MASK;
        break;
    case A_UTRLBAU:
        u->reg.utrlbau = data;
        break;
    case A_UTRLDBR: {
        uint32_t new_db = data & ~u->reg.utrldbr;

        u->reg.utrldbr |= data;
        ufs_process_db(u, new_db);
        break;
    }
    case A_UTRLRSR:
        r8q_strict_check_reserved("ufs", "utrlrsr-reserved",
                                  "UTRLRSR", offset, data, 0x1,
                                  "UTRLRSR is run/stop bit0 only");
        if ((data & 1) && !(u->reg.utrlrsr & 1)) {
            uint64_t base = ((uint64_t)u->reg.utrlbau << 32) |
                            u->reg.utrlba;

            r8q_strict_check_dma(r8q_strict_guest_pc(), "ufs",
                                 "utrl-dma", "UTRLBA", A_UTRLBA,
                                 base,
                                 (uint64_t)u->params.nutrs *
                                     sizeof(UtpTransferReqDesc),
                                 1024, 0, 0, R8Q_STRICT_S2,
                                 "transfer list must be a non-null "
                                 "1 KiB-aligned DMA descriptor array");
            r8q_strict_fsm_transition(&u->strict_fsm,
                                      UFS_STRICT_RUNNING,
                                      "UTRLRSR", offset);
        } else if (!(data & 1) && (u->reg.utrlrsr & 1) &&
                   u->strict_fsm.state == UFS_STRICT_RUNNING) {
            r8q_strict_fsm_transition(&u->strict_fsm,
                                      UFS_STRICT_LINK_UP,
                                      "UTRLRSR", offset);
        }
        u->reg.utrlrsr = data;
        break;
    case A_UTRLCNR:
        r8q_strict_check_irq_ack("ufs", "utrlcnr-ack", "UTRLCNR",
                                 offset, data, u->reg.utrlcnr,
                                 u->params.nutrs < 32 ?
                                     ((1u << u->params.nutrs) - 1) :
                                     0xffffffffu,
                                 false,
                                 "UTRLCNR clears completion bits "
                                 "for CAP.NUTRS slots only");
        u->reg.utrlcnr &= ~data;
        break;
    case A_UTMRLBA:
        r8q_strict_check_reserved("ufs", "utmrlba-align", "UTMRLBA",
                                  offset, data, R_UTMRLBA_UTMRLBA_MASK,
                                  "task-management list base is "
                                  "1 KiB aligned; low bits reserved");
        u->reg.utmrlba = data & R_UTMRLBA_UTMRLBA_MASK;
        break;
    case A_UTMRLBAU:
        u->reg.utmrlbau = data;
        break;
    case A_UICCMD:
        ufs_process_uiccmd(u, data);
        break;
    case A_UCMDARG1:
        u->reg.ucmdarg1 = data;
        break;
    case A_UCMDARG2:
        u->reg.ucmdarg2 = data;
        break;
    case A_UCMDARG3:
        u->reg.ucmdarg3 = data;
        break;
    case A_CONFIG:
        r8q_strict_check_reserved("ufs", "config-reserved", "CONFIG",
                                  offset, data, 0x1,
                                  "CONFIG.QT is the only defined bit");
        u->reg.config = data;
        break;
    case A_MCQCONFIG:
        r8q_strict_check_reserved("ufs", "mcqconfig-reserved",
                                  "MCQCONFIG", offset, data, 0xff00,
                                  "MCQCONFIG.MAC (bits15:8) is the "
                                  "only defined field");
        u->reg.mcqconfig = data;
        break;
    case A_UTRLCLR:
    case A_UTMRLDBR:
    case A_UTMRLCLR:
    case A_UTMRLRSR:
        trace_ufs_err_unsupport_register_offset(offset);
        break;
    default:
        if (u->params.qcom_hw_version &&
            offset + 4 <= sizeof(u->reg) &&
            ((offset >= 0xc0 && offset < 0x100 && offset != 0xe4) ||
             (offset >= 0x200 && offset < 0x300))) {
            /*
             * Qualcomm vendor regs (+0xc0..+0xfc, ufs-qcom.h;
             * HW_VERSION +0xe4 read-only) and the crypto config
             * array (+0x200, CCAP config_array_ptr 2): plain
             * storage, RMW must read back (CFG1 dev_ref_clk
             * BIT(26), CFG2 clock-gating enables, SYS1CLK_1US).
             * No side effects modelled; link/crypto data path
             * does not consume them in this model.
             */
            ((uint32_t *)&u->reg)[offset / 4] = data;
            break;
        }
        trace_ufs_err_invalid_register_offset(offset);
        break;
    }
}

static void ufs_write_mcq_reg(UfsHc *u, hwaddr offset, uint32_t data,
                              unsigned size)
{
    int qid = offset / sizeof(UfsMcqReg);
    UfsMcqReg *reg = &u->mcq_reg[qid];

    switch (offset % sizeof(UfsMcqReg)) {
    case A_SQATTR:
        if (!FIELD_EX32(reg->sqattr, SQATTR, SQEN) &&
            FIELD_EX32(data, SQATTR, SQEN)) {
            if (!ufs_mcq_create_sq(u, qid, data)) {
                break;
            }
        } else if (FIELD_EX32(reg->sqattr, SQATTR, SQEN) &&
                   !FIELD_EX32(data, SQATTR, SQEN)) {
            if (!ufs_mcq_delete_sq(u, qid)) {
                break;
            }
        }
        reg->sqattr = data;
        break;
    case A_SQLBA:
        reg->sqlba = data;
        break;
    case A_SQUBA:
        reg->squba = data;
        break;
    case A_SQCFG:
        reg->sqcfg = data;
        break;
    case A_CQATTR:
        if (!FIELD_EX32(reg->cqattr, CQATTR, CQEN) &&
            FIELD_EX32(data, CQATTR, CQEN)) {
            if (!ufs_mcq_create_cq(u, qid, data)) {
                break;
            }
        } else if (FIELD_EX32(reg->cqattr, CQATTR, CQEN) &&
                   !FIELD_EX32(data, CQATTR, CQEN)) {
            if (!ufs_mcq_delete_cq(u, qid)) {
                break;
            }
        }
        reg->cqattr = data;
        break;
    case A_CQLBA:
        reg->cqlba = data;
        break;
    case A_CQUBA:
        reg->cquba = data;
        break;
    case A_CQCFG:
        reg->cqcfg = data;
        break;
    case A_SQDAO:
    case A_SQISAO:
    case A_CQDAO:
    case A_CQISAO:
        trace_ufs_err_unsupport_register_offset(offset);
        break;
    default:
        trace_ufs_err_invalid_register_offset(offset);
        break;
    }
}

static void ufs_mcq_process_db(UfsHc *u, uint8_t qid, uint32_t db)
{
    UfsSq *sq;

    if (qid >= u->params.mcq_maxq) {
        trace_ufs_err_mcq_db_wr_invalid_sqid(qid);
        return;
    }

    sq = u->sq[qid];
    if (!sq) {
        trace_ufs_err_mcq_db_wr_invalid_sqid(qid);
        return;
    }

    if (sq->size * sizeof(UfsSqEntry) <= db) {
        trace_ufs_err_mcq_db_wr_invalid_db(qid, db);
        return;
    }

    ufs_mcq_update_sq_tail(u, sq->sqid, db);
    qemu_bh_schedule(sq->bh);
}

static void ufs_write_mcq_op_reg(UfsHc *u, hwaddr offset, uint32_t data,
                                 unsigned size)
{
    int qid = offset / sizeof(UfsMcqOpReg);
    UfsMcqOpReg *opr;

    if (qid >= u->params.mcq_maxq) {
        trace_ufs_err_invalid_register_offset(offset);
        return;
    }

    opr = &u->mcq_op_reg[qid];

    switch (offset % sizeof(UfsMcqOpReg)) {
    case offsetof(UfsMcqOpReg, sq.tp):
        if (opr->sq.tp != data) {
            ufs_mcq_process_db(u, qid, data);
        }
        opr->sq.tp = data;
        break;
    case offsetof(UfsMcqOpReg, cq.hp): {
        UfsCq *cq = u->cq[qid];

        if (!cq) {
            break;
        }

        if (ufs_mcq_cq_full(u, qid) && !QTAILQ_EMPTY(&cq->req_list)) {
            /* Enqueueing to CQ was blocked because it was full */
            qemu_bh_schedule(cq->bh);
        }

        opr->cq.hp = data;
        ufs_mcq_update_cq_head(u, qid, data);
        break;
    }
    case offsetof(UfsMcqOpReg, cq_int.is):
        opr->cq_int.is &= ~data;
        break;
    default:
        trace_ufs_err_invalid_register_offset(offset);
        break;
    }
}

static uint64_t ufs_mmio_read(void *opaque, hwaddr addr, unsigned size)
{
    UfsHc *u = (UfsHc *)opaque;
    uint32_t *ptr;
    uint64_t value;
    uint64_t offset;

    if (addr + size <= sizeof(u->reg)) {
        offset = addr;
        ptr = (uint32_t *)&u->reg;
    } else if (ufs_is_mcq_reg(u, addr, size)) {
        offset = addr - ufs_mcq_reg_addr(u, 0);
        ptr = (uint32_t *)&u->mcq_reg;
    } else if (ufs_is_mcq_op_reg(u, addr, size)) {
        offset = addr - ufs_mcq_op_reg_addr(u, 0);
        ptr = (uint32_t *)&u->mcq_op_reg;
    } else {
        trace_ufs_err_invalid_register_offset(addr);
        r8q_strict_check_unknown("ufs", "unknown-offset", "MMIO",
                                 addr, false, 0,
                                 "offset outside the UFSHCI register "
                                 "file (vendor/PHY tail reads as 0)");
        return 0;
    }

    r8q_strict_check_access("ufs", "access-size", "MMIO", addr, size,
                            1u << 4, 4, false,
                            "UFSHCI registers are 4-byte aligned "
                            "32-bit accesses only");
    value = ptr[offset >> 2];
    if (addr == A_IS) {
        if (r8q_strict_should_inject("ufs", "is-error")) {
            value |= 1u << R_IS_UE_SHIFT;
        }
        r8q_strict_poll(&u->strict_poll_is, value, value != 0);
    } else if (addr == A_HCS) {
        r8q_strict_poll(&u->strict_poll_hcs, value,
                        FIELD_EX32(value, HCS, UCRDY));
    }
    trace_ufs_mmio_read(addr, value, size);
    return value;
}

static void ufs_mmio_write(void *opaque, hwaddr addr, uint64_t data,
                           unsigned size)
{
    UfsHc *u = (UfsHc *)opaque;

    trace_ufs_mmio_write(addr, data, size);
    r8q_strict_check_access("ufs", "access-size", "MMIO", addr, size,
                            1u << 4, 4, true,
                            "UFSHCI registers are 4-byte aligned "
                            "32-bit accesses only");

    if (addr + size <= sizeof(u->reg)) {
        ufs_write_reg(u, addr, data, size);
    } else if (ufs_is_mcq_reg(u, addr, size)) {
        ufs_write_mcq_reg(u, addr - ufs_mcq_reg_addr(u, 0), data, size);
    } else if (ufs_is_mcq_op_reg(u, addr, size)) {
        ufs_write_mcq_op_reg(u, addr - ufs_mcq_op_reg_addr(u, 0), data, size);
    } else {
        trace_ufs_err_invalid_register_offset(addr);
        r8q_strict_check_unknown("ufs", "unknown-offset", "MMIO",
                                 addr, true, data,
                                 "offset outside the UFSHCI register "
                                 "file (vendor/PHY tail ignores writes)");
    }
}

static const MemoryRegionOps ufs_mmio_ops = {
    .read = ufs_mmio_read,
    .write = ufs_mmio_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .impl = {
        .min_access_size = 4,
        .max_access_size = 4,
    },
};

static void ufs_wb_update_ee_status(UfsHc *u, uint16_t *ee_status)
{
    UfsWb *wb = &u->wb;
    uint64_t curr_bytes = wb->curr_bytes - wb->pinned_curr_bytes;
    uint64_t used_bytes = wb->used_bytes - wb->pinned_used_bytes;

    if (curr_bytes != 0 && used_bytes >= curr_bytes) {
        *ee_status |= MASK_EE_WB_FLUSH_NEEDED;
    } else {
        *ee_status &= ~MASK_EE_WB_FLUSH_NEEDED;
    }

    if (u->attributes.wb_buffer_resize_hint != UFS_WB_HINT_KEEP) {
        *ee_status |= MASK_EE_WB_RESIZE_HINT;
    } else {
        *ee_status &= ~MASK_EE_WB_RESIZE_HINT;
    }

    if (wb->pinned_used_bytes != 0 &&
        wb->pinned_used_bytes >= wb->pinned_curr_bytes) {
        *ee_status |= MASK_EE_PINNED_WB_FULL;
    } else {
        *ee_status &= ~MASK_EE_PINNED_WB_FULL;
    }
}

static void ufs_update_ee_status(UfsHc *u)
{
    uint16_t ee_status = be16_to_cpu(u->attributes.exception_event_status);
    uint8_t high_temp_thresh = u->attributes.device_too_high_temp_boundary;
    uint8_t low_temp_thresh = u->attributes.device_too_low_temp_boundary;

    if (u->temperature >= high_temp_thresh) {
        ee_status |= MASK_EE_TOO_HIGH_TEMP;
    } else {
        ee_status &= ~MASK_EE_TOO_HIGH_TEMP;
    }

    if (u->temperature <= low_temp_thresh) {
        ee_status |= MASK_EE_TOO_LOW_TEMP;
    } else {
        ee_status &= ~MASK_EE_TOO_LOW_TEMP;
    }

    ufs_wb_update_ee_status(u, &ee_status);

    u->attributes.exception_event_status = cpu_to_be16(ee_status);
}

static bool ufs_check_exception_event_alert(UfsHc *u, uint8_t trans_type)
{
    uint16_t ee_control = be16_to_cpu(u->attributes.exception_event_control);
    uint16_t ee_status;

    if (trans_type != UFS_UPIU_TRANSACTION_RESPONSE) {
        return false;
    }

    ufs_update_ee_status(u);

    ee_status = be16_to_cpu(u->attributes.exception_event_status);

    return ee_control & ee_status;
}

void ufs_build_upiu_header(UfsRequest *req, uint8_t trans_type, uint8_t flags,
                           uint8_t response, uint8_t scsi_status,
                           uint16_t data_segment_length)
{
    memcpy(&req->rsp_upiu.header, &req->req_upiu.header, sizeof(UtpUpiuHeader));
    req->rsp_upiu.header.trans_type = trans_type;
    req->rsp_upiu.header.flags = flags;
    req->rsp_upiu.header.response = response;
    req->rsp_upiu.header.scsi_status = scsi_status;
    req->rsp_upiu.header.device_inf =
        ufs_check_exception_event_alert(req->hc, trans_type);
    req->rsp_upiu.header.data_segment_length = cpu_to_be16(data_segment_length);
}

void ufs_build_query_response(UfsRequest *req)
{
    req->rsp_upiu.qr.opcode = req->req_upiu.qr.opcode;
    req->rsp_upiu.qr.idn = req->req_upiu.qr.idn;
    req->rsp_upiu.qr.index = req->req_upiu.qr.index;
    req->rsp_upiu.qr.selector = req->req_upiu.qr.selector;
}

static UfsReqResult ufs_exec_scsi_cmd(UfsRequest *req)
{
    UfsHc *u = req->hc;
    uint8_t lun = req->req_upiu.header.lun;

    UfsLu *lu = NULL;

    trace_ufs_exec_scsi_cmd(req->slot, lun, req->req_upiu.sc.cdb[0]);

    if (!is_wlun(lun) && (lun >= UFS_MAX_LUS || u->lus[lun] == NULL)) {
        trace_ufs_err_scsi_cmd_invalid_lun(lun);
        return UFS_REQUEST_FAIL;
    }

    switch (lun) {
    case UFS_UPIU_REPORT_LUNS_WLUN:
        lu = &u->report_wlu;
        break;
    case UFS_UPIU_UFS_DEVICE_WLUN:
        lu = &u->dev_wlu;
        break;
    case UFS_UPIU_BOOT_WLUN:
        /*
         * Boot W-LUN aliases the enabled boot LU (bBootLunEn
         * 1 = boot A = LU 1, 2 = boot B = LU 2 in the r8q
         * layout); fall back to LU 1 when unset, as PBL booted
         * from it.  Only if no boot LU is attached does the
         * stub W-LUN answer (and fail data commands).
         */
        if (u->attributes.boot_lun_en == 2 && u->lus[2]) {
            lu = u->lus[2];
        } else if (u->lus[1]) {
            lu = u->lus[1];
        } else {
            lu = &u->boot_wlu;
        }
        break;
    case UFS_UPIU_RPMB_WLUN:
        lu = &u->rpmb_wlu;
        break;
    default:
        lu = u->lus[lun];
    }

    return lu->scsi_op(lu, req);
}

static UfsReqResult ufs_exec_nop_cmd(UfsRequest *req)
{
    trace_ufs_exec_nop_cmd(req->slot);
    ufs_build_upiu_header(req, UFS_UPIU_TRANSACTION_NOP_IN, 0, 0, 0, 0);
    return UFS_REQUEST_SUCCESS;
}

/*
 * This defines the permission of flags based on their IDN. There are some
 * things that are declared read-only, which is inconsistent with the ufs spec,
 * because we want to return an error for features that are not yet supported.
 */
static const int flag_permission[UFS_QUERY_FLAG_IDN_COUNT] = {
    [UFS_QUERY_FLAG_IDN_FDEVICEINIT] = UFS_QUERY_FLAG_READ | UFS_QUERY_FLAG_SET,
    /* Write protection is not supported */
    [UFS_QUERY_FLAG_IDN_PERMANENT_WPE] = UFS_QUERY_FLAG_READ,
    [UFS_QUERY_FLAG_IDN_PWR_ON_WPE] = UFS_QUERY_FLAG_READ,
    [UFS_QUERY_FLAG_IDN_BKOPS_EN] = UFS_QUERY_FLAG_READ | UFS_QUERY_FLAG_SET |
                                    UFS_QUERY_FLAG_CLEAR |
                                    UFS_QUERY_FLAG_TOGGLE,
    [UFS_QUERY_FLAG_IDN_LIFE_SPAN_MODE_ENABLE] =
        UFS_QUERY_FLAG_READ | UFS_QUERY_FLAG_SET | UFS_QUERY_FLAG_CLEAR |
        UFS_QUERY_FLAG_TOGGLE,
    /* Purge Operation is not supported */
    [UFS_QUERY_FLAG_IDN_PURGE_ENABLE] = UFS_QUERY_FLAG_NONE,
    /* Refresh Operation is not supported */
    [UFS_QUERY_FLAG_IDN_REFRESH_ENABLE] = UFS_QUERY_FLAG_NONE,
    /* Physical Resource Removal is not supported */
    [UFS_QUERY_FLAG_IDN_FPHYRESOURCEREMOVAL] = UFS_QUERY_FLAG_READ,
    [UFS_QUERY_FLAG_IDN_BUSY_RTC] = UFS_QUERY_FLAG_READ,
    [UFS_QUERY_FLAG_IDN_PERMANENTLY_DISABLE_FW_UPDATE] = UFS_QUERY_FLAG_READ,
    [UFS_QUERY_FLAG_IDN_WB_EN] = UFS_QUERY_FLAG_READ | UFS_QUERY_FLAG_SET |
                                 UFS_QUERY_FLAG_CLEAR | UFS_QUERY_FLAG_TOGGLE,
    [UFS_QUERY_FLAG_IDN_WB_BUFF_FLUSH_EN] =
        UFS_QUERY_FLAG_READ | UFS_QUERY_FLAG_SET | UFS_QUERY_FLAG_CLEAR |
        UFS_QUERY_FLAG_TOGGLE,
    /* TODO: Revisit after PM implementation */
    [UFS_QUERY_FLAG_IDN_WB_BUFF_FLUSH_DURING_HIBERN8] = UFS_QUERY_FLAG_READ,
    [UFS_QUERY_FLAG_IDN_UNPIN_EN] = UFS_QUERY_FLAG_READ | UFS_QUERY_FLAG_SET |
                                    UFS_QUERY_FLAG_CLEAR |
                                    UFS_QUERY_FLAG_TOGGLE,
};

static inline QueryRespCode ufs_flag_check_idn_valid(uint8_t idn, int op)
{
    if (idn >= UFS_QUERY_FLAG_IDN_COUNT) {
        return UFS_QUERY_RESULT_INVALID_IDN;
    }

    if (!(flag_permission[idn] & op)) {
        if (op == UFS_QUERY_FLAG_READ) {
            trace_ufs_err_query_flag_not_readable(idn);
            return UFS_QUERY_RESULT_NOT_READABLE;
        }
        trace_ufs_err_query_flag_not_writable(idn);
        return UFS_QUERY_RESULT_NOT_WRITEABLE;
    }

    return UFS_QUERY_RESULT_SUCCESS;
}

static uint32_t ufs_read_flag_value(UfsHc *u, uint8_t idn)
{
    switch (idn) {
    case UFS_QUERY_FLAG_IDN_FDEVICEINIT:
        return u->flags.device_init;
    case UFS_QUERY_FLAG_IDN_PERMANENT_WPE:
        return u->flags.permanent_wp_en;
    case UFS_QUERY_FLAG_IDN_PWR_ON_WPE:
        return u->flags.power_on_wp_en;
    case UFS_QUERY_FLAG_IDN_BKOPS_EN:
        return u->flags.background_ops_en;
    case UFS_QUERY_FLAG_IDN_LIFE_SPAN_MODE_ENABLE:
        return u->flags.device_life_span_mode_en;
    case UFS_QUERY_FLAG_IDN_PURGE_ENABLE:
        return u->flags.purge_enable;
    case UFS_QUERY_FLAG_IDN_REFRESH_ENABLE:
        return u->flags.refresh_enable;
    case UFS_QUERY_FLAG_IDN_FPHYRESOURCEREMOVAL:
        return u->flags.phy_resource_removal;
    case UFS_QUERY_FLAG_IDN_BUSY_RTC:
        return u->flags.busy_rtc;
    case UFS_QUERY_FLAG_IDN_PERMANENTLY_DISABLE_FW_UPDATE:
        return u->flags.permanently_disable_fw_update;
    case UFS_QUERY_FLAG_IDN_WB_EN:
        return u->flags.wb_en;
    case UFS_QUERY_FLAG_IDN_WB_BUFF_FLUSH_EN:
        return u->flags.wb_buffer_flush_en;
    case UFS_QUERY_FLAG_IDN_WB_BUFF_FLUSH_DURING_HIBERN8:
        return u->flags.wb_buffer_flush_during_hibernate;
    case UFS_QUERY_FLAG_IDN_UNPIN_EN:
        return u->flags.unpin_en;
    default:
        g_assert_not_reached();
        return 0;
    }
}

static QueryRespCode ufs_write_flag_value(UfsHc *u, uint8_t idn, uint8_t value)
{
    switch (idn) {
    case UFS_QUERY_FLAG_IDN_FDEVICEINIT:
        u->flags.device_init = 0;
        break;
    case UFS_QUERY_FLAG_IDN_PERMANENT_WPE:
        u->flags.permanent_wp_en = value;
        break;
    case UFS_QUERY_FLAG_IDN_PWR_ON_WPE:
        u->flags.power_on_wp_en = value;
        break;
    case UFS_QUERY_FLAG_IDN_BKOPS_EN:
        u->flags.background_ops_en = value;
        break;
    case UFS_QUERY_FLAG_IDN_LIFE_SPAN_MODE_ENABLE:
        u->flags.device_life_span_mode_en = value;
        break;
    case UFS_QUERY_FLAG_IDN_PURGE_ENABLE:
        u->flags.purge_enable = value;
        break;
    case UFS_QUERY_FLAG_IDN_REFRESH_ENABLE:
        u->flags.refresh_enable = value;
        break;
    case UFS_QUERY_FLAG_IDN_FPHYRESOURCEREMOVAL:
        u->flags.phy_resource_removal = value;
        break;
    case UFS_QUERY_FLAG_IDN_PERMANENTLY_DISABLE_FW_UPDATE:
        u->flags.permanently_disable_fw_update = value;
        break;
    case UFS_QUERY_FLAG_IDN_WB_EN:
        u->flags.wb_en = value;
        break;
    case UFS_QUERY_FLAG_IDN_WB_BUFF_FLUSH_EN:
        u->flags.wb_buffer_flush_en = value;
        break;
    case UFS_QUERY_FLAG_IDN_UNPIN_EN:
        u->flags.unpin_en = value;
        break;
    default:
        return UFS_QUERY_RESULT_INVALID_VALUE;
    }

    return UFS_QUERY_RESULT_SUCCESS;
}

static QueryRespCode ufs_exec_query_flag(UfsRequest *req, int op)
{
    UfsHc *u = req->hc;
    uint8_t idn = req->req_upiu.qr.idn;
    uint8_t value;
    QueryRespCode ret;

    ret = ufs_flag_check_idn_valid(idn, op);
    if (ret) {
        return ret;
    }

    if (op == UFS_QUERY_FLAG_READ) {
        value = ufs_read_flag_value(u, idn);
        ret = UFS_QUERY_RESULT_SUCCESS;
    } else if (op == UFS_QUERY_FLAG_SET) {
        value = 1;
        ret = ufs_write_flag_value(u, idn, value);
    } else if (op == UFS_QUERY_FLAG_CLEAR) {
        value = 0;
        ret = ufs_write_flag_value(u, idn, value);
    } else if (op == UFS_QUERY_FLAG_TOGGLE) {
        value = !(ufs_read_flag_value(u, idn));
        ret = ufs_write_flag_value(u, idn, value);
    } else {
        trace_ufs_err_query_invalid_opcode(op);
        return UFS_QUERY_RESULT_INVALID_OPCODE;
    }

    req->rsp_upiu.qr.value = cpu_to_be32(value);
    return ret;
}

static const int attr_permission[UFS_QUERY_ATTR_IDN_COUNT] = {
    /* booting is not supported */
    [UFS_QUERY_ATTR_IDN_BOOT_LU_EN] = UFS_QUERY_ATTR_READ,
    [UFS_QUERY_ATTR_IDN_POWER_MODE] = UFS_QUERY_ATTR_READ,
    [UFS_QUERY_ATTR_IDN_ACTIVE_ICC_LVL] =
        UFS_QUERY_ATTR_READ | UFS_QUERY_ATTR_WRITE,
    [UFS_QUERY_ATTR_IDN_OOO_DATA_EN] = UFS_QUERY_ATTR_READ,
    [UFS_QUERY_ATTR_IDN_BKOPS_STATUS] = UFS_QUERY_ATTR_READ,
    [UFS_QUERY_ATTR_IDN_PURGE_STATUS] = UFS_QUERY_ATTR_READ,
    [UFS_QUERY_ATTR_IDN_MAX_DATA_IN] =
        UFS_QUERY_ATTR_READ | UFS_QUERY_ATTR_WRITE,
    [UFS_QUERY_ATTR_IDN_MAX_DATA_OUT] =
        UFS_QUERY_ATTR_READ | UFS_QUERY_ATTR_WRITE,
    [UFS_QUERY_ATTR_IDN_DYN_CAP_NEEDED] = UFS_QUERY_ATTR_READ,
    [UFS_QUERY_ATTR_IDN_REF_CLK_FREQ] =
        UFS_QUERY_ATTR_READ | UFS_QUERY_ATTR_WRITE,
    [UFS_QUERY_ATTR_IDN_CONF_DESC_LOCK] = UFS_QUERY_ATTR_READ,
    [UFS_QUERY_ATTR_IDN_MAX_NUM_OF_RTT] =
        UFS_QUERY_ATTR_READ | UFS_QUERY_ATTR_WRITE,
    [UFS_QUERY_ATTR_IDN_EE_CONTROL] =
        UFS_QUERY_ATTR_READ | UFS_QUERY_ATTR_WRITE,
    [UFS_QUERY_ATTR_IDN_EE_STATUS] = UFS_QUERY_ATTR_READ,
    [UFS_QUERY_ATTR_IDN_SECONDS_PASSED] = UFS_QUERY_ATTR_WRITE,
    [UFS_QUERY_ATTR_IDN_CNTX_CONF] = UFS_QUERY_ATTR_READ,
    [UFS_QUERY_ATTR_IDN_FFU_STATUS] = UFS_QUERY_ATTR_READ,
    [UFS_QUERY_ATTR_IDN_PSA_STATE] = UFS_QUERY_ATTR_READ | UFS_QUERY_ATTR_WRITE,
    [UFS_QUERY_ATTR_IDN_PSA_DATA_SIZE] =
        UFS_QUERY_ATTR_READ | UFS_QUERY_ATTR_WRITE,
    [UFS_QUERY_ATTR_IDN_REF_CLK_GATING_WAIT_TIME] = UFS_QUERY_ATTR_READ,
    [UFS_QUERY_ATTR_IDN_CASE_ROUGH_TEMP] = UFS_QUERY_ATTR_READ,
    [UFS_QUERY_ATTR_IDN_HIGH_TEMP_BOUND] = UFS_QUERY_ATTR_READ,
    [UFS_QUERY_ATTR_IDN_LOW_TEMP_BOUND] = UFS_QUERY_ATTR_READ,
    [UFS_QUERY_ATTR_IDN_THROTTLING_STATUS] = UFS_QUERY_ATTR_READ,
    [UFS_QUERY_ATTR_IDN_WB_FLUSH_STATUS] = UFS_QUERY_ATTR_READ,
    [UFS_QUERY_ATTR_IDN_AVAIL_WB_BUFF_SIZE] = UFS_QUERY_ATTR_READ,
    [UFS_QUERY_ATTR_IDN_WB_BUFF_LIFE_TIME_EST] = UFS_QUERY_ATTR_READ,
    [UFS_QUERY_ATTR_IDN_CURR_WB_BUFF_SIZE] = UFS_QUERY_ATTR_READ,
    [UFS_QUERY_ATTR_IDN_EXT_IID_EN] = UFS_QUERY_ATTR_READ,
    [UFS_QUERY_ATTR_IDN_HOST_HINT_CACHE_SIZE] = UFS_QUERY_ATTR_READ,
    /* refresh operation is not supported */
    [UFS_QUERY_ATTR_IDN_REFRESH_STATUS] = UFS_QUERY_ATTR_READ,
    [UFS_QUERY_ATTR_IDN_REFRESH_FREQ] = UFS_QUERY_ATTR_READ,
    [UFS_QUERY_ATTR_IDN_REFRESH_UNIT] = UFS_QUERY_ATTR_READ,
    [UFS_QUERY_ATTR_IDN_TIMESTAMP] = UFS_QUERY_ATTR_WRITE,
    [UFS_QUERY_ATTR_IDN_DEVICE_LEVEL_EXCEPTION_ID] = UFS_QUERY_ATTR_READ,
    [UFS_QUERY_ATTR_IDN_DEFRAG_OP] = UFS_QUERY_ATTR_READ | UFS_QUERY_ATTR_WRITE,
    [UFS_QUERY_ATTR_IDN_HID_AVAIL_SIZE] = UFS_QUERY_ATTR_READ,
    [UFS_QUERY_ATTR_IDN_HID_SIZE] = UFS_QUERY_ATTR_READ | UFS_QUERY_ATTR_WRITE,
    [UFS_QUERY_ATTR_IDN_HID_PROG_RATIO] = UFS_QUERY_ATTR_READ,
    [UFS_QUERY_ATTR_IDN_HID_STATE] = UFS_QUERY_ATTR_READ,
    [UFS_QUERY_ATTR_IDN_WB_BUFF_RESIZE_HINT] = UFS_QUERY_ATTR_READ,
    [UFS_QUERY_ATTR_IDN_WB_BUFF_RESIZE_EN] = UFS_QUERY_ATTR_WRITE,
    [UFS_QUERY_ATTR_IDN_WB_BUFF_RESIZE_STATUS] = UFS_QUERY_ATTR_READ,
    [UFS_QUERY_ATTR_IDN_WB_BUFF_PARTIAL_FLUSH_MODE] =
        UFS_QUERY_ATTR_READ | UFS_QUERY_ATTR_WRITE,
    [UFS_QUERY_ATTR_IDN_MAX_FIFO_WB_PARTIAL_FLUSH_MODE] =
        UFS_QUERY_ATTR_READ | UFS_QUERY_ATTR_WRITE,
    [UFS_QUERY_ATTR_IDN_CURR_FIFO_WB_PARTIAL_FLUSH_MODE] = UFS_QUERY_ATTR_READ,
    [UFS_QUERY_ATTR_IDN_PINNED_WB_BUFF_CURR_ALLOC_UNITS] = UFS_QUERY_ATTR_READ,
    [UFS_QUERY_ATTR_IDN_PINNED_WB_BUFF_AVAIL_PERCENT] = UFS_QUERY_ATTR_READ,
    [UFS_QUERY_ATTR_IDN_PINNED_WB_CUMM_WRITTEN_SIZE] = UFS_QUERY_ATTR_READ,
    [UFS_QUERY_ATTR_IDN_PINNED_WB_NUM_ALLOC_UNITS] =
        UFS_QUERY_ATTR_READ | UFS_QUERY_ATTR_WRITE,
    [UFS_QUERY_ATTR_IDN_NON_PINNED_WB_MIN_NUM_ALLOC_UNITS] =
        UFS_QUERY_ATTR_READ | UFS_QUERY_ATTR_WRITE,
};

static inline QueryRespCode ufs_attr_check_idn_valid(uint8_t idn, int op)
{
    if (idn >= UFS_QUERY_ATTR_IDN_COUNT) {
        return UFS_QUERY_RESULT_INVALID_IDN;
    }

    if (!(attr_permission[idn] & op)) {
        if (op == UFS_QUERY_ATTR_READ) {
            trace_ufs_err_query_attr_not_readable(idn);
            return UFS_QUERY_RESULT_NOT_READABLE;
        }
        trace_ufs_err_query_attr_not_writable(idn);
        return UFS_QUERY_RESULT_NOT_WRITEABLE;
    }

    return UFS_QUERY_RESULT_SUCCESS;
}

static inline uint8_t ufs_read_device_temp(UfsHc *u)
{
    uint8_t feat_sup = u->device_desc.ufs_features_support;
    bool high_temp_sup, low_temp_sup, high_temp_en, low_temp_en;
    uint16_t ee_control = be16_to_cpu(u->attributes.exception_event_control);

    high_temp_sup = feat_sup & UFS_DEV_HIGH_TEMP_NOTIF;
    low_temp_sup = feat_sup & UFS_DEV_LOW_TEMP_NOTIF;
    high_temp_en = ee_control & MASK_EE_TOO_HIGH_TEMP;
    low_temp_en = ee_control & MASK_EE_TOO_LOW_TEMP;

    if ((high_temp_sup && high_temp_en) ||
        (low_temp_sup && low_temp_en)) {
        return u->temperature;
    }

    return 0;
}

static inline uint32_t ufs_wb_read_flush_status(UfsHc *u)
{
    uint32_t value = u->attributes.wb_buffer_flush_status;

    if (value == UFS_WB_FLUSH_SUSPENDED || value == UFS_WB_FLUSH_COMPLETED ||
        value == UFS_WB_FLUSH_FAILED) {
        u->attributes.wb_buffer_flush_status = UFS_WB_FLUSH_IDLE;
    }

    return value;
}

static inline uint32_t ufs_wb_read_resize_status(UfsHc *u)
{
    uint32_t value = u->attributes.wb_buffer_resize_status;

    if (value == UFS_WB_RESIZE_COMPLETED || value == UFS_WB_RESIZE_FAILED) {
        u->attributes.wb_buffer_resize_status = UFS_WB_RESIZE_IDLE;
    }

    return value;
}

static void ufs_hid_reset(UfsHc *u)
{
    u->attributes.defrag_op = UFS_HID_OP_DISABLE;
    u->attributes.hid_state = UFS_HID_STATE_IDLE;
    u->attributes.hid_prog_ratio = 0;
    u->attributes.hid_avail_size = cpu_to_be32(0xFFFFFFFF);
    u->hid_defrag_total = 0;
    u->hid_defrag_remaining = 0;
}

static uint32_t ufs_hid_read_progress_ratio(UfsHc *u)
{
    uint32_t value = u->attributes.hid_prog_ratio;

    if (value == UFS_HID_PROGRESS_COMPLETE) {
        ufs_hid_reset(u);
    }

    return value;
}

static uint32_t ufs_read_attr_value(UfsHc *u, uint8_t idn)
{
    uint8_t state;

    switch (idn) {
    case UFS_QUERY_ATTR_IDN_BOOT_LU_EN:
        return u->attributes.boot_lun_en;
    case UFS_QUERY_ATTR_IDN_POWER_MODE:
        return u->attributes.current_power_mode;
    case UFS_QUERY_ATTR_IDN_ACTIVE_ICC_LVL:
        return u->attributes.active_icc_level;
    case UFS_QUERY_ATTR_IDN_OOO_DATA_EN:
        return u->attributes.out_of_order_data_en;
    case UFS_QUERY_ATTR_IDN_BKOPS_STATUS:
        return u->attributes.background_op_status;
    case UFS_QUERY_ATTR_IDN_PURGE_STATUS:
        return u->attributes.purge_status;
    case UFS_QUERY_ATTR_IDN_MAX_DATA_IN:
        return u->attributes.max_data_in_size;
    case UFS_QUERY_ATTR_IDN_MAX_DATA_OUT:
        return u->attributes.max_data_out_size;
    case UFS_QUERY_ATTR_IDN_DYN_CAP_NEEDED:
        return be32_to_cpu(u->attributes.dyn_cap_needed);
    case UFS_QUERY_ATTR_IDN_REF_CLK_FREQ:
        return u->attributes.ref_clk_freq;
    case UFS_QUERY_ATTR_IDN_CONF_DESC_LOCK:
        return u->attributes.config_descr_lock;
    case UFS_QUERY_ATTR_IDN_MAX_NUM_OF_RTT:
        return u->attributes.max_num_of_rtt;
    case UFS_QUERY_ATTR_IDN_EE_CONTROL:
        return be16_to_cpu(u->attributes.exception_event_control);
    case UFS_QUERY_ATTR_IDN_EE_STATUS:
        ufs_update_ee_status(u);
        return be16_to_cpu(u->attributes.exception_event_status);
    case UFS_QUERY_ATTR_IDN_SECONDS_PASSED:
        return be32_to_cpu(u->attributes.seconds_passed);
    case UFS_QUERY_ATTR_IDN_CNTX_CONF:
        return be16_to_cpu(u->attributes.context_conf);
    case UFS_QUERY_ATTR_IDN_FFU_STATUS:
        return u->attributes.device_ffu_status;
    case UFS_QUERY_ATTR_IDN_PSA_STATE:
        return be32_to_cpu(u->attributes.psa_state);
    case UFS_QUERY_ATTR_IDN_PSA_DATA_SIZE:
        return be32_to_cpu(u->attributes.psa_data_size);
    case UFS_QUERY_ATTR_IDN_REF_CLK_GATING_WAIT_TIME:
        return u->attributes.ref_clk_gating_wait_time;
    case UFS_QUERY_ATTR_IDN_CASE_ROUGH_TEMP:
        u->attributes.device_case_rough_temperature = ufs_read_device_temp(u);
        return u->attributes.device_case_rough_temperature;
    case UFS_QUERY_ATTR_IDN_HIGH_TEMP_BOUND:
        return u->attributes.device_too_high_temp_boundary;
    case UFS_QUERY_ATTR_IDN_LOW_TEMP_BOUND:
        return u->attributes.device_too_low_temp_boundary;
    case UFS_QUERY_ATTR_IDN_THROTTLING_STATUS:
        return u->attributes.throttling_status;
    case UFS_QUERY_ATTR_IDN_WB_FLUSH_STATUS:
        return ufs_wb_read_flush_status(u);
    case UFS_QUERY_ATTR_IDN_AVAIL_WB_BUFF_SIZE:
        return u->attributes.available_wb_buffer_size;
    case UFS_QUERY_ATTR_IDN_WB_BUFF_LIFE_TIME_EST:
        return u->attributes.wb_buffer_life_time_est;
    case UFS_QUERY_ATTR_IDN_CURR_WB_BUFF_SIZE:
        return be32_to_cpu(u->attributes.current_wb_buffer_size);
    case UFS_QUERY_ATTR_IDN_EXT_IID_EN:
        return u->attributes.ext_iid_en;
    case UFS_QUERY_ATTR_IDN_HOST_HINT_CACHE_SIZE:
        return be16_to_cpu(u->attributes.host_hint_cache_size);
    case UFS_QUERY_ATTR_IDN_REFRESH_STATUS:
        return u->attributes.refresh_status;
    case UFS_QUERY_ATTR_IDN_REFRESH_FREQ:
        return u->attributes.refresh_freq;
    case UFS_QUERY_ATTR_IDN_REFRESH_UNIT:
        return u->attributes.refresh_unit;
    case UFS_QUERY_ATTR_IDN_DEVICE_LEVEL_EXCEPTION_ID:
        return be64_to_cpu(u->attributes.device_level_exception_id);
    case UFS_QUERY_ATTR_IDN_DEFRAG_OP:
        return u->attributes.defrag_op;
    case UFS_QUERY_ATTR_IDN_HID_AVAIL_SIZE:
        return be32_to_cpu(u->attributes.hid_avail_size);
    case UFS_QUERY_ATTR_IDN_HID_SIZE:
        return be32_to_cpu(u->attributes.hid_size);
    case UFS_QUERY_ATTR_IDN_HID_PROG_RATIO:
        return ufs_hid_read_progress_ratio(u);
    case UFS_QUERY_ATTR_IDN_HID_STATE:
        state = u->attributes.hid_state;

        if (state == UFS_HID_STATE_DEFRAG_COMPLETED ||
            state == UFS_HID_STATE_DEFRAG_NOT_REQUIRED) {
            ufs_hid_reset(u);
        }

        return state;
    case UFS_QUERY_ATTR_IDN_WB_BUFF_RESIZE_HINT:
        return u->attributes.wb_buffer_resize_hint;
    case UFS_QUERY_ATTR_IDN_WB_BUFF_RESIZE_STATUS:
        return ufs_wb_read_resize_status(u);
    case UFS_QUERY_ATTR_IDN_WB_BUFF_PARTIAL_FLUSH_MODE:
        return u->attributes.wb_buffer_partial_flush_mode;
    case UFS_QUERY_ATTR_IDN_MAX_FIFO_WB_PARTIAL_FLUSH_MODE:
        return be32_to_cpu(u->attributes.max_fifo_wb_partial_flush_mode);
    case UFS_QUERY_ATTR_IDN_CURR_FIFO_WB_PARTIAL_FLUSH_MODE:
        return be32_to_cpu(u->attributes.curr_fifo_wb_partial_flush_mode);
    case UFS_QUERY_ATTR_IDN_PINNED_WB_BUFF_CURR_ALLOC_UNITS:
        return be32_to_cpu(u->attributes.pinned_wb_buffer_curr_alloc_units);
    case UFS_QUERY_ATTR_IDN_PINNED_WB_BUFF_AVAIL_PERCENT:
        return u->attributes.pinned_wb_buffer_avail_percent;
    case UFS_QUERY_ATTR_IDN_PINNED_WB_CUMM_WRITTEN_SIZE:
        return be32_to_cpu(u->attributes.pinned_wb_cumm_written_size);
    case UFS_QUERY_ATTR_IDN_PINNED_WB_NUM_ALLOC_UNITS:
        return be32_to_cpu(u->attributes.pinned_wb_num_alloc_units);
    case UFS_QUERY_ATTR_IDN_NON_PINNED_WB_MIN_NUM_ALLOC_UNITS:
        return be32_to_cpu(u->attributes.non_pinned_wb_min_num_alloc_units);
    }
    return 0;
}

static void ufs_wb_resize_op(UfsHc *u, uint32_t value)
{
    if (u->attributes.wb_buffer_resize_status == UFS_WB_RESIZE_IN_PROGRESS) {
        return;
    }

    if (value == UFS_WB_IDLE) {
        return;
    }

    u->attributes.wb_buffer_resize_en = value;
    u->attributes.wb_buffer_resize_status = UFS_WB_RESIZE_IN_PROGRESS;
    u->attributes.wb_buffer_resize_hint = UFS_WB_HINT_KEEP;
}

void ufs_wb_update_avail_buffer(UfsHc *u)
{
    UfsWb *wb = &u->wb;
    uint64_t non_pinned_curr_bytes, non_pinned_used_bytes;
    uint32_t units;

    units = ufs_byte_to_unit(u, wb->fifo_curr_bytes);
    u->attributes.curr_fifo_wb_partial_flush_mode = cpu_to_be32(units);

    units = ufs_byte_to_unit(u, wb->pinned_curr_bytes);
    u->attributes.pinned_wb_buffer_curr_alloc_units = cpu_to_be32(units);

    if (wb->pinned_curr_bytes <= wb->pinned_used_bytes)
        u->attributes.pinned_wb_buffer_avail_percent = 0;
    else
        u->attributes.pinned_wb_buffer_avail_percent =
            (wb->pinned_curr_bytes - wb->pinned_used_bytes) * 10 /
            wb->pinned_curr_bytes;

    non_pinned_curr_bytes = wb->curr_bytes - wb->pinned_curr_bytes;
    non_pinned_used_bytes = wb->used_bytes - wb->pinned_used_bytes;

    units = ufs_byte_to_unit(u, non_pinned_curr_bytes);
    u->attributes.current_wb_buffer_size = cpu_to_be32(units);

    if (!non_pinned_curr_bytes)
        u->attributes.available_wb_buffer_size = 0;
    else
        u->attributes.available_wb_buffer_size =
            (non_pinned_curr_bytes - non_pinned_used_bytes) * 10 /
            non_pinned_curr_bytes;

    assert(wb->curr_bytes >= wb->pinned_curr_bytes);
    assert(wb->used_bytes >= wb->pinned_used_bytes);
}

static void ufs_wb_sync_buffer_size(UfsHc *u)
{
    UfsWb *wb = &u->wb;
    uint64_t avail_bytes;

    wb->fifo_curr_bytes = MIN(wb->curr_bytes, wb->fifo_max_bytes);
    avail_bytes = wb->curr_bytes - wb->used_bytes + wb->pinned_used_bytes;

    if ((u->attributes.wb_buffer_partial_flush_mode != UFS_WB_FLUSH_PINNED) ||
        (wb->curr_bytes <= wb->non_pinned_min_bytes)) {
        wb->pinned_curr_bytes = 0;
        wb->pinned_used_bytes = 0;

    } else if (avail_bytes <= wb->pinned_max_bytes) {
        wb->pinned_curr_bytes = avail_bytes;
        wb->pinned_used_bytes =
            MIN(wb->pinned_curr_bytes, wb->pinned_used_bytes);

    } else {
        wb->pinned_curr_bytes = wb->pinned_max_bytes;
        wb->pinned_used_bytes =
            MIN(wb->pinned_curr_bytes, wb->pinned_used_bytes);
    }

    ufs_wb_update_avail_buffer(u);
}

static bool ufs_wb_max_fifo(UfsHc *u, uint32_t value)
{
    UfsWb *wb = &u->wb;
    uint64_t fifo_max_bytes = ufs_unit_to_byte(u, value);

    if (fifo_max_bytes > wb->max_bytes) {
        return false;
    }

    u->attributes.max_fifo_wb_partial_flush_mode = cpu_to_be32(value);
    wb->fifo_max_bytes = fifo_max_bytes;
    ufs_wb_sync_buffer_size(u);

    return true;
}

static bool ufs_wb_pinned_max_size(UfsHc *u, uint32_t value)
{
    UfsWb *wb = &u->wb;
    uint64_t pinned_max_bytes = ufs_unit_to_byte(u, value);

    if (wb->max_bytes < wb->non_pinned_min_bytes + pinned_max_bytes) {
        return false;
    }

    u->attributes.pinned_wb_num_alloc_units = cpu_to_be32(value);
    wb->pinned_max_bytes = pinned_max_bytes;
    ufs_wb_sync_buffer_size(u);

    return true;
}

static bool ufs_wb_pinned_min_size(UfsHc *u, uint32_t value)
{
    UfsWb *wb = &u->wb;
    uint64_t non_pinned_min_bytes = ufs_unit_to_byte(u, value);

    if (wb->max_bytes < non_pinned_min_bytes + wb->pinned_max_bytes) {
        return false;
    }

    u->attributes.non_pinned_wb_min_num_alloc_units = cpu_to_be32(value);
    wb->non_pinned_min_bytes = non_pinned_min_bytes;
    ufs_wb_sync_buffer_size(u);

    return true;
}

static QueryRespCode ufs_hid_write_defrag_operation(UfsHc *u, uint32_t value)
{
    switch (value) {
    case UFS_HID_OP_DISABLE:
        ufs_hid_reset(u);
        break;
    case UFS_HID_OP_ANALYSIS:
    case UFS_HID_OP_DEFRAG:
        u->attributes.defrag_op = value;
        u->attributes.hid_state = UFS_HID_STATE_ANALYSIS_IN_PROGRESS;
        u->attributes.hid_prog_ratio = 0;
        break;
    default:
        return UFS_QUERY_RESULT_INVALID_VALUE;
    }

    trace_ufs_hid_defrag_operation(value, u->attributes.hid_state);
    return UFS_QUERY_RESULT_SUCCESS;
}

static QueryRespCode ufs_write_attr_value(UfsHc *u, uint8_t idn, uint32_t value)
{
    switch (idn) {
    case UFS_QUERY_ATTR_IDN_ACTIVE_ICC_LVL:
        if (value > UFS_QUERY_ATTR_ACTIVE_ICC_MAXVALUE) {
            return UFS_QUERY_RESULT_INVALID_VALUE;
        }
        u->attributes.active_icc_level = value;
        break;
    case UFS_QUERY_ATTR_IDN_MAX_DATA_IN:
        u->attributes.max_data_in_size = value;
        break;
    case UFS_QUERY_ATTR_IDN_MAX_DATA_OUT:
        u->attributes.max_data_out_size = value;
        break;
    case UFS_QUERY_ATTR_IDN_REF_CLK_FREQ:
        u->attributes.ref_clk_freq = value;
        break;
    case UFS_QUERY_ATTR_IDN_MAX_NUM_OF_RTT:
        u->attributes.max_num_of_rtt = value;
        break;
    case UFS_QUERY_ATTR_IDN_EE_CONTROL:
        u->attributes.exception_event_control = cpu_to_be16(value);
        break;
    case UFS_QUERY_ATTR_IDN_SECONDS_PASSED:
        u->attributes.seconds_passed = cpu_to_be32(value);
        break;
    case UFS_QUERY_ATTR_IDN_PSA_STATE:
        u->attributes.psa_state = value;
        break;
    case UFS_QUERY_ATTR_IDN_PSA_DATA_SIZE:
        u->attributes.psa_data_size = cpu_to_be32(value);
        break;
    case UFS_QUERY_ATTR_IDN_TIMESTAMP:
        u->attributes.timestamp = cpu_to_be64(value);
        break;
    case UFS_QUERY_ATTR_IDN_WB_BUFF_RESIZE_EN:
        if (value >= UFS_WB_RESIZE_OP_MAX) {
            return UFS_QUERY_RESULT_INVALID_VALUE;
        }
        ufs_wb_resize_op(u, value);
        break;
    case UFS_QUERY_ATTR_IDN_WB_BUFF_PARTIAL_FLUSH_MODE:
        if (value >= UFS_WB_FLUSH_MODE_MAX) {
            return UFS_QUERY_RESULT_INVALID_VALUE;
        }
        u->attributes.wb_buffer_partial_flush_mode = value;
        ufs_wb_sync_buffer_size(u);
        break;
    case UFS_QUERY_ATTR_IDN_MAX_FIFO_WB_PARTIAL_FLUSH_MODE:
        if (!ufs_wb_max_fifo(u, value)) {
            return UFS_QUERY_RESULT_INVALID_VALUE;
        }
        break;
    case UFS_QUERY_ATTR_IDN_PINNED_WB_NUM_ALLOC_UNITS:
        if (!ufs_wb_pinned_max_size(u, value)) {
            return UFS_QUERY_RESULT_INVALID_VALUE;
        }
        break;
    case UFS_QUERY_ATTR_IDN_NON_PINNED_WB_MIN_NUM_ALLOC_UNITS:
        if (!ufs_wb_pinned_min_size(u, value)) {
            return UFS_QUERY_RESULT_INVALID_VALUE;
        }
        break;
    case UFS_QUERY_ATTR_IDN_DEFRAG_OP:
        return ufs_hid_write_defrag_operation(u, value);
    case UFS_QUERY_ATTR_IDN_HID_SIZE:
        u->attributes.hid_size = cpu_to_be32(value);
        break;
    default:
        g_assert_not_reached();
        return 0;
    }
    return UFS_QUERY_RESULT_SUCCESS;
}

static QueryRespCode ufs_exec_query_attr(UfsRequest *req, int op)
{
    UfsHc *u = req->hc;
    uint8_t idn = req->req_upiu.qr.idn;
    uint32_t value;
    QueryRespCode ret;

    ret = ufs_attr_check_idn_valid(idn, op);
    if (ret) {
        return ret;
    }

    if (op == UFS_QUERY_ATTR_READ) {
        value = ufs_read_attr_value(u, idn);
        ret = UFS_QUERY_RESULT_SUCCESS;
    } else {
        value = be32_to_cpu(req->req_upiu.qr.value);
        ret = ufs_write_attr_value(u, idn, value);
    }
    req->rsp_upiu.qr.value = cpu_to_be32(value);
    return ret;
}

static const RpmbUnitDescriptor rpmb_unit_desc = {
    .length = sizeof(RpmbUnitDescriptor),
    .descriptor_idn = 2,
    .unit_index = UFS_UPIU_RPMB_WLUN,
    .lu_enable = 0,
};

static QueryRespCode ufs_read_unit_desc(UfsRequest *req)
{
    UfsHc *u = req->hc;
    uint8_t lun = req->req_upiu.qr.index;

    if (lun != UFS_UPIU_RPMB_WLUN &&
        (lun >= UFS_MAX_LUS || u->lus[lun] == NULL)) {
        trace_ufs_err_query_invalid_index(req->req_upiu.qr.opcode, lun);
        return UFS_QUERY_RESULT_INVALID_INDEX;
    }

    if (lun == UFS_UPIU_RPMB_WLUN) {
        RpmbUnitDescriptor desc = rpmb_unit_desc;

        if (u->params.rpmb_enable) {
            desc.lu_enable = 1;
            desc.logical_block_size = 8; /* 256-byte RPMB blocks */
            desc.logical_block_count =
                cpu_to_be64(UFS_RPMB_REGION_SIZE / 256);
        }
        memcpy(&req->rsp_upiu.qr.data, &desc, desc.length);
    } else {
        memcpy(&req->rsp_upiu.qr.data, &u->lus[lun]->unit_desc,
               sizeof(u->lus[lun]->unit_desc));
    }

    return UFS_QUERY_RESULT_SUCCESS;
}

static inline StringDescriptor manufacturer_str_desc(void)
{
    StringDescriptor desc = {
        .length = 0x12,
        .descriptor_idn = UFS_QUERY_DESC_IDN_STRING,
    };
    desc.UC[0] = cpu_to_be16('R');
    desc.UC[1] = cpu_to_be16('E');
    desc.UC[2] = cpu_to_be16('D');
    desc.UC[3] = cpu_to_be16('H');
    desc.UC[4] = cpu_to_be16('A');
    desc.UC[5] = cpu_to_be16('T');
    return desc;
}

static inline StringDescriptor product_name_str_desc(void)
{
    StringDescriptor desc = {
        .length = 0x22,
        .descriptor_idn = UFS_QUERY_DESC_IDN_STRING,
    };
    desc.UC[0] = cpu_to_be16('Q');
    desc.UC[1] = cpu_to_be16('E');
    desc.UC[2] = cpu_to_be16('M');
    desc.UC[3] = cpu_to_be16('U');
    desc.UC[4] = cpu_to_be16(' ');
    desc.UC[5] = cpu_to_be16('U');
    desc.UC[6] = cpu_to_be16('F');
    desc.UC[7] = cpu_to_be16('S');
    return desc;
}

static inline StringDescriptor product_rev_level_str_desc(void)
{
    StringDescriptor desc = {
        .length = 0x0a,
        .descriptor_idn = UFS_QUERY_DESC_IDN_STRING,
    };
    desc.UC[0] = cpu_to_be16('0');
    desc.UC[1] = cpu_to_be16('0');
    desc.UC[2] = cpu_to_be16('0');
    desc.UC[3] = cpu_to_be16('1');
    return desc;
}

static const StringDescriptor null_str_desc = {
    .length = 0x02,
    .descriptor_idn = UFS_QUERY_DESC_IDN_STRING,
};

static QueryRespCode ufs_read_string_desc(UfsRequest *req)
{
    UfsHc *u = req->hc;
    uint8_t index = req->req_upiu.qr.index;
    StringDescriptor desc;

    if (index == u->device_desc.manufacturer_name) {
        desc = manufacturer_str_desc();
        memcpy(&req->rsp_upiu.qr.data, &desc, desc.length);
    } else if (index == u->device_desc.product_name) {
        desc = product_name_str_desc();
        memcpy(&req->rsp_upiu.qr.data, &desc, desc.length);
    } else if (index == u->device_desc.serial_number) {
        memcpy(&req->rsp_upiu.qr.data, &null_str_desc, null_str_desc.length);
    } else if (index == u->device_desc.oem_id) {
        memcpy(&req->rsp_upiu.qr.data, &null_str_desc, null_str_desc.length);
    } else if (index == u->device_desc.product_revision_level) {
        desc = product_rev_level_str_desc();
        memcpy(&req->rsp_upiu.qr.data, &desc, desc.length);
    } else {
        trace_ufs_err_query_invalid_index(req->req_upiu.qr.opcode, index);
        return UFS_QUERY_RESULT_INVALID_INDEX;
    }
    return UFS_QUERY_RESULT_SUCCESS;
}

static inline InterconnectDescriptor interconnect_desc(void)
{
    InterconnectDescriptor desc = {
        .length = sizeof(InterconnectDescriptor),
        .descriptor_idn = UFS_QUERY_DESC_IDN_INTERCONNECT,
    };
    desc.bcd_unipro_version = cpu_to_be16(0x180);
    desc.bcd_mphy_version = cpu_to_be16(0x410);
    return desc;
}

static QueryRespCode ufs_read_desc(UfsRequest *req)
{
    UfsHc *u = req->hc;
    QueryRespCode status;
    uint8_t idn = req->req_upiu.qr.idn;
    uint8_t selector = req->req_upiu.qr.selector;
    uint16_t length = be16_to_cpu(req->req_upiu.qr.length);
    InterconnectDescriptor desc;
    if (selector != 0) {
        return UFS_QUERY_RESULT_INVALID_SELECTOR;
    }
    switch (idn) {
    case UFS_QUERY_DESC_IDN_DEVICE:
        memcpy(&req->rsp_upiu.qr.data, &u->device_desc, sizeof(u->device_desc));
        status = UFS_QUERY_RESULT_SUCCESS;
        break;
    case UFS_QUERY_DESC_IDN_CONFIGURATION:
        /*
         * Minimal configuration descriptor: header plus eight
         * 26-byte LU config entries (0xE6 total).  Boot enable
         * set, LU 0-3 enabled as in the r8q layout; SBL1 reads
         * this to confirm boot LU configuration.
         */
        memset(&req->rsp_upiu.qr.data, 0, 0xe6);
        req->rsp_upiu.qr.data[0] = 0xe6;
        req->rsp_upiu.qr.data[1] = UFS_QUERY_DESC_IDN_CONFIGURATION;
        req->rsp_upiu.qr.data[3] = 1; /* bBootEnable */
        req->rsp_upiu.qr.data[5] = 1; /* bInitPowerMode: active */
        req->rsp_upiu.qr.data[6] = 0x7f; /* bHighPriorityLUN */
        for (int i = 0; i < 4; i++) {
            uint8_t *lu = &req->rsp_upiu.qr.data[0x16 + i * 0x1a];

            lu[0] = 1; /* bLUEnable */
            lu[1] = (i == 1 || i == 2) ? 1 : 0; /* bBootLunID-ish */
        }
        status = UFS_QUERY_RESULT_SUCCESS;
        break;
    case UFS_QUERY_DESC_IDN_UNIT:
        status = ufs_read_unit_desc(req);
        break;
    case UFS_QUERY_DESC_IDN_GEOMETRY:
        memcpy(&req->rsp_upiu.qr.data, &u->geometry_desc,
               sizeof(u->geometry_desc));
        status = UFS_QUERY_RESULT_SUCCESS;
        break;
    case UFS_QUERY_DESC_IDN_INTERCONNECT: {
        desc = interconnect_desc();
        memcpy(&req->rsp_upiu.qr.data, &desc, sizeof(InterconnectDescriptor));
        status = UFS_QUERY_RESULT_SUCCESS;
        break;
    }
    case UFS_QUERY_DESC_IDN_STRING:
        status = ufs_read_string_desc(req);
        break;
    case UFS_QUERY_DESC_IDN_POWER:
        /* mocking of power descriptor is not supported */
        memset(&req->rsp_upiu.qr.data, 0, sizeof(PowerParametersDescriptor));
        req->rsp_upiu.qr.data[0] = sizeof(PowerParametersDescriptor);
        req->rsp_upiu.qr.data[1] = UFS_QUERY_DESC_IDN_POWER;
        status = UFS_QUERY_RESULT_SUCCESS;
        break;
    case UFS_QUERY_DESC_IDN_HEALTH:
        /* mocking of health descriptor is not supported */
        memset(&req->rsp_upiu.qr.data, 0, sizeof(DeviceHealthDescriptor));
        req->rsp_upiu.qr.data[0] = sizeof(DeviceHealthDescriptor);
        req->rsp_upiu.qr.data[1] = UFS_QUERY_DESC_IDN_HEALTH;
        status = UFS_QUERY_RESULT_SUCCESS;
        break;
    default:
        length = 0;
        trace_ufs_err_query_invalid_idn(req->req_upiu.qr.opcode, idn);
        status = UFS_QUERY_RESULT_INVALID_IDN;
    }

    if (length > req->rsp_upiu.qr.data[0]) {
        length = req->rsp_upiu.qr.data[0];
    }
    req->rsp_upiu.qr.length = cpu_to_be16(length);

    return status;
}

static QueryRespCode ufs_exec_query_read(UfsRequest *req)
{
    QueryRespCode status;
    switch (req->req_upiu.qr.opcode) {
    case UFS_UPIU_QUERY_OPCODE_NOP:
        status = UFS_QUERY_RESULT_SUCCESS;
        break;
    case UFS_UPIU_QUERY_OPCODE_READ_DESC:
        status = ufs_read_desc(req);
        break;
    case UFS_UPIU_QUERY_OPCODE_READ_ATTR:
        status = ufs_exec_query_attr(req, UFS_QUERY_ATTR_READ);
        break;
    case UFS_UPIU_QUERY_OPCODE_READ_FLAG:
        status = ufs_exec_query_flag(req, UFS_QUERY_FLAG_READ);
        break;
    default:
        trace_ufs_err_query_invalid_opcode(req->req_upiu.qr.opcode);
        status = UFS_QUERY_RESULT_INVALID_OPCODE;
        break;
    }

    return status;
}

static QueryRespCode ufs_exec_query_write(UfsRequest *req)
{
    QueryRespCode status;
    switch (req->req_upiu.qr.opcode) {
    case UFS_UPIU_QUERY_OPCODE_NOP:
        status = UFS_QUERY_RESULT_SUCCESS;
        break;
    case UFS_UPIU_QUERY_OPCODE_WRITE_DESC:
        /* write descriptor is not supported */
        status = UFS_QUERY_RESULT_NOT_WRITEABLE;
        break;
    case UFS_UPIU_QUERY_OPCODE_WRITE_ATTR:
        status = ufs_exec_query_attr(req, UFS_QUERY_ATTR_WRITE);
        break;
    case UFS_UPIU_QUERY_OPCODE_SET_FLAG:
        status = ufs_exec_query_flag(req, UFS_QUERY_FLAG_SET);
        break;
    case UFS_UPIU_QUERY_OPCODE_CLEAR_FLAG:
        status = ufs_exec_query_flag(req, UFS_QUERY_FLAG_CLEAR);
        break;
    case UFS_UPIU_QUERY_OPCODE_TOGGLE_FLAG:
        status = ufs_exec_query_flag(req, UFS_QUERY_FLAG_TOGGLE);
        break;
    default:
        trace_ufs_err_query_invalid_opcode(req->req_upiu.qr.opcode);
        status = UFS_QUERY_RESULT_INVALID_OPCODE;
        break;
    }

    return status;
}

static UfsReqResult ufs_exec_query_cmd(UfsRequest *req)
{
    uint8_t query_func = req->req_upiu.header.query_func;
    uint16_t data_segment_length;
    QueryRespCode status;

    trace_ufs_exec_query_cmd(req->slot, req->req_upiu.qr.opcode);
    if (query_func == UFS_UPIU_QUERY_FUNC_STANDARD_READ_REQUEST) {
        status = ufs_exec_query_read(req);
    } else if (query_func == UFS_UPIU_QUERY_FUNC_STANDARD_WRITE_REQUEST) {
        status = ufs_exec_query_write(req);
    } else {
        status = UFS_QUERY_RESULT_GENERAL_FAILURE;
    }

    data_segment_length = be16_to_cpu(req->rsp_upiu.qr.length);
    ufs_build_upiu_header(req, UFS_UPIU_TRANSACTION_QUERY_RSP, 0, status, 0,
                          data_segment_length);
    ufs_build_query_response(req);

    if (status != UFS_QUERY_RESULT_SUCCESS) {
        return UFS_REQUEST_FAIL;
    }
    return UFS_REQUEST_SUCCESS;
}

static void ufs_exec_req(UfsRequest *req)
{
    UfsReqResult req_result;

    if (ufs_dma_read_upiu(req)) {
        /* Do not leave the slot RUNNING with no completion. */
        ufs_complete_req(req, UFS_REQUEST_FAIL);
        return;
    }

    switch (req->req_upiu.header.trans_type) {
    case UFS_UPIU_TRANSACTION_NOP_OUT:
        req_result = ufs_exec_nop_cmd(req);
        break;
    case UFS_UPIU_TRANSACTION_COMMAND:
        req_result = ufs_exec_scsi_cmd(req);
        break;
    case UFS_UPIU_TRANSACTION_QUERY_REQ:
        req_result = ufs_exec_query_cmd(req);
        break;
    default:
        trace_ufs_err_invalid_trans_code(req->slot,
                                         req->req_upiu.header.trans_type);
        req_result = UFS_REQUEST_FAIL;
    }

    /*
     * The ufs_complete_req for scsi commands is handled by the
     * ufs_scsi_command_complete() callback function. Therefore, to avoid
     * duplicate processing, ufs_complete_req() is not called for scsi commands.
     */
    if (req_result != UFS_REQUEST_NO_COMPLETE) {
        ufs_complete_req(req, req_result);
    }
}

static void ufs_process_req(void *opaque)
{
    UfsHc *u = opaque;
    UfsRequest *req;
    int slot;

    for (slot = 0; slot < u->params.nutrs; slot++) {
        req = &u->req_list[slot];

        if (req->state != UFS_REQUEST_READY) {
            continue;
        }
        trace_ufs_process_req(slot);
        req->state = UFS_REQUEST_RUNNING;

        ufs_exec_req(req);
    }
}

void ufs_complete_req(UfsRequest *req, UfsReqResult req_result)
{
    UfsHc *u = req->hc;
    assert(req->state == UFS_REQUEST_RUNNING);

    switch (req_result) {
    case UFS_REQUEST_SUCCESS:
        req->utrd.header.dword_2 = cpu_to_le32(UFS_OCS_SUCCESS);
        break;
    case UFS_REQUEST_MISMATCH_DATA_BUF:
        req->utrd.header.dword_2 = cpu_to_le32(UFS_OCS_MISMATCH_DATA_BUF_SIZE);
        break;
    default:
        req->utrd.header.dword_2 = cpu_to_le32(UFS_OCS_INVALID_CMD_TABLE_ATTR);
        break;
    }

    req->state = UFS_REQUEST_COMPLETE;

    if (ufs_mcq_req(req)) {
        trace_ufs_mcq_complete_req(req->sq->sqid);
        QTAILQ_INSERT_TAIL(&req->sq->cq->req_list, req, entry);
        qemu_bh_schedule(req->sq->cq->bh);
    } else if (u->params.sync_completion) {
        trace_ufs_complete_req(req->slot);
        ufs_sendback_req(u);
    } else {
        trace_ufs_complete_req(req->slot);
        qemu_bh_schedule(u->complete_bh);
    }
}

static void ufs_clear_req(UfsRequest *req)
{
    if (req->sg != NULL) {
        qemu_sglist_destroy(req->sg);
        g_free(req->sg);
        req->sg = NULL;
        req->data_len = 0;
    }

    memset(&req->utrd, 0, sizeof(req->utrd));
    memset(&req->req_upiu, 0, sizeof(req->req_upiu));
    memset(&req->rsp_upiu, 0, sizeof(req->rsp_upiu));
}

static void ufs_sendback_req(void *opaque)
{
    UfsHc *u = opaque;
    UfsRequest *req;
    int slot;

    for (slot = 0; slot < u->params.nutrs; slot++) {
        req = &u->req_list[slot];

        if (req->state != UFS_REQUEST_COMPLETE) {
            continue;
        }

        if (ufs_dma_write_upiu(req)) {
            req->state = UFS_REQUEST_ERROR;
            continue;
        }

        /*
         * Response/UTRD DMA above is visible before any of the
         * completion bits; clear the doorbell and set the
         * completion notification before IS.UTRCS so a guest
         * polling IS never observes UTRCS with UTRLDBR still set
         * or UTRLCNR still clear.
         *
         * TODO: UTP Transfer Request Interrupt Aggregation Control is not yet
         * supported
         */
        u->reg.utrldbr &= ~(1u << slot);
        u->reg.utrlcnr |= (1u << slot);
        if (le32_to_cpu(req->utrd.header.dword_2) != UFS_OCS_SUCCESS ||
            le32_to_cpu(req->utrd.header.dword_0) & UFS_UTP_REQ_DESC_INT_CMD) {
            u->reg.is = FIELD_DP32(u->reg.is, IS, UTRCS, 1);
        }

        trace_ufs_sendback_req(req->slot);

        ufs_clear_req(req);
        req->state = UFS_REQUEST_IDLE;
    }

    ufs_irq_check(u);
    if (u->params.sync_completion) {
        qemu_cond_broadcast(&u->sync_cond);
    }
}

static inline uint64_t ufs_wb_total_flush_bytes(UfsHc *u)
{
    UfsWb *wb = &u->wb;
    uint64_t no_flush_bytes;

    switch (u->attributes.wb_buffer_partial_flush_mode) {
    case UFS_WB_FLUSH_NONE:
        no_flush_bytes = 0;
        break;
    case UFS_WB_FLUSH_FIFO:
        no_flush_bytes = wb->fifo_curr_bytes;
        break;
    case UFS_WB_FLUSH_PINNED:
        no_flush_bytes = (u->flags.unpin_en) ? 0 : wb->pinned_used_bytes;
        break;
    default:
        g_assert_not_reached();
        break;
    }

    if (wb->used_bytes < no_flush_bytes) {
        return 0;
    }

    return wb->used_bytes - no_flush_bytes;
}

#define UFS_WB_FLUSH_BYTES (4096 * 1024)
static void ufs_wb_process_flush(UfsHc *u)
{
    UfsWb *wb = &u->wb;
    uint64_t flush_bytes, total_flush_bytes;

    switch (u->attributes.wb_buffer_flush_status) {
    case UFS_WB_FLUSH_IDLE:
    case UFS_WB_FLUSH_SUSPENDED:
        if (!u->flags.wb_buffer_flush_en || !ufs_wb_total_flush_bytes(u)) {
            break;
        }

        u->attributes.wb_buffer_flush_status = UFS_WB_FLUSH_IN_PROGRESS;
        /* fallthrough */
    case UFS_WB_FLUSH_IN_PROGRESS:
        if (!u->flags.wb_buffer_flush_en) {
            u->attributes.wb_buffer_flush_status = UFS_WB_FLUSH_SUSPENDED;
            break;
        }

        total_flush_bytes = ufs_wb_total_flush_bytes(u);
        if (!total_flush_bytes) {
            u->attributes.wb_buffer_flush_status = UFS_WB_FLUSH_COMPLETED;
            break;
        }

        /* Flush Pinned first */
        if (wb->pinned_used_bytes && u->flags.unpin_en) {
            flush_bytes = MIN(wb->pinned_used_bytes, UFS_WB_FLUSH_BYTES);
            wb->pinned_used_bytes -= flush_bytes;
            wb->used_bytes -= flush_bytes;
        } else {
            flush_bytes = MIN(total_flush_bytes, UFS_WB_FLUSH_BYTES);
            wb->used_bytes -= flush_bytes;
        }

        u->attributes.wb_buffer_flush_status = UFS_WB_FLUSH_COMPLETED;
        /* fallthrough */
    case UFS_WB_FLUSH_COMPLETED:
        if (ufs_wb_total_flush_bytes(u)) {
            u->attributes.wb_buffer_flush_status =
                (u->flags.wb_buffer_flush_en) ? UFS_WB_FLUSH_IN_PROGRESS :
                                                UFS_WB_FLUSH_IDLE;
        }
    }
}

static void ufs_wb_process_resize(UfsHc *u)
{
    UfsWb *wb = &u->wb;

    if (u->attributes.wb_buffer_resize_status != UFS_WB_RESIZE_IN_PROGRESS) {
        return;
    }

    switch (u->attributes.wb_buffer_resize_en) {
    case UFS_WB_IDLE:
        /* Do nothing. Complete resize directly. */
        break;
    case UFS_WB_DECREASE:
        if (wb->curr_bytes <= wb->min_bytes ||
            wb->curr_bytes <= wb->used_bytes) {
            u->attributes.wb_buffer_resize_status = UFS_WB_RESIZE_FAILED;
            return;
        }

        if (wb->curr_bytes - wb->used_bytes >= wb->resize_bytes) {
            wb->curr_bytes -= wb->resize_bytes;
        } else {
            wb->curr_bytes = wb->used_bytes;
        }

        if (wb->curr_bytes < wb->min_bytes) {
            wb->curr_bytes = wb->min_bytes;
        }

        break;
    case UFS_WB_INCREASE:
        if (wb->curr_bytes >= wb->max_bytes) {
            u->attributes.wb_buffer_resize_status = UFS_WB_RESIZE_FAILED;
            return;
        }

        wb->curr_bytes += wb->resize_bytes;
        if (wb->curr_bytes >= wb->max_bytes) {
            wb->curr_bytes = wb->max_bytes;
        }

        break;
    default:
        g_assert_not_reached();
        break;
    }

    u->attributes.wb_buffer_resize_status = UFS_WB_RESIZE_COMPLETED;
}

static void ufs_hid_process(UfsHc *u)
{
    uint32_t requested, batch, done;

    switch (u->attributes.hid_state) {
    case UFS_HID_STATE_ANALYSIS_IN_PROGRESS:
        u->attributes.hid_avail_size = cpu_to_be32(u->hid_fragment_count);
        if (u->hid_fragment_count > 0) {
            u->attributes.hid_state = UFS_HID_STATE_DEFRAG_REQUIRED;
        } else {
            u->attributes.hid_state = UFS_HID_STATE_DEFRAG_NOT_REQUIRED;
        }

        if (u->attributes.defrag_op == UFS_HID_OP_ANALYSIS ||
            u->attributes.hid_state == UFS_HID_STATE_DEFRAG_NOT_REQUIRED) {
            u->attributes.defrag_op = UFS_HID_OP_DISABLE;
        }

        trace_ufs_hid_defrag_operation(u->attributes.defrag_op,
                                       u->attributes.hid_state);
        break;

    case UFS_HID_STATE_DEFRAG_REQUIRED:
        if (u->attributes.defrag_op != UFS_HID_OP_DEFRAG) {
            break;
        }

        requested = MIN(be32_to_cpu(u->attributes.hid_size),
                        be32_to_cpu(u->attributes.hid_avail_size));
        if (!requested) {
            u->attributes.hid_state = UFS_HID_STATE_DEFRAG_COMPLETED;
            u->attributes.defrag_op = UFS_HID_OP_DISABLE;
            u->attributes.hid_prog_ratio = UFS_HID_PROGRESS_COMPLETE;

            trace_ufs_hid_defrag_operation(u->attributes.defrag_op,
                                           u->attributes.hid_state);
            break;
        }

        u->attributes.hid_state = UFS_HID_STATE_DEFRAG_IN_PROGRESS;
        u->hid_defrag_total = requested;
        u->hid_defrag_remaining = requested;
        u->attributes.hid_prog_ratio = 0;
        break;

    case UFS_HID_STATE_DEFRAG_IN_PROGRESS:
        if (u->hid_defrag_remaining > 0) {
            batch = u->hid_defrag_remaining / UFS_HID_DEFRAG_BATCH_DIV;
            if (batch == 0) {
                batch = 1;
            }

            u->hid_defrag_remaining -= batch;
            u->hid_fragment_count -= batch;

            done = u->hid_defrag_total - u->hid_defrag_remaining;
            u->attributes.hid_prog_ratio =
                ((uint64_t)done * UFS_HID_PROGRESS_COMPLETE) /
                u->hid_defrag_total;

            trace_ufs_hid_defrag_progress(u->hid_defrag_remaining,
                                          u->attributes.hid_prog_ratio);
        }

        if (!u->hid_defrag_remaining) {
            u->attributes.hid_state = UFS_HID_STATE_DEFRAG_COMPLETED;
            u->attributes.defrag_op = UFS_HID_OP_DISABLE;
            u->attributes.hid_prog_ratio = UFS_HID_PROGRESS_COMPLETE;

            trace_ufs_hid_defrag_operation(u->attributes.defrag_op,
                                           u->attributes.hid_state);
        }

        break;

    default:
        break;
    }
}

static void ufs_process_idle(UfsHc *u)
{
    ufs_wb_process_flush(u);
    ufs_wb_process_resize(u);
    ufs_wb_sync_buffer_size(u);
    ufs_hid_process(u);
}

static inline bool ufs_check_idle(UfsHc *u)
{
    return !u->reg.utrldbr;
}

static inline bool ufs_mcq_check_idle(UfsHc *u)
{
    if (!u->params.mcq) {
        return true;
    }

    for (int qid = 0; qid < ARRAY_SIZE(u->sq); qid++) {
        if (!u->sq[qid]) {
            continue;
        }

        if (!ufs_mcq_sq_empty(u, qid)) {
            return false;
        }

        /* internal ongoing MCQ request check */
        UfsSq *sq = u->sq[qid];
        for (int i = 0; i < sq->size; i++) {
            if (sq->req[i].state != UFS_REQUEST_IDLE) {
                return false;
            }
        }
    }

    for (int qid = 0; qid < ARRAY_SIZE(u->cq); qid++) {
        if (!u->cq[qid]) {
            continue;
        }

        if (!ufs_mcq_cq_empty(u, qid)) {
            return false;
        }

        if (!QTAILQ_EMPTY(&u->cq[qid]->req_list)) {
            return false;
        }
    }

    return true;
}

#define UFS_IDLE_TIMER_TICK 100 /* 0.1s */
static void ufs_idle_timer_cb(void *opaque)
{
    UfsHc *u = opaque;
    int64_t now = qemu_clock_get_ms(QEMU_CLOCK_VIRTUAL_RT);

    if (ufs_check_idle(u) && ufs_mcq_check_idle(u)) {
        ufs_process_idle(u);
    }

    timer_mod(&u->idle_timer, now + UFS_IDLE_TIMER_TICK);
}

static bool ufs_check_constraints(UfsHc *u, Error **errp)
{
    if (u->params.nutrs > UFS_MAX_NUTRS) {
        error_setg(errp, "nutrs must be less than or equal to %d",
                   UFS_MAX_NUTRS);
        return false;
    }

    if (u->params.nutmrs > UFS_MAX_NUTMRS) {
        error_setg(errp, "nutmrs must be less than or equal to %d",
                   UFS_MAX_NUTMRS);
        return false;
    }

    if (u->params.mcq_maxq >= UFS_MAX_MCQ_QNUM) {
        error_setg(errp, "mcq-maxq must be less than %d", UFS_MAX_MCQ_QNUM);
        return false;
    }

    if (u->params.wb_min_size > u->params.wb_max_size) {
        error_setg(errp, "wb-min-size must be less than or equal wb-max-size");
        return false;
    }

    return true;
}

static void ufs_init_state(UfsHc *u)
{
    u->req_list = g_new0(UfsRequest, u->params.nutrs);

    for (int i = 0; i < u->params.nutrs; i++) {
        u->req_list[i].hc = u;
        u->req_list[i].slot = i;
        u->req_list[i].sg = NULL;
        u->req_list[i].state = UFS_REQUEST_IDLE;
    }

    qemu_cond_init(&u->sync_cond);
    u->doorbell_bh = qemu_bh_new_guarded(ufs_process_req, u,
                                         &u->dev->mem_reentrancy_guard);
    u->complete_bh = qemu_bh_new_guarded(ufs_sendback_req, u,
                                         &u->dev->mem_reentrancy_guard);

    if (u->params.mcq) {
        memset(u->sq, 0, sizeof(u->sq));
        memset(u->cq, 0, sizeof(u->cq));
    }
}

static void ufs_wb_init(UfsHc *u)
{
    UfsWb *wb = &u->wb;
    uint32_t max_units = u->params.wb_max_size;
    uint32_t min_units = u->params.wb_min_size;

    wb->max_bytes = ufs_unit_to_byte(u, max_units);
    wb->min_bytes = ufs_unit_to_byte(u, min_units);

    wb->curr_bytes = wb->max_bytes;
    wb->used_bytes = 0;
    wb->resize_bytes = (wb->max_bytes - wb->min_bytes) / 10;

    u->attributes.wb_buffer_flush_status = UFS_WB_FLUSH_IDLE;
    u->attributes.available_wb_buffer_size = 0xA;
    u->attributes.wb_buffer_life_time_est = 0x1;
    u->attributes.current_wb_buffer_size = cpu_to_be32(max_units);

    u->attributes.wb_buffer_resize_hint = UFS_WB_HINT_KEEP;
    u->attributes.wb_buffer_resize_status = UFS_WB_RESIZE_IDLE;

    u->attributes.wb_buffer_partial_flush_mode = UFS_WB_FLUSH_NONE;

    u->attributes.max_fifo_wb_partial_flush_mode = cpu_to_be32(max_units);
    u->attributes.curr_fifo_wb_partial_flush_mode = cpu_to_be32(max_units);

    wb->fifo_max_bytes = ufs_unit_to_byte(u, max_units);
    wb->fifo_curr_bytes = ufs_unit_to_byte(u, max_units);

    u->attributes.pinned_wb_num_alloc_units = cpu_to_be32(max_units);
    u->attributes.non_pinned_wb_min_num_alloc_units = 0;

    wb->pinned_curr_bytes = 0;
    wb->pinned_used_bytes = 0;
    wb->pinned_max_bytes = ufs_unit_to_byte(u, max_units);
    wb->non_pinned_min_bytes = 0;
    wb->pinned_total_written_bytes = 0;
}

/*
 * Controller identity registers: read-only to the guest, so
 * re-applying them in post_load is safe and keeps snapshots
 * captured before an identity change (stage 65) honest --
 * the restored regfile otherwise resurrects the old VER /
 * HW_VERSION / CAP.CS the stock kernel already rejected.
 */
static void ufs_apply_identity(UfsHc *u)
{
    u->reg.ver = u->params.hci_version ? u->params.hci_version
                                       : UFS_SPEC_VER;
    u->reg.cap = FIELD_DP32(u->reg.cap, CAP, CS,
                            u->params.qcom_hw_version != 0);
    if (u->params.qcom_hw_version) {
        /*
         * Qualcomm vendor block (Samsung 4.19 ufs-qcom.h):
         * REG_UFS_HW_VERSION at +0xe4 is rsvd8[9] in the generic
         * register file (vendor regs +0xc0..+0xfc).  The driver
         * keys its whole quirk/capability set off hw_ver.major
         * (ufs_qcom_get_controller_revision): reading 0 made it
         * take the pre-v2 path, ioremap resource[1] (the ICE
         * window 0x1d90000) as dev_ref_clk_ctrl, and the later
         * crypto init then failed "can't request region" -16.
         * Crypto caps (ufshci.h CCAP +0x100, CRYPTOCAP +0x104):
         * 2 caps (AES-XTS 128/256, 4 KiB data unit), 32 keyslots
         * (config_count 31), config array at 0x200.  Exact
         * silicon cap/keyslot counts unverified; decode-accepted
         * values the qti crypto init requires (CAP.CS set, CCAP
         * non-zero, config array at ptr 2 = +0x200 in-regfile).
         */
        u->reg.rsvd8[9] = u->params.qcom_hw_version;
        u->reg.ccap = 2 | (31 << 8) | (2 << 24);
        /* CRYPTOCAP[0..1]: alg AES-XTS(0), sdus_mask 8 (4 KiB),
         * key_size 128(1)/256(3) -- rsvd9[0..1] at +0x104. */
        u->reg.rsvd9[0] = (8 << 8) | (1 << 16);
        u->reg.rsvd9[1] = (8 << 8) | (3 << 16);
    }
}

static void ufs_init_hc(UfsHc *u)
{
    uint32_t cap = 0;
    uint32_t mcqconfig = 0;
    uint32_t mcqcap = 0;
    uint32_t ext_wb_sup = WB_RESIZE | WB_FIFO | WB_PINNED;
    uint32_t ext_ufs_feat_sup = UFS_DEV_WB_SUPPORT | UFS_DEV_HIGH_TEMP_NOTIF |
                                UFS_DEV_LOW_TEMP_NOTIF | UFS_DEV_HID_SUPPORT;
    int64_t now = qemu_clock_get_ms(QEMU_CLOCK_VIRTUAL_RT);

    u->reg_size = pow2ceil(ufs_reg_size(u));

    memset(&u->reg, 0, sizeof(u->reg));
    memset(&u->mcq_reg, 0, sizeof(u->mcq_reg));
    memset(&u->mcq_op_reg, 0, sizeof(u->mcq_op_reg));
    cap = FIELD_DP32(cap, CAP, NUTRS, (u->params.nutrs - 1));
    cap = FIELD_DP32(cap, CAP, RTT, 2);
    cap = FIELD_DP32(cap, CAP, NUTMRS, (u->params.nutmrs - 1));
    cap = FIELD_DP32(cap, CAP, AUTOH8, 0);
    cap = FIELD_DP32(cap, CAP, 64AS, 1);
    cap = FIELD_DP32(cap, CAP, OODDS, 0);
    cap = FIELD_DP32(cap, CAP, UICDMETMS, 0);
    cap = FIELD_DP32(cap, CAP, CS, u->params.qcom_hw_version != 0);
    cap = FIELD_DP32(cap, CAP, LSDBS, 0);
    cap = FIELD_DP32(cap, CAP, MCQS, u->params.mcq);
    u->reg.cap = cap;

    if (u->params.mcq) {
        mcqconfig = FIELD_DP32(mcqconfig, MCQCONFIG, MAC, 0x1f);
        u->reg.mcqconfig = mcqconfig;

        mcqcap = FIELD_DP32(mcqcap, MCQCAP, MAXQ, u->params.mcq_maxq - 1);
        mcqcap = FIELD_DP32(mcqcap, MCQCAP, RRP, 1);
        mcqcap = FIELD_DP32(mcqcap, MCQCAP, QCFGPTR, UFS_MCQ_QCFGPTR);
        u->reg.mcqcap = mcqcap;

        for (int i = 0; i < ARRAY_SIZE(u->mcq_reg); i++) {
            uint64_t addr = ufs_mcq_op_reg_addr(u, i);
            u->mcq_reg[i].sqdao = addr;
            u->mcq_reg[i].sqisao = addr + sizeof(UfsMcqSqReg);
            addr += sizeof(UfsMcqSqReg);
            u->mcq_reg[i].cqdao = addr + sizeof(UfsMcqSqIntReg);
            addr += sizeof(UfsMcqSqIntReg);
            u->mcq_reg[i].cqisao = addr + sizeof(UfsMcqCqReg);
        }
    }
    ufs_apply_identity(u);
    if (u->params.pre_enabled) {
        /*
         * Boot ROM already enabled the controller and brought the
         * link up to load the bootloader; SBL1 polls HCS.UCRDY
         * before ever writing HCE.
         */
        u->reg.hce = FIELD_DP32(u->reg.hce, HCE, HCE, 1);
        u->reg.hcs = FIELD_DP32(u->reg.hcs, HCS, UCRDY, 1);
        u->reg.hcs = FIELD_DP32(u->reg.hcs, HCS, DP, 1);
        u->reg.hcs = FIELD_DP32(u->reg.hcs, HCS, UTRLRDY, 1);
        u->reg.hcs = FIELD_DP32(u->reg.hcs, HCS, UTMRLRDY, 1);
    }

    r8q_strict_fsm_init(&u->strict_fsm, "ufs", "hc",
                        ufs_strict_state_names, ufs_strict_allowed,
                        ARRAY_SIZE(ufs_strict_state_names),
                        u->params.pre_enabled ? UFS_STRICT_LINK_UP
                                              : UFS_STRICT_RESET,
                        "UFSHCI: HCE/UCRDY, then DME_LINK_STARTUP, "
                        "then UTRLRSR; doorbell before that is "
                        "ignored by hw and the slot never completes");
    u->strict_poll_is = (R8qStrictPoll) {
        .peripheral = "ufs", .rule = "is-poll-spin", .reg = "IS",
        .offset = A_IS,
        .reference = "IS unchanged across poll bound: completion "
                     "never arrived or IRQ ack was missed",
    };
    u->strict_poll_hcs = (R8qStrictPoll) {
        .peripheral = "ufs", .rule = "hcs-poll-spin", .reg = "HCS",
        .offset = A_HCS,
        .reference = "HCS.UCRDY never set across poll bound: "
                     "HCE was not enabled or link never came up",
    };

    memset(&u->device_desc, 0, sizeof(DeviceDescriptor));
    u->device_desc.length = sizeof(DeviceDescriptor);
    u->device_desc.descriptor_idn = UFS_QUERY_DESC_IDN_DEVICE;
    u->device_desc.device_sub_class = 0x01;
    u->device_desc.number_lu = 0x00;
    u->device_desc.number_wlu = 0x04;
    /* TODO: Revisit it when Power Management is implemented */
    u->device_desc.init_power_mode = 0x01; /* Active Mode */
    u->device_desc.high_priority_lun = 0x7F; /* Same Priority */
    u->device_desc.spec_version = cpu_to_be16(UFS_SPEC_VER);
    u->device_desc.manufacturer_name = 0x00;
    u->device_desc.product_name = 0x01;
    u->device_desc.serial_number = 0x02;
    u->device_desc.oem_id = 0x03;
    u->device_desc.ud_0_base_offset = 0x16;
    u->device_desc.ud_config_p_length = 0x1A;
    u->device_desc.device_rtt_cap = 0x02;
    u->device_desc.ufs_features_support = UFS_DEV_HIGH_TEMP_NOTIF |
        UFS_DEV_LOW_TEMP_NOTIF;
    u->device_desc.queue_depth = u->params.nutrs;
    u->device_desc.product_revision_level = 0x04;
    u->device_desc.extended_wb_support |= cpu_to_be16(ext_wb_sup);
    u->device_desc.extended_ufs_features_support =
        cpu_to_be32((ext_ufs_feat_sup));
    u->device_desc.write_booster_buffer_preserve_user_space_en = 0x01;
    u->device_desc.write_booster_buffer_type = 0x01;
    u->device_desc.num_shared_write_booster_buffer_alloc_units =
        cpu_to_be32(u->params.wb_max_size);

    memset(&u->geometry_desc, 0, sizeof(GeometryDescriptor));
    u->geometry_desc.length = sizeof(GeometryDescriptor);
    u->geometry_desc.descriptor_idn = UFS_QUERY_DESC_IDN_GEOMETRY;
    u->geometry_desc.max_number_lu = (UFS_MAX_LUS == 32) ? 0x1 : 0x0;
    u->geometry_desc.segment_size = cpu_to_be32(0x2000); /* 4MB: 8192 * 512B */
    u->geometry_desc.allocation_unit_size = 0x1; /* 4MB: 1 segment */
    u->geometry_desc.min_addr_block_size = 0x8; /* 4KB */
    u->geometry_desc.max_in_buffer_size = 0x8;
    u->geometry_desc.max_out_buffer_size = 0x8;
    u->geometry_desc.rpmb_read_write_size = 0x40;
    u->geometry_desc.data_ordering =
        0x0; /* out-of-order data transfer is not supported */
    u->geometry_desc.max_context_id_number = 0x5;
    u->geometry_desc.supported_memory_types = cpu_to_be16(0x8001);
    u->geometry_desc.write_booster_buffer_max_n_alloc_units =
        cpu_to_be32(u->params.wb_max_size);
    u->geometry_desc.device_max_write_booster_l_us = 0x1;
    u->geometry_desc.write_booster_buffer_cap_adj_fac = 0x3;
    u->geometry_desc.supported_write_booster_buffer_user_space_reduction_types =
        0x1;
    u->geometry_desc.supported_write_booster_buffer_types =
        0x1; /* lu-dedicated buffer type is not supported */

    /*
     * Logical units attach after the controller is realised and
     * stay attached across reset (the flash persists), but this
     * function also runs from ufs_hc_reset().  Recompute the
     * descriptor fields ufs_add_lu() maintains incrementally --
     * bNumberLU and total raw capacity -- from the attached LUs
     * instead of leaving the memset values: stock DXE UFSDxe
     * reads bNumberLU to decide how many BlockIO handles to
     * install, and a reset-zeroed 0 silently installs none.
     */
    for (int i = 0; i < UFS_MAX_LUS; i++) {
        if (u->lus[i]) {
            uint64_t raw_cap = be64_to_cpu(
                u->geometry_desc.total_raw_device_capacity);

            u->device_desc.number_lu++;
            raw_cap += be64_to_cpu(u->lus[i]->unit_desc.logical_block_count) <<
                   (UFS_BLOCK_SIZE_SHIFT - UFS_GEOMETRY_CAPACITY_SHIFT);
            u->geometry_desc.total_raw_device_capacity = cpu_to_be64(raw_cap);
        }
    }

    memset(&u->attributes, 0, sizeof(u->attributes));
    u->attributes.max_data_in_size = 0x08;
    u->attributes.max_data_out_size = 0x08;
    u->attributes.ref_clk_freq = 0x01; /* 26 MHz */
    /* configure descriptor is not supported */
    u->attributes.config_descr_lock = 0x01;
    u->attributes.max_num_of_rtt = 0x02;
    u->attributes.device_too_high_temp_boundary = UFS_TOO_HIGH_TEMP_BOUNDARY;
    u->attributes.device_too_low_temp_boundary = UFS_TOO_LOW_TEMP_BOUNDARY;
    u->attributes.hid_avail_size = cpu_to_be32(0xFFFFFFFF);
    u->attributes.hid_size = cpu_to_be32(0xFFFFFFFF);

    memset(&u->flags, 0, sizeof(u->flags));
    u->flags.permanently_disable_fw_update = 1;

    ufs_wb_init(u);

    /*
     * The temperature value is fixed to UFS_TEMPERATURE and does not change
     * dynamically
     */
    u->temperature = UFS_TEMPERATURE;

    timer_init_ms(&u->idle_timer, QEMU_CLOCK_VIRTUAL_RT, ufs_idle_timer_cb, u);
    timer_mod(&u->idle_timer, now + UFS_IDLE_TIMER_TICK);
}

bool ufs_hc_realize(UfsHc *u, DeviceState *dev, uint32_t min_mmio_size,
                    Error **errp)
{
    if (!ufs_check_constraints(u, errp)) {
        return false;
    }

    assert(u->dma_as);
    u->dev = dev;

    /*
     * Name the bus after the wrapper's device id, as the PCI device
     * always has, so logical units attach with bus=<id> on both
     * transports.  With no id, qbus_init() falls back to an
     * automatically generated name.
     */
    qbus_init(&u->bus, sizeof(UfsBus), TYPE_UFS_BUS, dev, dev->id);
    u->bus.hc = u;

    ufs_init_state(u);
    ufs_init_hc(u);

    /*
     * The register file is u->reg_size bytes (0x2000 today: base
     * registers, MCQ config at 0x400, MCQ operation registers at
     * 0x1000).  A wrapper may floor the region at its SoC window
     * size; offsets past the register file read as 0 and ignore
     * writes in ufs_mmio_read()/ufs_mmio_write(), so a larger
     * window is safe and vendor registers in the tail simply
     * behave as unimplemented.
     */
    memory_region_init_io(&u->iomem, OBJECT(dev), &ufs_mmio_ops, u, "ufs",
                          MAX(u->reg_size, min_mmio_size));

    ufs_init_wlu(&u->report_wlu, UFS_UPIU_REPORT_LUNS_WLUN);
    ufs_init_wlu(&u->dev_wlu, UFS_UPIU_UFS_DEVICE_WLUN);
    ufs_init_wlu(&u->boot_wlu, UFS_UPIU_BOOT_WLUN);
    ufs_init_wlu(&u->rpmb_wlu, UFS_UPIU_RPMB_WLUN);

    if (u->params.rpmb_seed) {
        g_autofree char *contents = NULL;
        gsize len = 0;
        GError *gerr = NULL;

        if (!g_file_get_contents(u->params.rpmb_seed, &contents, &len,
                                 &gerr)) {
            error_setg(errp, "rpmb-seed: %s", gerr->message);
            g_error_free(gerr);
            return false;
        }
        if (len > UFS_RPMB_REGION_SIZE) {
            error_setg(errp, "rpmb-seed: %zu bytes exceeds region size",
                       len);
            return false;
        }
        u->rpmb[0].data = g_malloc0(UFS_RPMB_REGION_SIZE);
        memcpy(u->rpmb[0].data, contents, len);
        u->params.rpmb_enable = true;
        warn_report("ufs: rpmb-seed %s loaded into RPMB region 0 "
                    "(labelled deviation, not device state)",
                    u->params.rpmb_seed);
    }
    if (u->params.rpmb_accept_any_mac) {
        u->params.rpmb_enable = true;
        warn_report("ufs: rpmb-accept-any-mac on (labelled deviation "
                    "at the storage layer, path 3 in "
                    "contrib/r8q/RPMB-PROVISIONING.md): RPMB "
                    "request MACs are not verified; stock "
                    "behaviour is the default");
    }

    return true;
}

void ufs_hc_reset(UfsHc *u)
{
    /*
     * Warm SoC reset: the host controller returns to its
     * power-on register state and drops its IRQ.  Without
     * this, first-boot interrupt status/enable survive
     * into the second boot (TZ sec-data completion
     * requests a reset at 0x0c264000) and SBL1 takes an
     * IRQ storm before its handler is ready.  LU contents
     * persist, like the flash itself.
     */
    timer_del(&u->idle_timer);
    for (int i = 0; i < u->params.nutrs; i++) {
        ufs_clear_req(&u->req_list[i]);
        u->req_list[i].state = UFS_REQUEST_IDLE;
    }
    memset(&u->strict_fsm, 0, sizeof(u->strict_fsm));
    memset(&u->strict_poll_is, 0, sizeof(u->strict_poll_is));
    memset(&u->strict_poll_hcs, 0, sizeof(u->strict_poll_hcs));
    u->strict_origin_pc = 0;
    u->hid_fragment_count = 0;
    u->hid_defrag_total = 0;
    u->hid_defrag_remaining = 0;
    ufs_init_hc(u);
    if (u->irq) {
        qemu_set_irq(u->irq, 0);
    }
}

void ufs_hc_unrealize(UfsHc *u)
{
    timer_del(&u->idle_timer);

    qemu_bh_delete(u->doorbell_bh);
    qemu_bh_delete(u->complete_bh);

    for (int i = 0; i < u->params.nutrs; i++) {
        ufs_clear_req(&u->req_list[i]);
    }
    g_free(u->req_list);

    for (int i = 0; i < ARRAY_SIZE(u->sq); i++) {
        if (u->sq[i]) {
            ufs_mcq_free_sq(u->sq[i]);
            u->sq[i] = NULL;
        }
    }
    for (int i = 0; i < ARRAY_SIZE(u->cq); i++) {
        if (u->cq[i]) {
            ufs_mcq_free_cq(u->cq[i]);
            u->cq[i] = NULL;
        }
    }
}

/*
 * Snapshot/migration state for the host-controller core.
 *
 * Saved: the guest-visible register file, MCQ register files,
 * device/geometry descriptors, attributes, flags, write-booster
 * accounting, temperature and HID fragmentation counters -- all
 * plain data the guest may have programmed before the snapshot
 * point (e.g. ABL's UFSDxe setup before kernel entry).
 *
 * Not saved, by design: in-flight transfer requests.  pre_save
 * refuses while any request slot is non-idle or a doorbell bit is
 * still set, so a snapshot is only taken at a quiescent point and
 * never silently drops a transfer.  LU contents live in the block
 * backends (shared-storage migration assumption; with
 * snapshot=on overlays, guest writes do not survive a restore --
 * acceptable for the read-only boot chain, and the reason the
 * snapshot runner documents it).  Strict-validation observation
 * state is host-side only and restarts fresh.
 */
static int ufs_hc_pre_save(void *opaque)
{
    UfsHc *u = opaque;

    for (int i = 0; i < u->params.nutrs; i++) {
        if (u->req_list[i].state != UFS_REQUEST_IDLE) {
            error_report("ufs: snapshot refused, request slot %d "
                         "in flight (state %d)", i,
                         u->req_list[i].state);
            return -EBUSY;
        }
    }
    if (u->reg.utrldbr || u->reg.utmrldbr) {
        error_report("ufs: snapshot refused, doorbell pending "
                     "(utrldbr=%#x utmrldbr=%#x)",
                     u->reg.utrldbr, u->reg.utmrldbr);
        return -EBUSY;
    }
    return 0;
}

static int ufs_hc_post_load(void *opaque, int version_id)
{
    UfsHc *u = opaque;
    int64_t now = qemu_clock_get_ms(QEMU_CLOCK_VIRTUAL_RT);

    /* Re-derive host-side runtime state around the restored data. */
    ufs_apply_identity(u);
    timer_mod(&u->idle_timer, now + UFS_IDLE_TIMER_TICK);
    if (u->irq) {
        qemu_set_irq(u->irq, !!(u->reg.is & u->reg.ie &
                                 UFS_INTR_MASK));
    }
    return 0;
}

static bool ufs_rpmb_accept_any_mac_needed(void *opaque)
{
    UfsHc *u = opaque;

    return u->params.rpmb_accept_any_mac;
}

static const VMStateDescription vmstate_ufs_rpmb_accept_any_mac = {
    .name = "ufs/hc/rpmb-accept-any-mac",
    .version_id = 1,
    .minimum_version_id = 1,
    .needed = ufs_rpmb_accept_any_mac_needed,
    .fields = (const VMStateField[]) {
        VMSTATE_BOOL(params.rpmb_accept_any_mac, UfsHc),
        VMSTATE_END_OF_LIST()
    }
};

const VMStateDescription vmstate_ufs_hc = {
    .name = "ufs/hc",
    .version_id = 1,
    .minimum_version_id = 1,
    .pre_save = ufs_hc_pre_save,
    .post_load = ufs_hc_post_load,
    .fields = (const VMStateField[]) {
        VMSTATE_BUFFER_UNSAFE(reg, UfsHc, 0, sizeof(((UfsHc *)0)->reg)),
        VMSTATE_BUFFER_UNSAFE(mcq_reg, UfsHc, 0, sizeof(((UfsHc *)0)->mcq_reg)),
        VMSTATE_BUFFER_UNSAFE(mcq_op_reg, UfsHc, 0, sizeof(((UfsHc *)0)->mcq_op_reg)),
        VMSTATE_BUFFER_UNSAFE(device_desc, UfsHc, 0, sizeof(((UfsHc *)0)->device_desc)),
        VMSTATE_BUFFER_UNSAFE(geometry_desc, UfsHc, 0, sizeof(((UfsHc *)0)->geometry_desc)),
        VMSTATE_BUFFER_UNSAFE(attributes, UfsHc, 0, sizeof(((UfsHc *)0)->attributes)),
        VMSTATE_BUFFER_UNSAFE(flags, UfsHc, 0, sizeof(((UfsHc *)0)->flags)),
        VMSTATE_UINT64(wb.max_bytes, UfsHc),
        VMSTATE_UINT64(wb.min_bytes, UfsHc),
        VMSTATE_UINT64(wb.curr_bytes, UfsHc),
        VMSTATE_UINT64(wb.used_bytes, UfsHc),
        VMSTATE_UINT64(wb.resize_bytes, UfsHc),
        VMSTATE_UINT64(wb.fifo_max_bytes, UfsHc),
        VMSTATE_UINT64(wb.fifo_curr_bytes, UfsHc),
        VMSTATE_UINT64(wb.pinned_max_bytes, UfsHc),
        VMSTATE_UINT64(wb.non_pinned_min_bytes, UfsHc),
        VMSTATE_UINT64(wb.pinned_curr_bytes, UfsHc),
        VMSTATE_UINT64(wb.pinned_used_bytes, UfsHc),
        VMSTATE_UINT64(wb.pinned_total_written_bytes, UfsHc),
        VMSTATE_UINT8(temperature, UfsHc),
        VMSTATE_UINT32(hid_fragment_count, UfsHc),
        VMSTATE_UINT32(hid_defrag_total, UfsHc),
        VMSTATE_UINT32(hid_defrag_remaining, UfsHc),
        VMSTATE_END_OF_LIST()
    },
    .subsections = (const VMStateDescription * const []) {
        &vmstate_ufs_rpmb_accept_any_mac,
        NULL
    }
};

void ufs_hc_class_init(ObjectClass *oc)
{
    DeviceClass *dc = DEVICE_CLASS(oc);

    set_bit(DEVICE_CATEGORY_STORAGE, dc->categories);
    dc->desc = "Universal Flash Storage";
    /* dc->vmsd is the wrapper's: it embeds vmstate_ufs_hc. */
}

static bool ufs_bus_check_address(BusState *qbus, DeviceState *qdev,
                                  Error **errp)
{
    if (strcmp(object_get_typename(OBJECT(qdev)), TYPE_UFS_LU) != 0) {
        error_setg(errp, "%s cannot be connected to ufs-bus",
                   object_get_typename(OBJECT(qdev)));
        return false;
    }

    return true;
}

static char *ufs_bus_get_dev_path(DeviceState *dev)
{
    BusState *bus = qdev_get_parent_bus(dev);

    return qdev_get_dev_path(bus->parent);
}

static void ufs_bus_class_init(ObjectClass *class, const void *data)
{
    BusClass *bc = BUS_CLASS(class);
    bc->get_dev_path = ufs_bus_get_dev_path;
    bc->check_address = ufs_bus_check_address;
}

static const TypeInfo ufs_bus_info = {
    .name = TYPE_UFS_BUS,
    .parent = TYPE_BUS,
    .class_init = ufs_bus_class_init,
    .class_size = sizeof(UfsBusClass),
    .instance_size = sizeof(UfsBus),
};

static void ufs_register_types(void)
{
    type_register_static(&ufs_bus_info);
}

type_init(ufs_register_types)
