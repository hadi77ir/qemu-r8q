/*
 * QEMU UFS
 *
 * Copyright (c) 2023 Samsung Electronics Co., Ltd. All rights reserved.
 *
 * Written by Jeuk Kim <jeuk20.kim@samsung.com>
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef HW_UFS_UFS_H
#define HW_UFS_UFS_H

#include "hw/core/irq.h"
#include "hw/misc/r8q-strict.h"
#include "hw/core/qdev.h"
#include "hw/core/qdev-properties.h"
#include "hw/scsi/scsi.h"
#include "scsi/constants.h"
#include "qemu/thread.h"
#include "qemu/timer.h"
#include "system/memory.h"
#include "block/ufs.h"
#include "migration/vmstate.h"

#define UFS_MAX_LUS 32
#define UFS_MAX_MCQ_QNUM 32
#define UFS_BLOCK_SIZE_SHIFT 12
#define UFS_BLOCK_SIZE (1 << UFS_BLOCK_SIZE_SHIFT)

typedef struct UfsBusClass {
    BusClass parent_class;
    bool (*parent_check_address)(BusState *bus, DeviceState *dev, Error **errp);
} UfsBusClass;

typedef struct UfsBus {
    BusState parent_bus;
    /*
     * Host controller owning this bus (embedded in a PCI or SysBus
     * wrapper device; see ufs-pci.c / ufs-sysbus.c).
     */
    struct UfsHc *hc;
} UfsBus;

#define TYPE_UFS_BUS "ufs-bus"
DECLARE_OBJ_CHECKERS(UfsBus, UfsBusClass, UFS_BUS, TYPE_UFS_BUS)

typedef enum UfsRequestState {
    UFS_REQUEST_IDLE = 0,
    UFS_REQUEST_READY = 1,
    UFS_REQUEST_RUNNING = 2,
    UFS_REQUEST_COMPLETE = 3,
    UFS_REQUEST_ERROR = 4,
} UfsRequestState;

typedef enum UfsReqResult {
    UFS_REQUEST_SUCCESS = 0,
    UFS_REQUEST_FAIL = 1,
    UFS_REQUEST_NO_COMPLETE = 2,
    /* The PRDT describes less data than the command moves */
    UFS_REQUEST_MISMATCH_DATA_BUF = 3,
} UfsReqResult;

#define UFS_INVALID_SLOT (-1)
typedef struct UfsRequest {
    struct UfsHc *hc;
    UfsRequestState state;
    int slot; /* -1 when it's a MCQ request */

    UtpTransferReqDesc utrd;
    UtpUpiuReq req_upiu;
    UtpUpiuRsp rsp_upiu;

    /* for scsi command */
    QEMUSGList *sg;
    uint32_t data_len;

    /* for MCQ */
    struct UfsSq *sq;
    struct UfsCqEntry cqe;
    QTAILQ_ENTRY(UfsRequest) entry;
} UfsRequest;

static inline bool ufs_mcq_req(UfsRequest *req)
{
    return req->sq != NULL;
}

struct UfsLu;
typedef UfsReqResult (*UfsScsiOp)(struct UfsLu *, UfsRequest *);

typedef struct UfsLu {
    DeviceState qdev;
    uint8_t lun;
    UnitDescriptor unit_desc;
    SCSIBus bus;
    SCSIDevice *scsi_dev;
    BlockConf conf;
    UfsScsiOp scsi_op;
} UfsLu;

