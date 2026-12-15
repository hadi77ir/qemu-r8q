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
#include "hw/core/loader.h"
#include "hw/core/qdev-properties.h"
#include "qapi/error.h"
#include "qemu/error-report.h"
#include "system/address-spaces.h"
#include "elf.h"
#include "exec/cpu-common.h"
#include "system/physmem.h"
#include "system/qtest.h"
#include "system/reset.h"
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
    bool stock_boot;
    uint64_t stock_entry;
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

static bool r8q_get_stock_boot(Object *obj, Error **errp)
{
    return R8Q_MACHINE(obj)->stock_boot;
}

static void r8q_set_stock_boot(Object *obj, bool value, Error **errp)
{
    R8Q_MACHINE(obj)->stock_boot = value;
}


/*
 * PBL stub (stock-boot mode).  The Qualcomm PBL mask ROM is the
 * one piece of the chain not in the stock package; this stub does
 * the parts of its job the stock code can observe:
 *
 *  - load every PT_LOAD segment of xbl.elf at its physical
 *    address (SBL1 in SRAM, the nested XBL_SEC/TZ.XF ELF, EDK2
 *    FV in DRAM, ...), into RAM so data segments are writable;
 *  - fabricate the PBL shared-data block SBL1 expects in x0
 *    (non-NULL, 0x180 bytes copied by SBL1 main; +0xd0 points at
 *    a 0xf0-byte sub-block, +0xe8 at a scratch area -- field
 *    semantics are being reverse-engineered from the stock code
 *    as bring-up proceeds, see contrib/r8q/BOOTCHAIN-STATUS.md);
 *  - enter at XBL_SEC (nested ELF entry, stock-entry property;
 *    HYJ1: 0x1469b000) in Secure EL3 with x0 = shared data.
 *    XBL_SEC then drops to SBL1 at EL1 itself, and everything
 *    downstream (TZ/HYP/ABL/kernel) is stock code loading from
 *    the emulated UFS LUNs.  No authentication is modelled: the
 *    stub trusts the image it is given, like a dev-fused PBL.
 */
#define R8Q_PBL_SHARED_BASE 0x14600000ULL
#define R8Q_PBL_SHARED_SIZE 0x1000

static void r8q_pbl_reset(void *opaque)
{
    R8qMachineState *s = opaque;
    int i;

    for (i = 0; i < SM8250_NUM_CPUS; i++) {
        CPUState *cs = CPU(&s->soc.cpu[i]);

        if (!cs->created) {
            continue;
        }
        cpu_reset(cs);
    }
    {
        CPUState *cs = CPU(&s->soc.cpu[0]);

        if (cs->created) {
            cpu_set_pc(cs, s->stock_entry);
            s->soc.cpu[0].env.xregs[0] = R8Q_PBL_SHARED_BASE;
            /*
             * PBL leaves EL3 translation tables in SRAM and
             * TTBR0_EL3 pointing at them; XBL_SEC's first init
             * stage maps its regions into that table (observed:
             * mrs TTBR0_EL3 used as the table base, faulting at
             * 0 when unset).  The stub provides a zeroed table
             * area; XBL_SEC programs TCR/MAIR/SCTLR itself.
             */
            s->soc.cpu[0].env.cp15.ttbr0_el[3] = 0x14610000ULL;
            /*
             * XBL_SEC's SMC vector stores SCR_EL3 to the
             * deliberately unaligned global 0x146abc2c; PBL
             * leaves SCTLR_EL3.A clear (QEMU reset sets it,
             * giving an EL3 alignment fault on first SMC).
             */
            s->soc.cpu[0].env.cp15.sctlr_el[3] &= ~(1ULL << 1);
            /* PBL leaves EL3 MMU/caches on (M|C|I). */
            s->soc.cpu[0].env.cp15.sctlr_el[3] |= 0x1005ULL;
            /*
             * PBL also leaves MAIR/TCR_EL3 programmed: XBL_SEC
             * maps its data with AttrIndx 6 and then does
             * unaligned accesses there, which fault as device
             * memory with QEMU's reset MAIR (all zero).
             */
            s->soc.cpu[0].env.cp15.mair_el[3] = 0xffff444444440400ULL;
            s->soc.cpu[0].env.cp15.tcr_el[3] = 0x1351cULL;
        }
    }
}


