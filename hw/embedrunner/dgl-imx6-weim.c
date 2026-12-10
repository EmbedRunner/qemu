/* i.MX6Q WEIM boot registers. SPDX-License-Identifier: GPL-2.0-or-later */
#include "qemu/osdep.h"
#include "hw/core/sysbus.h"
#include "migration/vmstate.h"

#define TYPE_DGL_IMX6_WEIM "dgl-imx6-weim"
OBJECT_DECLARE_SIMPLE_TYPE(DglImx6Weim, DGL_IMX6_WEIM)

/* IMX6DQRM Rev. 4, §22.9 register summary and field definitions. */
static const struct {
    uint32_t reset;
    uint32_t mask;
} weim_cs0_regs[] = {
    { 0x00610088, 0xffffffff }, /* GCR1 */
    { 0x00001010, 0x000013f3 }, /* GCR2 */
    { 0x1c002000, 0x3f7f7777 }, /* RCR1 */
    { 0x00000000, 0x0000f37f }, /* RCR2 */
    { 0x1c000000, 0xffffffff }, /* WCR1 */
    { 0x00000000, 0x00000001 }, /* WCR2 */
};

struct DglImx6Weim {
    SysBusDevice parent_obj;
    MemoryRegion mmio;
    uint32_t reg[G_N_ELEMENTS(weim_cs0_regs)];
};

static uint64_t weim_read(void *opaque, hwaddr offset, unsigned size)
{
    DglImx6Weim *s = opaque;

    return s->reg[offset / 4];
}

static void weim_write(void *opaque, hwaddr offset, uint64_t value,
                         unsigned size)
{
    DglImx6Weim *s = opaque;
    unsigned index = offset / 4;

    s->reg[index] = value & weim_cs0_regs[index].mask;
}

static const MemoryRegionOps weim_ops = {
    .read = weim_read,
    .write = weim_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 4, .max_access_size = 4 },
    .impl = { .min_access_size = 4, .max_access_size = 4 },
};

static void weim_reset(DeviceState *dev)
{
    DglImx6Weim *s = DGL_IMX6_WEIM(dev);

    for (unsigned i = 0; i < G_N_ELEMENTS(weim_cs0_regs); i++) {
        s->reg[i] = weim_cs0_regs[i].reset;
    }
}

static const VMStateDescription weim_vmstate = {
    .name = TYPE_DGL_IMX6_WEIM,
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32_ARRAY(reg, DglImx6Weim,
                             G_N_ELEMENTS(weim_cs0_regs)),
        VMSTATE_END_OF_LIST()
    },
};

static void weim_init(Object *obj)
{
    DglImx6Weim *s = DGL_IMX6_WEIM(obj);

    memory_region_init_io(&s->mmio, obj, &weim_ops, s, TYPE_DGL_IMX6_WEIM,
                          sizeof(s->reg));
    sysbus_init_mmio(SYS_BUS_DEVICE(obj), &s->mmio);
}

static void weim_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);

    dc->desc = "i.MX6Q WEIM boot configuration";
    dc->user_creatable = false;
    dc->vmsd = &weim_vmstate;
    device_class_set_legacy_reset(dc, weim_reset);
}

static const TypeInfo weim_type = {
    .name = TYPE_DGL_IMX6_WEIM,
    .parent = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(DglImx6Weim),
    .instance_init = weim_init,
    .class_init = weim_class_init,
};

static void weim_register_types(void)
{
    type_register_static(&weim_type);
}

type_init(weim_register_types)