typedef struct UfsParams {
    char *serial;
    uint8_t nutrs; /* Number of UTP Transfer Request Slots */
    uint8_t nutmrs; /* Number of UTP Task Management Request Slots */
    bool mcq; /* Multiple Command Queue support */
    uint8_t mcq_qcfgptr; /* MCQ Queue Configuration Pointer in MCQCAP */
    uint8_t mcq_maxq; /* MCQ Maximum number of Queues */
    uint32_t wb_max_size; /* WB Maximum allocation units */
    uint32_t wb_min_size; /* WB Minimum allocation units */
    bool pre_enabled; /* HCE/UCRDY already set (boot ROM left it on) */
    /*
     * Complete transfer-list requests before the doorbell write
     * returns (see ufs_process_db()).  For boot firmware that polls
     * IS.UTRCS against a host-wall-clock timer with a timeout far
     * shorter than QEMU bottom-half/block scheduling latency under
     * CPU throttling; off by default, normal async completion.
     */
    bool sync_completion;
    /*
     * UFSHCI version register (VER, +0x08) override; 0 keeps the
     * generic QEMU spec version.  An SoC wrapper whose guest
     * driver predates that spec sets the version its silicon
     * reports (SM8250: 0x210, HCI 2.1 -- see sm8250.c).
     */
    uint32_t hci_version;
    /*
     * Qualcomm vendor HW_VERSION register (+0xe4, ufs-qcom.h
     * REG_UFS_HW_VERSION: major<<28 | minor<<16 | step); 0 = not
     * a Qualcomm controller.  Non-zero also enables the vendor
     * register block (+0xc0..+0xfc storage, HW_VERSION read-only)
     * and the inline-crypto capability surface (CAP.CS, CCAP,
     * CRYPTOCAP) the qcom driver requires before it will probe.
     */
    uint32_t qcom_hw_version;
    /*
     * RPMB well-known LU (JEDEC UFS, SECURITY PROTOCOL IN/OUT
     * 0xa2/0xb5, protocol 0xec, 512-byte HMAC-SHA256 frames).
     * Off by default: descriptor reports lu_enable=0 and frame
     * commands fail INVALID OPCODE, as upstream.  rpmb_seed
     * names a host file loaded into region 0 at realize
     * (hypothesis arms: DeviceInfo blob); rpmb_accept_any_mac
     * is a labelled deviation at the storage layer (path 3,
     * contrib/r8q/RPMB-PROVISIONING.md): request-frame MACs,
     * the no-key gate and the write-counter check are not
     * enforced, ABL/TZ untouched.  Result frames are MAC'd
     * only when a key is known to the model, so a guest
     * verifying result MACs with an unknown key can still
     * reject them.  Off by default; never enable silently:
     * realize logs the deviation and vmstate pins it.
     */
    bool rpmb_enable;
    bool rpmb_accept_any_mac;
    char *rpmb_seed;
} UfsParams;

#define UFS_RPMB_REGIONS 4
#define UFS_RPMB_REGION_SIZE (128 * 1024)
#define UFS_RPMB_FRAME_SIZE 512

typedef struct UfsRpmbRegion {
    uint8_t key[32];
    bool key_set;
    uint32_t write_counter;
    uint8_t *data; /* UFS_RPMB_REGION_SIZE, allocated at realize */
    uint8_t result[UFS_RPMB_FRAME_SIZE];
    bool result_valid;
} UfsRpmbRegion;

/*
 * MCQ Properties
 */
typedef struct UfsSq {
    struct UfsHc *u;
    uint8_t sqid;
    struct UfsCq *cq;
    uint64_t addr;
    uint16_t size; /* A number of entries (qdepth) */

    QEMUBH *bh; /* Bottom half to process requests in async */
    UfsRequest *req;
    QTAILQ_HEAD(, UfsRequest) req_list; /* Free request list */
} UfsSq;

typedef struct UfsCq {
    struct UfsHc *u;
    uint8_t cqid;
    uint64_t addr;
    uint16_t size; /* A number of entries (qdepth) */

    QEMUBH *bh;
    QTAILQ_HEAD(, UfsRequest) req_list;
} UfsCq;

/*
 * Extended features
 */
