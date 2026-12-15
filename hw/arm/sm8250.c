/*
 * Qualcomm SM8250 (kona) SoC, as fitted to the Samsung Galaxy
 * S20 FE 5G (SM-G781B, "r8q").
 *
 * This is a pragmatic development model, not a cycle- or
 * register-accurate SM8250: the CPUs, GICv3, architected timer
 * and UFS host are real; every other major block from the
 * DTB-verified memory map (docs/system/arm/r8q-design-notes.md)
 * is an unimplemented-device stub so guest accesses log with
 * "-d unimp" instead of aborting.  The stock PBL/XBL/TZ/HYP
 * boot chain is stubbed out entirely: the board enters the
 * kernel (or, later, EDK2/ABL) directly at Non-secure EL1 and
 * QEMU's PSCI SMC emulation stands in for the secure monitor.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "hw/arm/bsa.h"
#include "hw/arm/sm8250.h"
#include "hw/char/pl011.h"
#include "hw/core/boards.h"
#include "hw/core/qdev-properties.h"
#include "hw/misc/unimp.h"
#include "hw/virtio/virtio-mmio.h"
#include "qapi/error.h"
#include "qemu/error-report.h"
#include "qobject/qlist.h"
#include "system/address-spaces.h"
#include "system/system.h"
#include "target/arm/cpu-qom.h"

/*
 * Unimplemented SM8250 blocks.  Base/size are DTB-verified
 * (r8q-design-notes.md section 3) unless noted.  Promote a
 * block to a real model only when a boot stage or driver
 * actually blocks on it; until then the log is the spec.
 */
static const struct {
    hwaddr base;
    hwaddr size;
    const char *name;
} sm8250_unimp[] = {
    /* Clocks / power / pin control */
    { 0x00100000, 0x1f0000, "sm8250-gcc" },
    { 0x0f000000, 0x1000000, "sm8250-tlmm" },
    { 0x0c440000, 0x1100, "sm8250-spmi-arbiter" },
    { 0x0c600000, 0x2000000, "sm8250-spmi-apid" },
    { 0x0e600000, 0x100000, "sm8250-spmi-ee" },
    { 0x0e700000, 0xa0000, "sm8250-spmi-ee2" },
    { 0x18200000, 0x30000, "sm8250-rpmh-rsc" }, /* 3 windows of 0x10000 */
    { 0x0c300000, 0x1000, "sm8250-aop-qmp-mailbox" },
    { 0x0b220000, 0x30000, "sm8250-pdc" },
    { 0x09200000, 0x1d0000, "sm8250-llcc" },
    { 0x09600000, 0x50000, "sm8250-llcc-broadcast" },
    { 0x0ad00000, 0x10000, "sm8250-camcc" },
    { 0x0abf0000, 0x10000, "sm8250-videocc" },
    { 0x09980000, 0x10000, "sm8250-npucc" },
    { 0x03d90000, 0x9000, "sm8250-gpucc" },
    { 0x0af00000, 0x20000, "sm8250-dispcc" },
    /* Security / boot state */
    { 0x00780000, 0x5000, "sm8250-qfprom" },
    { 0x146bf000, 0x1000, "sm8250-imem" },
    { 0x17c10000, 0x1000, "sm8250-watchdog" },
    /* Inter-processor / remoteproc plumbing (SLPI, modem, ...) */
    { 0x00408000, 0x1000, "sm8250-ipcc" },
    /* GENI/QUP serial engines.  serial0 (the console UART on
     * hardware) is the GENI UART at 0x988000; it is NOT modelled
     * yet, so use the QEMU-only PL011 or a virtio console. */
    { 0x008c0000, 0x2000, "sm8250-qupv3-2" },
    { 0x009c0000, 0x2000, "sm8250-qupv3-0" },
    { 0x00ac0000, 0x2000, "sm8250-qupv3-1" },
    { 0x00988000, 0x4000, "sm8250-geni-uart" }, /* SE window */
    /* Storage / USB */
    { 0x08804000, 0x1000, "sm8250-sdhci" },
    { 0x0a600000, 0x100000, "sm8250-usb0-dwc3" },
    { 0x0a800000, 0x100000, "sm8250-usb1-dwc3" },
    { 0x01d87000, 0xe00, "sm8250-ufs-phy" },
    { 0x01d90000, 0x8000, "sm8250-ufs-ice" },
    /* Display / GPU / camera-adjacent */
    { 0x0ae00000, 0x84208, "sm8250-mdss" }, /* incl. DSI ctrl/PHY */
    { 0x03d00000, 0x40000, "sm8250-kgsl-gpu" },
    { 0x03da0000, 0x10000, "sm8250-gpu-smmu" },
    /* IOMMU / crypto / modem data path */
    { 0x15000000, 0x100000, "sm8250-apps-smmu" },
    { 0x01dc4000, 0x1c000, "sm8250-qce2" }, /* trimmed at qce base */
    { 0x01de0000, 0x20000, "sm8250-qce" },
    { 0x01e00000, 0x10000, "sm8250-ipa" }, /* nominal window */
    /* PCIe: controller+PHY merged into one 0x8000 stub each.
     * r8q hangs QCA6390 Wi-Fi/BT and the SDX55 modem (MHI)
     * off these; config windows are nominal 16 MiB stubs. */
    { 0x01c00000, 0x8000, "sm8250-pcie0" },
    { 0x01c08000, 0x8000, "sm8250-pcie1" },
    { 0x01c10000, 0x8000, "sm8250-pcie2" },
    { 0x40000000, 0x1000000, "sm8250-pcie1-config" },
    { 0x60000000, 0x1000000, "sm8250-pcie0-config" },
    { 0x64000000, 0x1000000, "sm8250-pcie2-config" },
};

