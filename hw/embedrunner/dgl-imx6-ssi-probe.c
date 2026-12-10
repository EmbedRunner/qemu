/* i.MX6Q SSI1 boot registers. SPDX-License-Identifier: GPL-2.0-or-later */
#include "qemu/osdep.h"
#include "hw/core/sysbus.h"
#include "migration/vmstate.h"

#define TYPE_DGL_IMX6_SSI_PROBE "dgl-imx6-ssi-probe"
OBJECT_DECLARE_SIMPLE_TYPE(DglImx6SsiProbe, DGL_IMX6_SSI_PROBE)

#define SSI_SFCSR          0x2c
#define SSI_SFCSR_RESET    0x00810081u
#define SSI_WATERMARK_MASK 0x00ff00ffu

/* IMX6DQRM Rev. 4, sections 61.9.3 and 61.9.6–9. */
static const struct {
    hwaddr offset;
    uint32_t reset;
    uint32_t mask;
} ssi_config_regs[] = {
    { 0x10, 0x00000000, 0x00001fff }, /* SCR */
    { 0x1c, 0x00000200, 0x000003ff }, /* STCR */
    { 0x20, 0x00000200, 0x000007ff }, /* SRCR */
    { 0x24, 0x00040000, 0x0007ffff }, /* STCCR */
    { 0x28, 0x00040000, 0x0007ffff }, /* SRCCR */
};

struct DglImx6SsiProbe {
    SysBusDevice parent_obj;
    MemoryRegion mmio;
    uint32_t watermarks;
    uint32_t config[G_N_ELEMENTS(ssi_config_regs)];
};

static int ssi_config_index(hwaddr offset)
{
    for (unsigned i = 0; i < G_N_ELEMENTS(ssi_config_regs); i++) {
        if (offset == ssi_config_regs[i].offset) {
            return i;
        }
    }
    return -1;
}

static MemTxResult ssi_read(void *opaque, hwaddr offset, uint64_t *value,
                            unsigned size, MemTxAttrs attrs)
{
    DglImx6SsiProbe *s = opaque;
    int index = ssi_config_index(offset);

    if (index >= 0) {
        *value = s->config[index];
        return MEMTX_OK;
    }
    *value = 0;
    switch (offset) {
    case 0x30: /* Observed probe read, omitted from the Rev. 4 register map */
    case 0x48: /* Transmit slot mask */
    case 0x4c: /* Receive slot mask */
        return MEMTX_OK;
    case 0x18: /* Interrupt enable */
        *value = 0x00003003;
        return MEMTX_OK;
    case SSI_SFCSR:
        *value = s->watermarks;
        return MEMTX_OK;
    default:
        return MEMTX_DECODE_ERROR;
    }
}

static MemTxResult ssi_write(void *opaque, hwaddr offset, uint64_t value,
                             unsigned size, MemTxAttrs attrs)
{
    DglImx6SsiProbe *s = opaque;
    int index = ssi_config_index(offset);

    if (index >= 0) {
        s->config[index] = value & ssi_config_regs[index].mask;
        return MEMTX_OK;
    }
    if (offset != SSI_SFCSR) {
        return MEMTX_DECODE_ERROR;
    }
    s->watermarks = value & SSI_WATERMARK_MASK;
    return MEMTX_OK;
}

static const MemoryRegionOps ssi_ops = {
    .read_with_attrs = ssi_read,
    .write_with_attrs = ssi_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 4, .max_access_size = 4 },
    .impl = { .min_access_size = 4, .max_access_size = 4 },
};

static int ssi_reset_config(void *opaque)
{
    DglImx6SsiProbe *s = opaque;

    for (unsigned i = 0; i < G_N_ELEMENTS(ssi_config_regs); i++) {
        s->config[i] = ssi_config_regs[i].reset;
    }
    return 0;
}

static void ssi_reset(DeviceState *dev)
{
    DglImx6SsiProbe *s = DGL_IMX6_SSI_PROBE(dev);

    ssi_reset_config(s);
    s->watermarks = SSI_SFCSR_RESET;
}

static const VMStateDescription ssi_vmstate = {
    .name = TYPE_DGL_IMX6_SSI_PROBE,
    .version_id = 2,
    .minimum_version_id = 1,
    .pre_load = ssi_reset_config,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32(watermarks, DglImx6SsiProbe),
        VMSTATE_UINT32_ARRAY_V(config, DglImx6SsiProbe,
                               G_N_ELEMENTS(ssi_config_regs), 2),
        VMSTATE_END_OF_LIST()
    },
};

static void ssi_init(Object *obj)
{
    DglImx6SsiProbe *s = DGL_IMX6_SSI_PROBE(obj);

    memory_region_init_io(&s->mmio, obj, &ssi_ops, s, TYPE_DGL_IMX6_SSI_PROBE,
                          0x50);
    sysbus_init_mmio(SYS_BUS_DEVICE(obj), &s->mmio);
}

static void ssi_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);

    dc->desc = "i.MX6Q SSI1 boot probe";
    dc->user_creatable = false;
    dc->vmsd = &ssi_vmstate;
    device_class_set_legacy_reset(dc, ssi_reset);
}

static const TypeInfo ssi_type = {
    .name = TYPE_DGL_IMX6_SSI_PROBE,
    .parent = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(DglImx6SsiProbe),
    .instance_init = ssi_init,
    .class_init = ssi_class_init,
};

static void ssi_register_types(void)
{
    type_register_static(&ssi_type);
}

type_init(ssi_register_types)
