/*
 * QEMU Universal Flash Storage (UFS) Controller, PCI variant
 *
 * Copyright (c) 2023 Samsung Electronics Co., Ltd. All rights reserved.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * The host controller core is in ufs.c; this file is only the PCI
 * transport wrapper.  User interface is unchanged from the original
 * PCI-only device:
 *
 *      -drive file=<file>,if=none,id=<drive_id>
 *      -device ufs,serial=<serial>,id=<bus_name>, \
 *              nutrs=<N[optional]>,nutmrs=<N[optional]>
 *      -device ufs-lu,drive=<drive_id>,bus=<bus_name>
 */

#include "qemu/osdep.h"
#include "qapi/error.h"
#include "hw/core/qdev-properties.h"
#include "hw/pci/pci_device.h"
#include "ufs.h"

typedef struct UfsPciState {
    PCIDevice parent_obj;
    UfsHc hc;
} UfsPciState;

DECLARE_INSTANCE_CHECKER(UfsPciState, UFS_PCI_STATE, TYPE_UFS)

static const Property ufs_pci_props[] = {
    DEFINE_UFS_PROPERTIES(UfsPciState)
};

static void ufs_pci_realize(PCIDevice *pci_dev, Error **errp)
{
    UfsPciState *s = UFS_PCI_STATE(pci_dev);
    UfsHc *u = &s->hc;
    uint8_t *pci_conf = pci_dev->config;

    pci_conf[PCI_INTERRUPT_PIN] = 1;
    pci_config_set_prog_interface(pci_conf, 0x1);

    u->dma_as = pci_get_address_space(pci_dev);
    u->irq = pci_allocate_irq(pci_dev);

    /* min_mmio_size 0: keep the historical BAR size (u->reg_size). */
    if (!ufs_hc_realize(u, DEVICE(pci_dev), 0, errp)) {
        qemu_free_irq(u->irq);
        u->irq = NULL;
        return;
    }

    pci_register_bar(pci_dev, 0, PCI_BASE_ADDRESS_SPACE_MEMORY, &u->iomem);
}

static void ufs_pci_exit(PCIDevice *pci_dev)
{
    UfsPciState *s = UFS_PCI_STATE(pci_dev);

    ufs_hc_unrealize(&s->hc);
    qemu_free_irq(s->hc.irq);
}

static const VMStateDescription vmstate_ufs_pci = {
    .name = "ufs",
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_PCI_DEVICE(parent_obj, UfsPciState),
        VMSTATE_STRUCT(hc, UfsPciState, 0, vmstate_ufs_hc, UfsHc),
        VMSTATE_END_OF_LIST()
    }
};

static void ufs_pci_class_init(ObjectClass *oc, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(oc);
    PCIDeviceClass *pc = PCI_DEVICE_CLASS(oc);

    pc->realize = ufs_pci_realize;
    pc->exit = ufs_pci_exit;
    pc->vendor_id = PCI_VENDOR_ID_REDHAT;
    pc->device_id = PCI_DEVICE_ID_REDHAT_UFS;
    pc->class_id = PCI_CLASS_STORAGE_UFS;

    device_class_set_props(dc, ufs_pci_props);
    dc->vmsd = &vmstate_ufs_pci;
    ufs_hc_class_init(oc);
}

static const TypeInfo ufs_pci_types[] = {
    {
        .name = TYPE_UFS,
        .parent = TYPE_PCI_DEVICE,
        .class_init = ufs_pci_class_init,
        .instance_size = sizeof(UfsPciState),
        .interfaces = (const InterfaceInfo[]){
            { INTERFACE_PCIE_DEVICE },
            { },
        },
    },
};

DEFINE_TYPES(ufs_pci_types)
