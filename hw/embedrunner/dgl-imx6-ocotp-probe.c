/* i.MX6Q OCOTP boot registers. SPDX-License-Identifier: GPL-2.0-or-later */
#include "qemu/osdep.h"
#include "hw/core/sysbus.h"

#define TYPE_DGL_IMX6_OCOTP_PROBE "dgl-imx6-ocotp-probe"
OBJECT_DECLARE_SIMPLE_TYPE(DglImx6OcotpProbe, DGL_IMX6_OCOTP_PROBE)

#define OCOTP_CTRL       0x000
#define OCOTP_CTRL_CLR   0x008
#define OCOTP_CFG0       0x410
#define OCOTP_CFG1       0x420
#define OCOTP_CTRL_ERROR (1u << 9)

struct DglImx6OcotpProbe {
    SysBusDevice parent_obj;
    MemoryRegion mmio;
};

static MemTxResult ocotp_read(void *opaque, hwaddr offset, uint64_t *value,
                              unsigned size, MemTxAttrs attrs)
{
    *value = 0;
    switch (offset) {
    case OCOTP_CTRL:
    case OCOTP_CFG0:
    case OCOTP_CFG1:
        /* Idle controller and blank synthetic configuration shadows. */
        return MEMTX_OK;
    default:
        return MEMTX_DECODE_ERROR;
    }
}

static MemTxResult ocotp_write(void *opaque, hwaddr offset, uint64_t value,
                               unsigned size, MemTxAttrs attrs)
{
    /* The error bit is already clear in this boot-only controller. */
    if (offset == OCOTP_CTRL_CLR && !(value & ~((uint64_t)OCOTP_CTRL_ERROR))) {
        return MEMTX_OK;
    }
    return MEMTX_DECODE_ERROR;
}

static const MemoryRegionOps ocotp_ops = {
    .read_with_attrs = ocotp_read,
    .write_with_attrs = ocotp_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 4, .max_access_size = 4 },
    .impl = { .min_access_size = 4, .max_access_size = 4 },
};

static void ocotp_init(Object *obj)
{
    DglImx6OcotpProbe *s = DGL_IMX6_OCOTP_PROBE(obj);

    memory_region_init_io(&s->mmio, obj, &ocotp_ops, s,
                          TYPE_DGL_IMX6_OCOTP_PROBE, OCOTP_CFG1 + 4);
    sysbus_init_mmio(SYS_BUS_DEVICE(obj), &s->mmio);
}

static void ocotp_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);

    dc->desc = "i.MX6Q OCOTP boot probe";
    dc->user_creatable = false;
}

static const TypeInfo ocotp_type = {
    .name = TYPE_DGL_IMX6_OCOTP_PROBE,
    .parent = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(DglImx6OcotpProbe),
    .instance_init = ocotp_init,
    .class_init = ocotp_class_init,
};

static void ocotp_register_types(void)
{
    type_register_static(&ocotp_type);
}

type_init(ocotp_register_types)