/*
 * xbl.elf embeds the XBL_SEC (TZ.XF) ELF as a nested image.
 * Loading only the outer ELF places its code correctly by
 * coincidence of layout but its data segment 0xa000 bytes high,
 * leaving XBL_SEC globals zero.  PBL loads each segment at its
 * virtual address; do the same for the nested image whose
 * entry matches stock-entry.
 */
static void r8q_pbl_load_nested(const char *filename, uint64_t entry)
{
    g_autofree char *contents = NULL;
    gsize len = 0;
    gsize off;

    if (!g_file_get_contents(filename, &contents, &len, NULL)) {
        return;
    }
    for (off = 1; off + 64 <= len; off++) {
        const uint8_t *e = (const uint8_t *)contents + off;
        uint64_t e_entry, phoff;
        uint16_t phentsize, phnum;
        int i;

        if (memcmp(e, "\x7f" "ELF", 4) != 0 || e[4] != 2 || e[5] != 1) {
            continue;
        }
        memcpy(&e_entry, e + 24, sizeof(e_entry));
        if (e_entry != entry) {
            continue;
        }
        memcpy(&phoff, e + 32, sizeof(phoff));
        memcpy(&phentsize, e + 54, sizeof(phentsize));
        memcpy(&phnum, e + 56, sizeof(phnum));
        for (i = 0; i < phnum; i++) {
            const uint8_t *ph = e + phoff + i * phentsize;
            uint32_t type;
            uint64_t p_off, vaddr, filesz, memsz;

            if (ph + 56 > (const uint8_t *)contents + len) {
                break;
            }
            memcpy(&type, ph, sizeof(type));
            memcpy(&p_off, ph + 8, sizeof(p_off));
            memcpy(&vaddr, ph + 16, sizeof(vaddr));
            memcpy(&filesz, ph + 32, sizeof(filesz));
            memcpy(&memsz, ph + 40, sizeof(memsz));
            if (type != 1 || !vaddr || off + p_off + filesz > len) {
                continue;
            }
            physical_memory_write(vaddr, e + p_off, filesz);
            if (memsz > filesz) {
                g_autofree uint8_t *zero = g_new0(uint8_t, memsz - filesz);

                physical_memory_write(vaddr + filesz, zero,
                                      memsz - filesz);
            }
        }
        info_report("r8q PBL stub: nested XBL_SEC ELF at file "
                    "offset %#zx loaded at entry %#" PRIx64, off, entry);
        return;
    }
}