typedef struct UfsWb {
    uint64_t max_bytes;
    uint64_t min_bytes;
    uint64_t curr_bytes;
    uint64_t used_bytes;
    uint64_t resize_bytes;

    uint64_t fifo_max_bytes;
    uint64_t fifo_curr_bytes;

    uint64_t pinned_max_bytes;
    uint64_t non_pinned_min_bytes;
    uint64_t pinned_curr_bytes;
    uint64_t pinned_used_bytes;
    uint64_t pinned_total_written_bytes;
} UfsWb;

/*
 * Common UFS host controller core.  This is not a QOM object itself:
 * the PCI device ("ufs", ufs-pci.c) and the SysBus device
 * ("sysbus-ufs", ufs-sysbus.c) each embed one UfsHc and supply the
 * transport-specific pieces through the fields below before calling
 * ufs_hc_realize():
 *
 *  - @dma_as: address space for all DMA (PCI bus-master AS, or the
 *    system address space for SysBus);
 *  - @irq: interrupt line to drive with qemu_set_irq() (allocated
 *    with pci_allocate_irq() on PCI, sysbus_init_irq() on SysBus).
 */
typedef struct UfsHc {
    DeviceState *dev; /* Owning wrapper device, set by ufs_hc_realize() */
    AddressSpace *dma_as;
    UfsBus bus;
    MemoryRegion iomem;
    UfsReg reg;
    UfsMcqReg mcq_reg[UFS_MAX_MCQ_QNUM];
    UfsMcqOpReg mcq_op_reg[UFS_MAX_MCQ_QNUM];
    UfsParams params;
    uint32_t reg_size;
    UfsRequest *req_list;

    UfsLu *lus[UFS_MAX_LUS];
    UfsLu report_wlu;
    UfsLu dev_wlu;
    UfsLu boot_wlu;
    UfsLu rpmb_wlu;
    UfsRpmbRegion rpmb[UFS_RPMB_REGIONS];
    DeviceDescriptor device_desc;
    GeometryDescriptor geometry_desc;
    Attributes attributes;
    Flags flags;

    qemu_irq irq;
    QemuCond sync_cond; /* sync_completion waiters (vCPU threads) */
    QEMUBH *doorbell_bh;
    QEMUBH *complete_bh;

    /* MCQ properties */
    UfsSq *sq[UFS_MAX_MCQ_QNUM];
    UfsCq *cq[UFS_MAX_MCQ_QNUM];

    /* Extended features */
    UfsWb wb;

    uint8_t temperature;

    QEMUTimer idle_timer;

    /*
     * Strict validation (r8q-strict.h): ordering FSM, IS/HCS
     * poll-spin trackers, and the doorbell origin PC stashed for
     * async DMA violation records.  Observation only; never
     * affects guest-visible state (except explicit injection).
     */
    R8qStrictFsm strict_fsm;
    R8qStrictPoll strict_poll_is;
    R8qStrictPoll strict_poll_hcs;
    uint64_t strict_origin_pc;

    uint32_t hid_fragment_count; /* Remaining fragmented 4KB units */
    uint32_t hid_defrag_total; /* Requested units at defrag start */
    uint32_t hid_defrag_remaining; /* Requested units left to move */
} UfsHc;

static inline uint32_t ufs_mcq_sq_tail(UfsHc *u, uint32_t qid)
{
    return u->mcq_op_reg[qid].sq.tp;
}

static inline void ufs_mcq_update_sq_tail(UfsHc *u, uint32_t qid, uint32_t db)
{
    u->mcq_op_reg[qid].sq.tp = db;
}

static inline uint32_t ufs_mcq_sq_head(UfsHc *u, uint32_t qid)
{
    return u->mcq_op_reg[qid].sq.hp;
}

static inline void ufs_mcq_update_sq_head(UfsHc *u, uint32_t qid, uint32_t db)
{
    u->mcq_op_reg[qid].sq.hp = db;
}

static inline bool ufs_mcq_sq_empty(UfsHc *u, uint32_t qid)
{
    return ufs_mcq_sq_tail(u, qid) == ufs_mcq_sq_head(u, qid);
}

