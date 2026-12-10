/* i.MX6Q AUDMUX boot registers. SPDX-License-Identifier: GPL-2.0-or-later */
#include "qemu/osdep.h"
#include "hw/core/sysbus.h"
#include "migration/vmstate.h"

#define TYPE_DGL_IMX6_AUDMUX "dgl-imx6-audmux"
OBJECT_DECLARE_SIMPLE_TYPE(DglImx6Audmux, DGL_IMX6_AUDMUX)

/* IMX6DQRM Rev. 4, §16.6. Each port has a PTCR followed by a PDCR. */
#define PTCR_MASK 0xfffff800u
#define PDCR_MASK 0x0000f1ffu

static const uint32_t audmux_reset_values[] = {
    0xad400800, 0x0000a000, /* Port 1 */
    0xa5000800, 0x00008000,
    0x9cc00800, 0x00006000,
    0x00000800, 0x00004000,
    0x00000800, 0x00002000,
    0x00000800, 0x00000000,
    0x00000800, 0x0000c000, /* Port 7 */
};

struct DglImx6Audmux {
    SysBusDevice parent_obj;
    MemoryRegion mmio;
    uint32_t reg[G_N_ELEMENTS(audmux_reset_values)];
};

static uint64_t audmux_read(void *opaque, hwaddr offset, unsigned size)
{
    DglImx6Audmux *s = opaque;

    return s->reg[offset / 4];
}

static void audmux_write(void *opaque, hwaddr offset, uint64_t value,
                         unsigned size)
{
    DglImx6Audmux *s = opaque;
    unsigned index = offset / 4;

    s->reg[index] = value & (index % 2 ? PDCR_MASK : PTCR_MASK);
}

static const MemoryRegionOps audmux_ops = {
    .read = audmux_read,
    .write = audmux_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 4, .max_access_size = 4 },
    .impl = { .min_access_size = 4, .max_access_size = 4 },
};

static void audmux_reset(DeviceState *dev)
{
    DglImx6Audmux *s = DGL_IMX6_AUDMUX(dev);

    memcpy(s->reg, audmux_reset_values, sizeof(s->reg));
}

static const VMStateDescription audmux_vmstate = {
    .name = TYPE_DGL_IMX6_AUDMUX,
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32_ARRAY(reg, DglImx6Audmux,
                             G_N_ELEMENTS(audmux_reset_values)),
        VMSTATE_END_OF_LIST()
    },
};

static void audmux_init(Object *obj)
{
    DglImx6Audmux *s = DGL_IMX6_AUDMUX(obj);

    memory_region_init_io(&s->mmio, obj, &audmux_ops, s, TYPE_DGL_IMX6_AUDMUX,
                          sizeof(s->reg));
    sysbus_init_mmio(SYS_BUS_DEVICE(obj), &s->mmio);
}

static void audmux_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);

    dc->desc = "i.MX6Q AUDMUX boot configuration";
    dc->user_creatable = false;
    dc->vmsd = &audmux_vmstate;
    device_class_set_legacy_reset(dc, audmux_reset);
}

static const TypeInfo audmux_type = {
    .name = TYPE_DGL_IMX6_AUDMUX,
    .parent = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(DglImx6Audmux),
    .instance_init = audmux_init,
    .class_init = audmux_class_init,
};

static void audmux_register_types(void)
{
    type_register_static(&audmux_type);
}

type_init(audmux_register_types)