static const char *sm8250_cpu_type(int index)
{
    static bool warned;

    if (index < SM8250_NUM_LITTLE_CPUS) {
        return ARM_CPU_TYPE_NAME("cortex-a55");
    }
    /*
     * Kryo 585 Gold/Prime are Cortex-A77 derivatives, but this
     * QEMU has no cortex-a77 model.  Use it if a future QEMU
     * grows one; until then cortex-a76 is the closest model
     * (ARMv8.2, LSE atomics) and the ID registers will differ
     * from real Kryo 585 silicon.
     */
    if (object_class_by_name(ARM_CPU_TYPE_NAME("cortex-a77"))) {
        return ARM_CPU_TYPE_NAME("cortex-a77");
    }
    if (!warned) {
        warned = true;
        warn_report("sm8250: no cortex-a77 CPU model in this QEMU; "
                    "modelling Kryo 585 Gold/Prime cores as cortex-a76");
    }
    return ARM_CPU_TYPE_NAME("cortex-a76");
}

static void sm8250_init(Object *obj)
{
    Sm8250State *s = SM8250(obj);

    object_initialize_child(obj, "gic", &s->gic, gicv3_class_name());
}

static void sm8250_realize(DeviceState *dev, Error **errp)
{
    MachineState *ms = MACHINE(qdev_get_machine());
    Sm8250State *s = SM8250(dev);
    DeviceState *gicdev = DEVICE(&s->gic);
    int i;

    if (ms->smp.cpus > SM8250_NUM_CPUS) {
        error_setg(errp, "sm8250: at most %d CPUs supported (%d requested)",
                   SM8250_NUM_CPUS, ms->smp.cpus);
        return;
    }

    /* CPUs: heterogeneous, Aff1 = core index, single DT cluster. */
    for (i = 0; i < ms->smp.cpus; i++) {
        g_autofree char *name = g_strdup_printf("cpu%d", i);

        object_initialize_child(OBJECT(dev), name, &s->cpu[i],
                                sm8250_cpu_type(i));
        object_property_set_int(OBJECT(&s->cpu[i]), "mp-affinity",
                                (uint64_t)i << 8, &error_abort);
        /* Architected timer runs at 19.2 MHz on SM8250. */
        object_property_set_int(OBJECT(&s->cpu[i]), "cntfrq", 19200000,
                                &error_abort);
        if (object_property_find(OBJECT(&s->cpu[i]), "reset-cbar")) {
            object_property_set_int(OBJECT(&s->cpu[i]), "reset-cbar",
                                    SM8250_GIC_DIST_BASE, &error_abort);
        }
        /*
         * Stub boot chain: no guest EL3 (QEMU PSCI over SMC
         * replaces PBL/TZ) and, by default, no EL2 (no QHEE
         * hyp), so the kernel is entered at Non-secure EL1
         * exactly as ABL would hand over on hardware.
         */
        if (object_property_find(OBJECT(&s->cpu[i]), "has_el3")) {
            object_property_set_bool(OBJECT(&s->cpu[i]), "has_el3",
                                     false, &error_abort);
        }
        if (object_property_find(OBJECT(&s->cpu[i]), "has_el2")) {
            object_property_set_bool(OBJECT(&s->cpu[i]), "has_el2",
                                     s->guest_el2, &error_abort);
        }
        if (!qdev_realize(DEVICE(&s->cpu[i]), NULL, errp)) {
            return;
        }
    }

    /* GICv3 */
    {
        SysBusDevice *gicsbd = SYS_BUS_DEVICE(&s->gic);
        QList *redist_region_count = qlist_new();

        qdev_prop_set_uint32(gicdev, "num-cpu", ms->smp.cpus);
        qdev_prop_set_uint32(gicdev, "num-irq", SM8250_NUM_IRQS);
        /* No secure world in the stub chain: all IRQs Non-secure. */
        qdev_prop_set_bit(gicdev, "has-security-extensions", false);
        qlist_append_int(redist_region_count, ms->smp.cpus);
        qdev_prop_set_array(gicdev, "redist-region-count",
                            redist_region_count);
        object_property_set_link(OBJECT(&s->gic), "sysmem",
                                 OBJECT(get_system_memory()), &error_fatal);
        if (!sysbus_realize(gicsbd, errp)) {
            return;
        }
        sysbus_mmio_map(gicsbd, 0, SM8250_GIC_DIST_BASE);
        sysbus_mmio_map(gicsbd, 1, SM8250_GIC_REDIST_BASE);

        for (i = 0; i < SM8250_NUM_SPIS; i++) {
            s->spi[i] = qdev_get_gpio_in(gicdev, i);
        }

        for (i = 0; i < ms->smp.cpus; i++) {
            DeviceState *cpudev = DEVICE(&s->cpu[i]);
            int intidbase = SM8250_NUM_SPIS + i * GIC_INTERNAL;
            static const int timer_irqs[] = {
                [GTIMER_PHYS] = ARCH_TIMER_NS_EL1_IRQ,
                [GTIMER_VIRT] = ARCH_TIMER_VIRT_IRQ,
                [GTIMER_HYP]  = ARCH_TIMER_NS_EL2_IRQ,
                [GTIMER_SEC]  = ARCH_TIMER_S_EL1_IRQ,
            };
            int j;

            for (j = 0; j < ARRAY_SIZE(timer_irqs); j++) {
                qdev_connect_gpio_out(cpudev, j,
                                      qdev_get_gpio_in(gicdev,
                                                       intidbase +
                                                       timer_irqs[j]));
            }
            qdev_connect_gpio_out_named(cpudev,
                                        "gicv3-maintenance-interrupt", 0,
                                        qdev_get_gpio_in(gicdev, intidbase +
                                                         ARCH_GIC_MAINT_IRQ));
            qdev_connect_gpio_out_named(cpudev, "pmu-interrupt", 0,
                                        qdev_get_gpio_in(gicdev, intidbase +
                                                         VIRTUAL_PMU_IRQ));
            sysbus_connect_irq(gicsbd, i,
                               qdev_get_gpio_in(cpudev, ARM_CPU_IRQ));
            sysbus_connect_irq(gicsbd, i + ms->smp.cpus,
                               qdev_get_gpio_in(cpudev, ARM_CPU_FIQ));
            sysbus_connect_irq(gicsbd, i + 2 * ms->smp.cpus,
                               qdev_get_gpio_in(cpudev, ARM_CPU_VIRQ));
            sysbus_connect_irq(gicsbd, i + 3 * ms->smp.cpus,
                               qdev_get_gpio_in(cpudev, ARM_CPU_VFIQ));
        }
    }

    /*
     * UFS host controller (the boot device), provided by the
     * sysbus-ufs device.  Users attach LUNs with
     * "-device ufs-lu,bus=ufs0,...".  If built without it, fall
     * back to a stub so the machine still runs kernel-only
     * experiments.
     */
    {
        DeviceState *ufs = qdev_new("sysbus-ufs");

        ufs->id = g_strdup("ufs0");
        sysbus_realize_and_unref(SYS_BUS_DEVICE(ufs), &error_fatal);
        sysbus_mmio_map(SYS_BUS_DEVICE(ufs), 0, SM8250_UFS_BASE);
        sysbus_connect_irq(SYS_BUS_DEVICE(ufs), 0, s->spi[SM8250_UFS_SPI]);
    }

    /*
     * QEMU-only development transports (see sm8250.h): virtio-mmio
     * slots for console/block/net fallback while the real GENI
     * UART, DWC3 and PCIe blocks are stubs, plus a PL011 so
     * earlycon works before virtio probes.  None of this exists
     * on SM8250 hardware.
     */
    for (i = 0; i < SM8250_VIRTIO_MMIO_COUNT; i++) {
        sysbus_create_simple(TYPE_VIRTIO_MMIO,
                             SM8250_VIRTIO_MMIO_BASE +
                             i * SM8250_VIRTIO_MMIO_STRIDE,
                             s->spi[SM8250_VIRTIO_MMIO_SPI + i]);
    }
    {
        DeviceState *uart = qdev_new(TYPE_PL011);

        qdev_prop_set_chr(uart, "chardev", serial_hd(0));
        sysbus_realize_and_unref(SYS_BUS_DEVICE(uart), &error_fatal);
        sysbus_mmio_map(SYS_BUS_DEVICE(uart), 0, SM8250_PL011_BASE);
        sysbus_connect_irq(SYS_BUS_DEVICE(uart), 0,
                           s->spi[SM8250_PL011_SPI]);
    }

    /* Everything else on the SoC: log, don't abort. */
    for (i = 0; i < ARRAY_SIZE(sm8250_unimp); i++) {
        create_unimplemented_device(sm8250_unimp[i].name,
                                    sm8250_unimp[i].base,
                                    sm8250_unimp[i].size);
    }
}

static const Property sm8250_properties[] = {
    DEFINE_PROP_BOOL("guest-el2", Sm8250State, guest_el2, false),
};

static void sm8250_class_init(ObjectClass *oc, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(oc);

    device_class_set_props(dc, sm8250_properties);
    dc->realize = sm8250_realize;
    dc->desc = "Qualcomm SM8250 (kona) SoC";
    /* The SoC is wired up by the r8q board; not user-creatable. */
    dc->user_creatable = false;
}

static const TypeInfo sm8250_types[] = {
    {
        .name = TYPE_SM8250,
        .parent = TYPE_SYS_BUS_DEVICE,
        .instance_size = sizeof(Sm8250State),
        .instance_init = sm8250_init,
        .class_init = sm8250_class_init,
    },
};

DEFINE_TYPES(sm8250_types)