static inline uint32_t ufs_mcq_cq_tail(UfsHc *u, uint32_t qid)
{
    return u->mcq_op_reg[qid].cq.tp;
}

static inline void ufs_mcq_update_cq_tail(UfsHc *u, uint32_t qid, uint32_t db)
{
    u->mcq_op_reg[qid].cq.tp = db;
}

static inline uint32_t ufs_mcq_cq_head(UfsHc *u, uint32_t qid)
{
    return u->mcq_op_reg[qid].cq.hp;
}

static inline void ufs_mcq_update_cq_head(UfsHc *u, uint32_t qid, uint32_t db)
{
    u->mcq_op_reg[qid].cq.hp = db;
}

static inline bool ufs_mcq_cq_empty(UfsHc *u, uint32_t qid)
{
    return ufs_mcq_cq_tail(u, qid) == ufs_mcq_cq_head(u, qid);
}

static inline bool ufs_mcq_cq_full(UfsHc *u, uint32_t qid)
{
    uint32_t tail = ufs_mcq_cq_tail(u, qid);
    UfsCq *cq = u->cq[qid];
    uint16_t cq_size;

    if (!cq) {
        return false;
    }

    cq_size = cq->size;

    tail = (tail + sizeof(UfsCqEntry)) % (sizeof(UfsCqEntry) * cq_size);
    return tail == ufs_mcq_cq_head(u, qid);
}

static inline uint64_t ufs_unit_to_byte(UfsHc *u, uint32_t unit)
{
    return (uint64_t)unit * u->geometry_desc.allocation_unit_size *
           be32_to_cpu(u->geometry_desc.segment_size) * BDRV_SECTOR_SIZE;
}

static inline uint32_t ufs_byte_to_unit(UfsHc *u, uint64_t byte)
{
    return byte / BDRV_SECTOR_SIZE /
           be32_to_cpu(u->geometry_desc.segment_size) /
           u->geometry_desc.allocation_unit_size;
}

static inline bool ufs_is_write_req(UfsRequest *req)
{
    uint8_t cmd = req->req_upiu.sc.cdb[0];

    /* UFS 4.1 Specifiaction doesn't support WRITE_12 */
    return (cmd == WRITE_6) || (cmd == WRITE_10) || (cmd == WRITE_16);
}

/*
 * PCI variant (ufs-pci.c); user interface unchanged from the
 * original PCI-only device.
 */
#define TYPE_UFS "ufs"
/* SysBus variant (ufs-sysbus.c), for SoC integration. */
#define TYPE_SYSBUS_UFS "sysbus-ufs"

#define TYPE_UFS_LU "ufs-lu"
#define UFSLU(obj) OBJECT_CHECK(UfsLu, (obj), TYPE_UFS_LU)

typedef enum UfsQueryFlagPerm {
    UFS_QUERY_FLAG_NONE = 0x0,
    UFS_QUERY_FLAG_READ = 0x1,
    UFS_QUERY_FLAG_SET = 0x2,
    UFS_QUERY_FLAG_CLEAR = 0x4,
    UFS_QUERY_FLAG_TOGGLE = 0x8,
} UfsQueryFlagPerm;

typedef enum UfsQueryAttrPerm {
    UFS_QUERY_ATTR_NONE = 0x0,
    UFS_QUERY_ATTR_READ = 0x1,
    UFS_QUERY_ATTR_WRITE = 0x2,
} UfsQueryAttrPerm;

static inline bool is_wlun(uint8_t lun)
{
    return (lun == UFS_UPIU_REPORT_LUNS_WLUN ||
            lun == UFS_UPIU_UFS_DEVICE_WLUN || lun == UFS_UPIU_BOOT_WLUN ||
            lun == UFS_UPIU_RPMB_WLUN);
}

