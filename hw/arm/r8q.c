/*
 * Samsung Galaxy S20 FE 5G (SM-G781B, "r8q") board.
 *
 * End-to-end r8q emulation target for Droidius/mainline kernel
 * development: SM8250 SoC (see sm8250.c), 8 GiB DRAM by default,
 * UFS boot device, and a pragmatic stub boot chain -- PBL, XBL,
 * TZ and HYP are not executed; the machine enters a -kernel
 * image (later: EDK2/ABL) directly at Non-secure EL1 with the
 * DTB pointer in x0, and QEMU's PSCI SMC emulation provides
 * CPU_ON/OFF for the secondary cores.  See
 * docs/system/arm/r8q.rst for usage and for exactly where the
 * modelled chain stops.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "hw/arm/boot.h"
#include "hw/arm/machines-qom.h"
#include "hw/arm/sm8250.h"
#include "hw/core/boards.h"
#include "hw/core/qdev-properties.h"
#include "qapi/error.h"
#include "qemu/error-report.h"
#include "system/address-spaces.h"
#include "system/qtest.h"
#include "target/arm/cpu-qom.h"

/*
 * Board peripherals (touch, display panel, audio codecs,
 * cameras, charger, fingerprint, NFC, sensors, ...) live in
 * r8q-peripherals.c; see r8q-peripherals.h for the contract
 * (spi[n] is the GIC input line for SPI n, matching
 * Sm8250State.spi).
 */
#if __has_include("hw/arm/r8q-peripherals.h")
#include "hw/arm/r8q-peripherals.h"
#define R8Q_HAVE_PERIPHERALS 1
#else
#define R8Q_HAVE_PERIPHERALS 0
#endif

#define TYPE_R8Q_MACHINE MACHINE_TYPE_NAME("r8q")
OBJECT_DECLARE_SIMPLE_TYPE(R8qMachineState, R8Q_MACHINE)

struct R8qMachineState {
    MachineState parent_obj;

    Sm8250State soc;
    bool guest_el2;
    struct arm_boot_info boot_info;
};

static bool r8q_get_guest_el2(Object *obj, Error **errp)
{
    return R8Q_MACHINE(obj)->guest_el2;
}

static void r8q_set_guest_el2(Object *obj, bool value, Error **errp)
{
    R8Q_MACHINE(obj)->guest_el2 = value;
}

static void r8q_init(MachineState *machine)
{
    R8qMachineState *s = R8Q_MACHINE(machine);

    if (machine->ram_size > SM8250_DRAM_SIZE_MAX) {
        error_report("r8q: RAM size " RAM_ADDR_FMT
                     " above the 8 GiB SM-G781B SKU maximum",
                     machine->ram_size);
        exit(1);
    }
    if (machine->ram_size < 128 * MiB) {
        error_report("r8q: RAM size " RAM_ADDR_FMT
                     " too small (minimum 128 MiB)",
                     machine->ram_size);
        exit(1);
    }
    if (machine->cpu_type &&
        strcmp(machine->cpu_type, ARM_CPU_TYPE_NAME("cortex-a55")) != 0) {
        warn_report("r8q: -cpu is ignored; the SM8250 topology is fixed "
                    "(4x cortex-a55 + 4x cortex-a77/cortex-a76)");
    }

    object_initialize_child(OBJECT(machine), "soc", &s->soc, TYPE_SM8250);
    object_property_set_bool(OBJECT(&s->soc), "guest-el2", s->guest_el2,
                             &error_fatal);
    sysbus_realize_and_unref(SYS_BUS_DEVICE(&s->soc), &error_fatal);

    memory_region_add_subregion(get_system_memory(), SM8250_DRAM_BASE,
                                machine->ram);

#if R8Q_HAVE_PERIPHERALS
    r8q_peripherals_init(get_system_memory(), s->soc.spi);
#endif

    /*
     * Direct kernel boot, mimicking the ABL -> kernel handover:
     * Image at DRAM + 0x80000 (arm_load_kernel's standard AArch64
     * placement), DTB loaded by arm_load_kernel and passed in x0,
     * initrd via DTB /chosen, entry at Non-secure EL1 (EL2 only
     * if guest-el2 is set), secondaries powered off and released
     * by the kernel through PSCI CPU_ON over SMC.
     */
    s->boot_info = (struct arm_boot_info) {
        .loader_start = SM8250_DRAM_BASE,
        .board_id = -1,
        .ram_size = machine->ram_size,
        .psci_conduit = QEMU_PSCI_CONDUIT_SMC,
        .secure_boot = false,
    };

    if (!qtest_enabled()) {
        arm_load_kernel(&s->soc.cpu[0], machine, &s->boot_info);
    }
}

static const char *r8q_get_default_cpu_type(const MachineState *ms)
{
    /* Only used for -cpu defaulting/help; per-core types are
     * fixed in sm8250.c. */
    return ARM_CPU_TYPE_NAME("cortex-a55");
}

static void r8q_machine_class_init(ObjectClass *oc, const void *data)
{
    MachineClass *mc = MACHINE_CLASS(oc);

    mc->desc = "Samsung Galaxy S20 FE 5G (SM-G781B, r8q, SM8250)";
    mc->init = r8q_init;
    mc->default_cpus = SM8250_NUM_CPUS;
    mc->max_cpus = SM8250_NUM_CPUS;
    mc->default_ram_id = "r8q.ram";
    mc->default_ram_size = SM8250_DRAM_SIZE_MAX;
    mc->get_default_cpu_type = r8q_get_default_cpu_type;

    object_class_property_add_bool(oc, "guest-el2",
                                   r8q_get_guest_el2, r8q_set_guest_el2);
    object_class_property_set_description(oc, "guest-el2",
        "Expose EL2 to the guest and boot at EL2 instead of "
        "Non-secure EL1 (default: off, stub PBL/TZ/HYP chain)");
}

static const TypeInfo r8q_machine_types[] = {
    {
        .name = TYPE_R8Q_MACHINE,
        .parent = TYPE_MACHINE,
        .class_init = r8q_machine_class_init,
        .instance_size = sizeof(R8qMachineState),
        .interfaces = aarch64_machine_interfaces,
    },
};

DEFINE_TYPES(r8q_machine_types)
