/*
 * EmbedRunner lockstep fixture for the FSL_IMX6 aggregate.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qapi/error.h"
#include "qemu/error-report.h"
#include "qemu/units.h"
#include "exec/icount.h"
#include "hw/arm/fsl-imx6.h"
#include "system/address-spaces.h"
#include "dgl-node.h"

#define DGL_IMX6_LINK_TEST "dgl-imx6-link-test"

static void dgl_imx6_link_init(MachineState *machine)
{
    DglNodeMachineState *s = DGL_NODE_MACHINE(machine);
    DeviceState *dev;
    FslIMX6State *soc;

    if (!s->link_name || !*s->link_name || s->desc_path ||
        machine->kernel_filename || machine->initrd_filename ||
        !icount_enabled()) {
        error_report("%s: link and icount are required; use a synthetic loader",
                     DGL_IMX6_LINK_TEST);
        exit(1);
    }
    if (!machine->ram || machine->ram_size != GiB || !machine->memdev ||
        !object_dynamic_cast(OBJECT(machine->memdev), "memory-backend-dgl-shm")) {
        error_report("%s: expected 1 GiB of shared DDR", DGL_IMX6_LINK_TEST);
        exit(1);
    }

    dev = qdev_new(TYPE_FSL_IMX6);
    soc = FSL_IMX6(dev);
    object_property_add_child(OBJECT(machine), "soc", OBJECT(dev));
    qdev_realize_and_unref(dev, NULL, &error_fatal);
    memory_region_add_subregion(get_system_memory(), FSL_IMX6_MMDC_ADDR,
                                machine->ram);

    /* The aggregate owns every CPU; the bridge keeps borrowed references. */
    s->num_cpus = machine->smp.cpus;
    for (unsigned i = 0; i < s->num_cpus; i++) {
        s->cpus[i] = OBJECT(&soc->cpu[i]);
    }
    dgl_node_init_tables(s);
    s->node_name = g_strdup(DGL_IMX6_LINK_TEST);
    dgl_node_open_link(s);
    if (!dgl_link_lockstep(s->link)) {
        error_report("%s: the link must use lockstep", DGL_IMX6_LINK_TEST);
        exit(1);
    }
}

static void dgl_imx6_link_class_init(ObjectClass *oc, const void *data)
{
    MachineClass *mc = MACHINE_CLASS(oc);
    static const char * const cpu_types[] = {
        ARM_CPU_TYPE_NAME("cortex-a9"),
        NULL
    };

    mc->desc = "EmbedRunner i.MX6Q aggregate link test";
    mc->init = dgl_imx6_link_init;
    mc->max_cpus = FSL_IMX6_NUM_CPUS;
    mc->default_cpus = FSL_IMX6_NUM_CPUS;
    mc->default_cpu_type = cpu_types[0];
    mc->valid_cpu_types = cpu_types;
    mc->default_ram_size = GiB;
    mc->default_ram_id = "dgl-imx6-link.ram";
}

static const TypeInfo dgl_imx6_link_info = {
    .name = MACHINE_TYPE_NAME(DGL_IMX6_LINK_TEST),
    .parent = TYPE_DGL_NODE_MACHINE,
    .class_init = dgl_imx6_link_class_init,
};

static void dgl_imx6_link_register(void)
{
    type_register_static(&dgl_imx6_link_info);
}

type_init(dgl_imx6_link_register)
