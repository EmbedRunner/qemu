/* i.MX6Q GPC wake mask registers. SPDX-License-Identifier: GPL-2.0-or-later */
#include "qemu/osdep.h"
#include "qemu/bitops.h"
#include "hw/core/sysbus.h"
#include "migration/vmstate.h"

#define TYPE_DGL_IMX6_GPC_PROBE "dgl-imx6-gpc-probe"
OBJECT_DECLARE_SIMPLE_TYPE(DglImx6GpcProbe, DGL_IMX6_GPC_PROBE)

#define GPC_MASK_WORDS 4

struct DglImx6GpcProbe {
    SysBusDevice parent_obj;
    MemoryRegion mmio;
    uint32_t mask[GPC_MASK_WORDS];
};

/* The mapping begins at IMR1, eight bytes into the GPC aperture. */
static uint64_t gpc_imr_read(void *opaque, hwaddr offset, unsigned size)
{
    DglImx6GpcProbe *s = opaque;

    return extract32(s->mask[offset / 4], (offset % 4) * 8, size * 8);
}

static void gpc_imr_write(void *opaque, hwaddr offset, uint64_t value,
                          unsigned size)
{
    DglImx6GpcProbe *s = opaque;
    uint32_t *word = &s->mask[offset / 4];

    *word = deposit32(*word, (offset % 4) * 8, size * 8, value);
}

static const MemoryRegionOps gpc_imr_ops = {
    .read = gpc_imr_read,
    .write = gpc_imr_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 4 },
    .impl = { .min_access_size = 1, .max_access_size = 4 },
};

static void gpc_imr_reset(DeviceState *dev)
{
    DglImx6GpcProbe *s = DGL_IMX6_GPC_PROBE(dev);

    memset(s->mask, 0, sizeof(s->mask));
}

static const VMStateDescription gpc_imr_vmstate = {
    .name = TYPE_DGL_IMX6_GPC_PROBE,
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32_ARRAY(mask, DglImx6GpcProbe, GPC_MASK_WORDS),
        VMSTATE_END_OF_LIST()
    },
};

static void gpc_imr_init(Object *obj)
{
    DglImx6GpcProbe *s = DGL_IMX6_GPC_PROBE(obj);

    memory_region_init_io(&s->mmio, obj, &gpc_imr_ops, s,
                          TYPE_DGL_IMX6_GPC_PROBE, sizeof(s->mask));
    sysbus_init_mmio(SYS_BUS_DEVICE(obj), &s->mmio);
}

static void gpc_imr_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);

    dc->desc = "i.MX6Q GPC wake mask registers";
    dc->user_creatable = false;
    dc->vmsd = &gpc_imr_vmstate;
    device_class_set_legacy_reset(dc, gpc_imr_reset);
}

static const TypeInfo gpc_imr_type = {
    .name = TYPE_DGL_IMX6_GPC_PROBE,
    .parent = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(DglImx6GpcProbe),
    .instance_init = gpc_imr_init,
    .class_init = gpc_imr_class_init,
};

static void gpc_imr_register_types(void)
{
    type_register_static(&gpc_imr_type);
}

type_init(gpc_imr_register_types)
