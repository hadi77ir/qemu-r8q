/*
 * QEMU Universal Flash Storage (UFS) Controller, SysBus variant
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * The host controller core is in ufs.c; this file is only the SysBus
 * transport wrapper, for SoC integration (e.g. SM8250/kona in the
 * r8q machine, where the host controller sits at 0x1d84000 with a
 * 0x3000 window and GIC SPI 0x109).  Machine code instantiates it
 * like any other SysBus device, setting the id before realize so
 * the UFS bus is named after it:
 *
 *      DeviceState *dev = qdev_new("sysbus-ufs");
 *      SysBusDevice *sbd = SYS_BUS_DEVICE(dev);
 *      qdev_set_id(dev, g_strdup("ufs0"), &error_abort);
 *      sysbus_realize_and_unref(sbd, &error_abort);
 *      sysbus_mmio_map(sbd, 0, 0x1d84000);
 *      sysbus_connect_irq(sbd, 0, gic_spi_0x109);
 *
 * and users then attach logical units exactly as with the PCI
 * device:
 *
 *      -drive file=<file>,if=none,id=<drive_id>
 *      -device ufs-lu,drive=<drive_id>,bus=ufs0
 *
 * DMA goes through the system address space (no IOMMU modelling:
 * on kona the UFS controller's SMMU stream is bypassed for the
 * boot path, and the apps SMMU is not modelled yet).
 */

#include "qemu/osdep.h"
#include "qapi/error.h"
#include "hw/core/irq.h"
#include "hw/core/qdev-properties.h"
#include "hw/core/sysbus.h"
#include "system/dma.h"
#include "ufs.h"

/*
 * MMIO window size.  The register file itself is smaller (0x2000);
 * floor the region at the kona window so the whole 0x3000 the DT
 * describes is decoded by this device (the UFS PHY window starts
 * right after it at +0x3000).  Offsets past the register file read
 * as 0 and ignore writes; see ufs_hc_realize().
 */
#define SYSBUS_UFS_MMIO_SIZE 0x3000

typedef struct UfsSysbusState {
    SysBusDevice parent_obj;
    UfsHc hc;
} UfsSysbusState;

DECLARE_INSTANCE_CHECKER(UfsSysbusState, SYSBUS_UFS, TYPE_SYSBUS_UFS)

static const Property ufs_sysbus_props[] = {
    DEFINE_UFS_PROPERTIES(UfsSysbusState)
};

static void ufs_sysbus_realize(DeviceState *dev, Error **errp)
{
    UfsSysbusState *s = SYSBUS_UFS(dev);
    SysBusDevice *sbd = SYS_BUS_DEVICE(dev);
    UfsHc *u = &s->hc;

    u->dma_as = &address_space_memory;

    if (!ufs_hc_realize(u, dev, SYSBUS_UFS_MMIO_SIZE, errp)) {
        return;
    }

    sysbus_init_mmio(sbd, &u->iomem);
    sysbus_init_irq(sbd, &u->irq);
}

static void ufs_sysbus_unrealize(DeviceState *dev)
{
    UfsSysbusState *s = SYSBUS_UFS(dev);

    /* u->irq is a qdev GPIO output owned by the device; not freed here. */
    ufs_hc_unrealize(&s->hc);
}

static void ufs_sysbus_reset(DeviceState *dev)
{
    ufs_hc_reset(&SYSBUS_UFS(dev)->hc);
}

static const VMStateDescription vmstate_sysbus_ufs = {
    .name = "sysbus-ufs",
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_STRUCT(hc, UfsSysbusState, 0, vmstate_ufs_hc, UfsHc),
        VMSTATE_END_OF_LIST()
    }
};

static void ufs_sysbus_class_init(ObjectClass *oc, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(oc);

    dc->realize = ufs_sysbus_realize;
    device_class_set_legacy_reset(dc, ufs_sysbus_reset);
    dc->unrealize = ufs_sysbus_unrealize;
    device_class_set_props(dc, ufs_sysbus_props);
    dc->vmsd = &vmstate_sysbus_ufs;
    ufs_hc_class_init(oc);
}

static const TypeInfo ufs_sysbus_types[] = {
    {
        .name = TYPE_SYSBUS_UFS,
        .parent = TYPE_SYS_BUS_DEVICE,
        .class_init = ufs_sysbus_class_init,
        .instance_size = sizeof(UfsSysbusState),
    },
};

DEFINE_TYPES(ufs_sysbus_types)
