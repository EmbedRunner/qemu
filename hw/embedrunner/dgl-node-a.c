/*
 * EmbedRunner node machine: A-profile (Cortex-A) part.
 *
 * A node description version 2 whose "cpus" are Cortex-A CPU types (e.g.
 * "cortex-a53-arm-cpu", only in qemu-system-aarch64) builds the CPUs here,
 * the way QEMU's virt machine does (machvirt_init): object_new, properties
 * (mp-affinity, has_el2, has_el3, ...), the node's address space as the
 * "memory" link, realize -- before the interrupt controller, which is an
 * ordinary description device ("arm_gic"). The GIC <-> CPU wiring
 * (gic_connect_ppis in virt) comes from the description's wires: GIC sysbus
 * IRQs to the CPU's GPIO inputs (IRQ, FIQ, VIRQ, VFIQ) and the CPU's generic
 * timer GPIO outputs to GIC PPI inputs.
 *
 * Boot ("boot": {"kind": "linux", ...}): arm_load_kernel on the first CPU
 * with the boot memory as the RAM (loader_start, ram_size) and QEMU's
 * built-in PSCI (HVC by default, no firmware). Kernel, initrd, command line
 * and DTB come from -kernel / -initrd / -append / -dtb, else from the boot
 * section (kernel, initrd, cmdline, dtb). arm_load_kernel reads them from
 * the MachineState, so the section's values are copied there.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qapi/error.h"
#include "qemu/error-report.h"
#include "qom/object.h"
#include "hw/core/boards.h"
#include "hw/core/irq.h"
#include "hw/core/qdev-properties.h"
#include "system/address-spaces.h"
#include "system/runstate.h"
#include "target/arm/cpu.h"
#include "dgl-node.h"

static void dgl_a_warm_reset(void *opaque, int line, int level)
{
    if (level) {
        /*
         * The core has reset native peripherals in this sync reply.
         * A wired subsystem reset proceeds even with Linux -no-reboot.
         */
        qemu_system_reset_request(SHUTDOWN_CAUSE_SUBSYSTEM_RESET);
    }
}

void dgl_a_build_cpu(DglNodeMachineState *s, QDict *cpu)
{
    const char *path = dgl_desc_str(cpu, "path", "cpu");
    const char *type = dgl_desc_str(cpu, "type", path);
    ObjectClass *oc = object_class_by_name(type);
    Object *obj;
    Error *err = NULL;

    /* Cortex-A types exist only in qemu-system-aarch64. */
    if (!oc || object_class_is_abstract(oc) ||
        !object_class_dynamic_cast(oc, TYPE_ARM_CPU)) {
        dgl_desc_fail("%s: \"%s\" is not an Arm CPU type in this QEMU%s", path, type,
                      oc ? "" : " (Cortex-A CPUs need qemu-system-aarch64)");
    }
    if (s->num_cpus == DGL_MAX_CPUS) {
        dgl_desc_fail("%s: at most %d CPUs per node", path, DGL_MAX_CPUS);
    }
    if (g_hash_table_contains(s->devices, path)) {
        dgl_desc_fail("%s: duplicate path", path);
    }
    obj = object_new(type);
    object_property_add_child(OBJECT(s), path, obj);
    object_unref(obj);
    dgl_set_properties(obj, dgl_desc_dict(cpu, "properties", path), path);
    object_property_set_link(obj, "memory", OBJECT(get_system_memory()), &error_abort);
    if (!qdev_realize(DEVICE(obj), NULL, &err)) {
        error_prepend(&err, "dgl-node: %s (%s): ", path, type);
        error_report_err(err);
        exit(1);
    }
    qdev_init_gpio_in_named(DEVICE(obj), dgl_a_warm_reset, "dgl-warm-reset", 1);
    s->cpus[s->num_cpus++] = obj;
    g_hash_table_insert(s->devices, g_strdup(path), DEVICE(obj));
}

/* MachineState file option *field (-kernel, ...) if set, else boot[key]. */
static void dgl_boot_option(char **field, QDict *boot, const char *key)
{
    const char *value = dgl_desc_opt_str(boot, key, "boot");

    if (value && (!*field || !**field)) {
        g_free(*field);
        *field = g_strdup(value);
    }
}

/* SRC provides secondary reset and boot, as on Sabrelite. */
static void dgl_imx6_secondary(ARMCPU *cpu, const struct arm_boot_info *info)
{
}

void dgl_a_boot_linux(DglNodeMachineState *s, MachineState *machine, QDict *boot,
                      bool imx6q)
{
    const char *path = dgl_desc_str(boot, "memory", "boot");
    const char *psci = dgl_desc_opt_str(boot, "psci", "boot") ?: "hvc";
    DglMemory *mem = g_hash_table_lookup(s->memories, path);
    struct arm_boot_info *info = &s->binfo;

    if (!mem || mem->read_only) {
        dgl_desc_fail("boot: \"%s\" is not a read/write memory of this node", path);
    }
    dgl_boot_option(&machine->kernel_filename, boot, "kernel");
    dgl_boot_option(&machine->initrd_filename, boot, "initrd");
    dgl_boot_option(&machine->kernel_cmdline, boot, "cmdline");
    dgl_boot_option(&machine->dtb, boot, "dtb");
    if (!machine->kernel_filename) {
        dgl_desc_fail("boot: no kernel (pass -kernel or set boot.kernel)");
    }
    if (!machine->dtb) {
        dgl_desc_fail("boot: no device tree (pass -dtb or set boot.dtb)");
    }

    info->loader_start = mem->base;
    info->ram_size = mem->size;
    info->board_id = -1;
    if (imx6q) {
        info->secure_boot = true;
        info->write_secondary_boot = dgl_imx6_secondary;
        info->secondary_cpu_reset_hook = dgl_imx6_secondary;
    }
    if (strcmp(psci, "hvc") == 0) {
        info->psci_conduit = QEMU_PSCI_CONDUIT_HVC;
    } else if (strcmp(psci, "smc") == 0) {
        info->psci_conduit = QEMU_PSCI_CONDUIT_SMC;
    } else if (strcmp(psci, "none") == 0) {
        info->psci_conduit = QEMU_PSCI_CONDUIT_DISABLED;
    } else {
        dgl_desc_fail("boot: unknown psci \"%s\" (\"hvc\", \"smc\" or \"none\")", psci);
    }
    /*
     * Also loads the DTB into the boot memory, rewriting /memory (from
     * loader_start and ram_size), /chosen (bootargs, initrd) and /psci, and
     * powers off the secondary CPUs (PSCI CPU_ON starts them).
     */
    arm_load_kernel(ARM_CPU(s->cpus[0]), machine, info);
}