/*
 * Properties shared by both wrappers.  Each wrapper embeds the core
 * as a field named "hc", so property offsets are taken against the
 * wrapper type:  static const Property props[] = {
 *                     DEFINE_UFS_PROPERTIES(WrapperState) };
 */
#define DEFINE_UFS_PROPERTIES(_state)                                     \
    DEFINE_PROP_STRING("serial", _state, hc.params.serial),               \
    DEFINE_PROP_UINT8("nutrs", _state, hc.params.nutrs, 32),              \
    DEFINE_PROP_UINT8("nutmrs", _state, hc.params.nutmrs, 8),             \
    DEFINE_PROP_BOOL("mcq", _state, hc.params.mcq, false),                \
    DEFINE_PROP_UINT8("mcq-maxq", _state, hc.params.mcq_maxq, 2),         \
    DEFINE_PROP_UINT32("wb-max-size", _state, hc.params.wb_max_size,      \
                       0x400),                                            \
    DEFINE_PROP_UINT32("wb-min-size", _state, hc.params.wb_min_size,      \
                       0x100),                                            \
    DEFINE_PROP_BOOL("pre-enabled", _state, hc.params.pre_enabled, false), \
    DEFINE_PROP_BOOL("sync-completion", _state,                           \
                     hc.params.sync_completion, false),                   \
    DEFINE_PROP_UINT32("hci-version", _state,                             \
                       hc.params.hci_version, 0),                         \
    DEFINE_PROP_UINT32("qcom-hw-version", _state,                         \
                       hc.params.qcom_hw_version, 0),                     \
    DEFINE_PROP_BOOL("rpmb", _state, hc.params.rpmb_enable, false),       \
    DEFINE_PROP_BOOL("rpmb-accept-any-mac", _state,                       \
                     hc.params.rpmb_accept_any_mac, false),               \
    /* Deprecated alias of rpmb-accept-any-mac (stage 208 name). */       \
    DEFINE_PROP_BOOL("rpmb-accept-any-key", _state,                       \
                     hc.params.rpmb_accept_any_mac, false),               \
    DEFINE_PROP_STRING("rpmb-seed", _state, hc.params.rpmb_seed),

/*
 * Common realize/unrealize/class-init for the wrappers.  The wrapper
 * must set u->dma_as (and, on PCI, u->irq) before ufs_hc_realize();
 * on SysBus it calls sysbus_init_mmio()/sysbus_init_irq() on
 * u->iomem/u->irq afterwards.  @min_mmio_size floors the MMIO region
 * size (the register file itself is u->reg_size bytes; PCI passes 0
 * to keep its BAR size, SysBus passes the SoC window size).  The
 * UFS bus is named after @dev's id, so the id must be set before
 * realize for "-device ufs-lu,bus=<id>" to find it.
 */
bool ufs_hc_realize(UfsHc *u, DeviceState *dev, uint32_t min_mmio_size,
                    Error **errp);
void ufs_hc_reset(UfsHc *u);
void ufs_hc_unrealize(UfsHc *u);
void ufs_hc_class_init(ObjectClass *oc);
/*
 * VMState for the embedded core; each wrapper (PCI/SysBus)
 * references it as VMSTATE_STRUCT(hc, Wrapper, 0, vmstate_ufs_hc,
 * UfsHc) in its own description, since the hc offset differs.
 */
extern const VMStateDescription vmstate_ufs_hc;

void ufs_build_upiu_header(UfsRequest *req, uint8_t trans_type, uint8_t flags,
                           uint8_t response, uint8_t scsi_status,
                           uint16_t data_segment_length);
void ufs_build_query_response(UfsRequest *req);
void ufs_complete_req(UfsRequest *req, UfsReqResult req_result);
bool ufs_fit_data_buffer(UfsRequest *req, uint64_t len);
void ufs_wb_update_avail_buffer(UfsHc *u);
void ufs_init_wlu(UfsLu *wlu, uint8_t wlun);
#endif /* HW_UFS_UFS_H */