static void r8q_pbl_load(MachineState *machine)
{
    R8qMachineState *s = R8Q_MACHINE(machine);
    uint64_t entry = 0, low = 0, high = 0;
    ssize_t size;
    uint8_t shared[R8Q_PBL_SHARED_SIZE] = { 0 };
    uint64_t sub = R8Q_PBL_SHARED_BASE + 0x400;
    uint64_t scratch = R8Q_PBL_SHARED_BASE + 0x800;

    if (!machine->kernel_filename) {
        error_report("r8q: stock-boot=on needs -kernel <xbl.elf> "
                     "(stock XBL from the UFS boot LUN)");
        exit(1);
    }
    size = load_elf_ram_sym(machine->kernel_filename, NULL, NULL, NULL,
                            &entry, &low, &high, NULL, ELFDATA2LSB,
                            EM_AARCH64, 0, 0, NULL, false, NULL);
    if (size < 0) {
        error_report("r8q: could not load XBL ELF '%s': %s",
                     machine->kernel_filename, load_elf_strerror(size));
        exit(1);
    }
    if (!s->stock_entry) {
        s->stock_entry = entry;
    }
    r8q_pbl_load_nested(machine->kernel_filename, s->stock_entry);
    /* PBL shared data: see comment above for the known fields. */
    {
        /* [shared+0x98] -> PBL info struct of sub-pointers. */
        uint64_t info = R8Q_PBL_SHARED_BASE + 0x9000;
        uint8_t info_buf[0x100] = { 0 };
        static const int info_offs[] = { 0x88, 0x90, 0xb0, 0xc8, 0xd0,
                                         0xe0, 0xe8, 0xf0, 0xf8 };
        int i;

        for (i = 0; i < ARRAY_SIZE(info_offs); i++) {
            uint64_t buf = R8Q_PBL_SHARED_BASE + 0x1000 + i * 0x1000;

            memcpy(info_buf + info_offs[i], &buf, sizeof(buf));
        }
        physical_memory_write(info, info_buf, sizeof(info_buf));
        /*
         * shared+0x88 struct +0x18 is the SBL1 entry XBL_SEC
         * erets to at EL1 (dispatcher return via global
         * 0x146abf50); HYJ1 xbl.elf entry is SBL1.  shared+0x90
         * points at a 0xf0-byte PBL struct (zeroed for now).
         */
        {
            uint64_t sbl1 = entry;
            uint64_t buf88 = R8Q_PBL_SHARED_BASE + 0x1000;
            uint64_t buf90 = R8Q_PBL_SHARED_BASE + 0x2000;

            physical_memory_write(buf88 + 0x18, &sbl1, sizeof(sbl1));
            memcpy(shared + 0x88, &buf88, sizeof(buf88));
            memcpy(shared + 0x90, &buf90, sizeof(buf90));
        }
        memcpy(shared + 0x98, &info, sizeof(info));
    }
    /*
     * PBL callback table (info+0xd0, copied by XBL_SEC to
     * 0x146abdb8): entries +0xf8/+0x100/+0x110 are called by
     * the SMC 0x82000119 handler and must return 0x02ecb770.
     * Point them at a tiny stub routine in SRAM; the real
     * PBL services behind them are not modelled yet.
     */
    {
        static const uint32_t stub[] = {
            0x5296ee00U, /* mov w0, #0xb770 */
            0x72a05d80U, /* movk w0, #0x2ec, lsl #16 */
            0xd65f03c0U, /* ret */
        };
        uint64_t stub_addr = 0x14660000ULL;
        uint64_t table = R8Q_PBL_SHARED_BASE + 0x5000;
        static const int offs[] = { 0xf8, 0x100, 0x110 };
        int i;

        physical_memory_write(stub_addr, stub, sizeof(stub));
        for (i = 0; i < ARRAY_SIZE(offs); i++) {
            physical_memory_write(table + offs[i], &stub_addr,
                                  sizeof(stub_addr));
        }
    }
    /*
     * Boot media type at info+0xe0 struct +4 (SBL1
     * boot_pbl_v2 getter): 8 = UFS, registers the UFS flash
     * device; 0 leaves boot_flash_dev_if unregistered and
     * SBL1 stops flashless.
     */
    {
        uint32_t media = 8;

        physical_memory_write(R8Q_PBL_SHARED_BASE + 0x6000 + 4,
                              &media, sizeof(media));
    }
    memcpy(shared + 0xd0, &sub, sizeof(sub));
    memcpy(shared + 0xe8, &scratch, sizeof(scratch));
    physical_memory_write(R8Q_PBL_SHARED_BASE, shared, sizeof(shared));
    /*
     * PBL also leaves XBL_SEC an EL3 page-table pool in SRAM:
     * globals at 0x146abf64/68 are free L2/L3 table counts and
     * 0x146abf70/78 the pool pointers (reverse-engineered from
     * the allocator; XBL_SEC faults with -15 if the counts are
     * zero).  Provide 16 zeroed pages of each below XBL_SEC.
     */
    {
        uint32_t count = 16;
        uint64_t pool1 = 0x14640000ULL, pool2 = 0x14650000ULL;

        physical_memory_write(0x146abf64ULL, &count, sizeof(count));
        physical_memory_write(0x146abf68ULL, &count, sizeof(count));
        physical_memory_write(0x146abf70ULL, &pool1, sizeof(pool1));
        physical_memory_write(0x146abf78ULL, &pool2, sizeof(pool2));
        /*
         * XBL_SEC SMMU/xPU mode global at 0x146ac118: value 2
         * selects the already-configured path; with 0 its static
         * stream table fails its own duplicate-group check, so
         * PBL must leave it set.  (Reverse-engineered; exact
         * PBL field provenance unknown.)
         */
        count = 2;
        physical_memory_write(0x146ac118ULL, &count, sizeof(count));
    }
    /*
     * PBL leaves EL3 MMU on with identity tables in SRAM
     * (TTBR0_EL3=0x14610000, TCR T0SZ=28/4K granule): L1
     * 1 GiB blocks, device below DRAM, normal WB above.
     * XBL_SEC then refines its own regions into this table.
     * Without this, EL3 runs with MMU off = device memory
     * everywhere and its unaligned SMC-vector store faults.
     */
    {
        uint64_t table[512] = { 0 };
        int i, j;

        for (i = 0; i < 16; i++) {
            uint64_t l2[512];

            table[i] = (0x14611000ULL + i * 0x1000) | 0x3ULL;
            for (j = 0; j < 512; j++) {
                uint64_t base = ((uint64_t)i << 30) +
                                ((uint64_t)j << 21);

                l2[j] = base | (base < 0x80000000ULL ? 0x445ULL
                                                     : 0x759ULL);
            }
            physical_memory_write(0x14611000ULL + i * 0x1000, l2,
                                  sizeof(l2));
        }
        physical_memory_write(0x14610000ULL, table, sizeof(table));
        /*
         * Pre-split the first 2 MiB (SRAM) into an identity L3
         * table so the page-table pool itself stays mapped when
         * XBL_SEC refines its regions within that block.
         */
        {
            uint64_t l3[512];
            uint64_t l2_entry = 0x14622000ULL | 0x3ULL;
            int j;

            for (j = 0; j < 512; j++) {
                l3[j] = 0x14600000ULL + ((uint64_t)j << 12) | 0x75bULL;
            }
            physical_memory_write(0x14622000ULL, l3, sizeof(l3));
            /* L2[0] is at 0x14611000, entry for 0x14600000 is
             * index 0x14600000 >> 21 = 0xa3. */
            physical_memory_write(0x14611000ULL + 0xa3 * 8,
                                  &l2_entry, sizeof(l2_entry));
        }
    }
    qemu_register_reset(r8q_pbl_reset, s);
    info_report("r8q PBL stub: XBL segments %#" PRIx64 "..%#" PRIx64
                ", entering XBL_SEC at %#" PRIx64 " (EL3, x0=%#" PRIx64 ")",
                low, high, s->stock_entry,
                (uint64_t)R8Q_PBL_SHARED_BASE);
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
    object_property_set_bool(OBJECT(&s->soc), "secure", s->stock_boot,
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
    if (s->stock_boot) {
        if (!qtest_enabled()) {
            r8q_pbl_load(machine);
        }
    } else {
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
    object_class_property_add_bool(oc, "stock-boot",
                                   r8q_get_stock_boot,
                                   r8q_set_stock_boot);
    object_class_property_set_description(oc, "stock-boot",
        "Run the full stock boot chain: -kernel is stock xbl.elf, "
        "entered at Secure EL3 (PBL stub); TZ/HYP/ABL/kernel then "
        "run from the emulated UFS LUNs (default: off)");
}

static void r8q_machine_instance_init(Object *obj)
{
    R8qMachineState *s = R8Q_MACHINE(obj);

    object_property_add_uint64_ptr(obj, "stock-entry", &s->stock_entry,
                                   OBJ_PROP_FLAG_READWRITE);
    object_property_set_description(obj, "stock-entry",
        "XBL_SEC entry address for stock-boot (0 = xbl.elf entry; "
        "HYJ1 nested XBL_SEC/TZ.XF entry is 0x1469b000)");
}

static const TypeInfo r8q_machine_types[] = {
    {
        .name = TYPE_R8Q_MACHINE,
        .parent = TYPE_MACHINE,
        .instance_init = r8q_machine_instance_init,
        .class_init = r8q_machine_class_init,
        .instance_size = sizeof(R8qMachineState),
        .interfaces = aarch64_machine_interfaces,
    },
};

DEFINE_TYPES(r8q_machine_types)
