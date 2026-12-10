/* i.MX6Q MMDC0 boot registers. SPDX-License-Identifier: GPL-2.0-or-later */
#include "qemu/osdep.h"
#include "hw/core/sysbus.h"
#include "migration/vmstate.h"

#define TYPE_DGL_IMX6_MMDC_PROBE "dgl-imx6-mmdc-probe"
OBJECT_DECLARE_SIMPLE_TYPE(DglImx6MmdcProbe, DGL_IMX6_MMDC_PROBE)

/* IMX6DQRM Rev. 4, sections 44.12.7 and 44.12.17. */
#define MMDC_MDMISC       0x018
#define MMDC_MDMISC_RESET 0x00001600u
#define MMDC_MAPSR        0x404
#define MMDC_MAPSR_RESET  0x00001007u
#define MMDC_MAPSR_PSD    1u

struct DglImx6MmdcProbe {
    SysBusDevice parent_obj;
    MemoryRegion mmio;
    uint32_t mapsr;
};

static MemTxResult mmdc_read(void *opaque, hwaddr offset, uint64_t *value,
                             unsigned size, MemTxAttrs attrs)
{
    DglImx6MmdcProbe *s = opaque;

    switch (offset) {
    case MMDC_MDMISC:
        *value = MMDC_MDMISC_RESET;
        return MEMTX_OK;
    case MMDC_MAPSR:
        *value = s->mapsr;
        return MEMTX_OK;
    default:
        *value = 0;
        return MEMTX_DECODE_ERROR;
    }
}

static MemTxResult mmdc_write(void *opaque, hwaddr offset, uint64_t value,
                              unsigned size, MemTxAttrs attrs)
{
    DglImx6MmdcProbe *s = opaque;

    if (offset != MMDC_MAPSR) {
        return MEMTX_DECODE_ERROR;
    }
    s->mapsr = (MMDC_MAPSR_RESET & ~MMDC_MAPSR_PSD) | (value & MMDC_MAPSR_PSD);
    return MEMTX_OK;
}

static const MemoryRegionOps mmdc_ops = {
    .read_with_attrs = mmdc_read,
    .write_with_attrs = mmdc_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 4, .max_access_size = 4 },
    .impl = { .min_access_size = 4, .max_access_size = 4 },
};

static void mmdc_reset(DeviceState *dev)
{
    DglImx6MmdcProbe *s = DGL_IMX6_MMDC_PROBE(dev);

    s->mapsr = MMDC_MAPSR_RESET;
}

static const VMStateDescription mmdc_vmstate = {
    .name = TYPE_DGL_IMX6_MMDC_PROBE,
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32(mapsr, DglImx6MmdcProbe),
        VMSTATE_END_OF_LIST()
    },
};

static void mmdc_init(Object *obj)
{
    DglImx6MmdcProbe *s = DGL_IMX6_MMDC_PROBE(obj);

    memory_region_init_io(&s->mmio, obj, &mmdc_ops, s,
                          TYPE_DGL_IMX6_MMDC_PROBE, MMDC_MAPSR + 4);
    sysbus_init_mmio(SYS_BUS_DEVICE(obj), &s->mmio);
}

static void mmdc_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);

    dc->desc = "i.MX6Q MMDC0 boot registers";
    dc->user_creatable = false;
    dc->vmsd = &mmdc_vmstate;
    device_class_set_legacy_reset(dc, mmdc_reset);
}

static const TypeInfo mmdc_type = {
    .name = TYPE_DGL_IMX6_MMDC_PROBE,
    .parent = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(DglImx6MmdcProbe),
    .instance_init = mmdc_init,
    .class_init = mmdc_class_init,
};

static void mmdc_register_types(void)
{
    type_register_static(&mmdc_type);
}

type_init(mmdc_register_types)
