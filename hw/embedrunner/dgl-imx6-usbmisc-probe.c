/* i.MX6Q USB non-core boot registers. SPDX-License-Identifier: GPL-2.0-or-later */
#include "qemu/osdep.h"
#include "hw/core/sysbus.h"
#include "migration/vmstate.h"

#define TYPE_DGL_IMX6_USBMISC_PROBE "dgl-imx6-usbmisc-probe"
OBJECT_DECLARE_SIMPLE_TYPE(DglImx6UsbmiscProbe, DGL_IMX6_USBMISC_PROBE)

#define USBNC_CTRL_RESET 0x3000u
#define USBNC_OVER_CUR_DIS (1u << 7)

struct DglImx6UsbmiscProbe {
    SysBusDevice parent_obj;
    MemoryRegion mmio;
    uint32_t control[2];
};

static uint64_t usbmisc_read(void *opaque, hwaddr offset, unsigned size)
{
    DglImx6UsbmiscProbe *s = opaque;

    return s->control[offset / 4];
}

static void usbmisc_write(void *opaque, hwaddr offset, uint64_t value,
                           unsigned size)
{
    DglImx6UsbmiscProbe *s = opaque;

    /* Only the boot-time overcurrent disable bit is modeled. */
    s->control[offset / 4] = USBNC_CTRL_RESET | (value & USBNC_OVER_CUR_DIS);
}

static const MemoryRegionOps usbmisc_ops = {
    .read = usbmisc_read,
    .write = usbmisc_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 4, .max_access_size = 4 },
    .impl = { .min_access_size = 4, .max_access_size = 4 },
};

static void usbmisc_reset(DeviceState *dev)
{
    DglImx6UsbmiscProbe *s = DGL_IMX6_USBMISC_PROBE(dev);

    for (unsigned i = 0; i < G_N_ELEMENTS(s->control); i++) {
        s->control[i] = USBNC_CTRL_RESET;
    }
}

static const VMStateDescription usbmisc_vmstate = {
    .name = TYPE_DGL_IMX6_USBMISC_PROBE,
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32_ARRAY(control, DglImx6UsbmiscProbe, 2),
        VMSTATE_END_OF_LIST()
    },
};

static void usbmisc_init(Object *obj)
{
    DglImx6UsbmiscProbe *s = DGL_IMX6_USBMISC_PROBE(obj);

    memory_region_init_io(&s->mmio, obj, &usbmisc_ops, s,
                          TYPE_DGL_IMX6_USBMISC_PROBE, sizeof(s->control));
    sysbus_init_mmio(SYS_BUS_DEVICE(obj), &s->mmio);
}

static void usbmisc_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);

    dc->desc = "i.MX6Q USBMISC boot probe";
    dc->user_creatable = false;
    dc->vmsd = &usbmisc_vmstate;
    device_class_set_legacy_reset(dc, usbmisc_reset);
}

static const TypeInfo usbmisc_type = {
    .name = TYPE_DGL_IMX6_USBMISC_PROBE,
    .parent = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(DglImx6UsbmiscProbe),
    .instance_init = usbmisc_init,
    .class_init = usbmisc_class_init,
};

static void usbmisc_register_types(void)
{
    type_register_static(&usbmisc_type);
}

type_init(usbmisc_register_types)
