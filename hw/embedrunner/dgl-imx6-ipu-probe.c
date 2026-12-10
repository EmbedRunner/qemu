/* i.MX6Q IPUv3H headless initialization registers. SPDX-License-Identifier: GPL-2.0-or-later */
#include "qemu/osdep.h"
#include "hw/core/sysbus.h"
#include "migration/vmstate.h"

#define TYPE_DGL_IMX6_IPU_PROBE "dgl-imx6-ipu-probe"
OBJECT_DECLARE_SIMPLE_TYPE(DglImx6IpuProbe, DGL_IMX6_IPU_PROBE)

#define IPU_INT_CTRL_FIRST 0x003c
#define IPU_INT_CTRL_LAST  0x0074
#define IPU_DISP_GEN       0x00c4
#define IPU_MEM_RST        0x00dc
#define IPU_INT_STAT_FIRST 0x0200
#define IPU_INT_STAT_LAST  0x0238
#define IPU_RST_MEM_EN     0x0070ffffu
#define IPU_DC_PTR_FIRST   0x58108
#define IPU_DC_PTR_LAST    0x58110
#define IPU_DC_VAL_FIRST   0x58144
#define IPU_DC_VAL_LAST    0x58164

static const struct {
    hwaddr offset;
    hwaddr size;
} ipu_windows[] = {
    { 0, 0x23c },
    { 0x40000, 8 },
    { 0x48000, 8 },
    { 0x58000, 0x168 },
    { 0x60000, 0x18 },
};

struct DglImx6IpuProbe {
    SysBusDevice parent_obj;
    MemoryRegion aperture;
    MemoryRegion registers;
    MemoryRegion windows[G_N_ELEMENTS(ipu_windows)];
    uint32_t reset_select;
    uint32_t dc_ptr[3];
    uint32_t dc_val[9];
};

static uint32_t *ipu_dc_word(DglImx6IpuProbe *s, hwaddr offset)
{
    if (offset >= IPU_DC_PTR_FIRST && offset <= IPU_DC_PTR_LAST) {
        return &s->dc_ptr[(offset - IPU_DC_PTR_FIRST) / 4];
    }
    if (offset >= IPU_DC_VAL_FIRST && offset <= IPU_DC_VAL_LAST) {
        return &s->dc_val[(offset - IPU_DC_VAL_FIRST) / 4];
    }
    return NULL;
}

static MemTxResult ipu_read(void *opaque, hwaddr offset, uint64_t *value,
                            unsigned size, MemTxAttrs attrs)
{
    DglImx6IpuProbe *s = opaque;
    uint32_t *word = ipu_dc_word(s, offset);

    if (offset == IPU_MEM_RST) {
        *value = s->reset_select;
        return MEMTX_OK;
    }
    if (word) {
        *value = *word;
        return MEMTX_OK;
    }
    if (offset >= IPU_INT_STAT_FIRST && offset <= IPU_INT_STAT_LAST) {
        *value = 0;
        return MEMTX_OK;
    }
    *value = 0;
    return MEMTX_DECODE_ERROR;
}

static MemTxResult ipu_write(void *opaque, hwaddr offset, uint64_t value,
                             unsigned size, MemTxAttrs attrs)
{
    DglImx6IpuProbe *s = opaque;
    uint32_t *word = ipu_dc_word(s, offset);

    if (offset == IPU_MEM_RST) {
        /* The probe exposes no IPU internal RAM. Reset completes immediately. */
        s->reset_select = value & IPU_RST_MEM_EN;
        return MEMTX_OK;
    }
    if (word) {
        *word = value;
        return MEMTX_OK;
    }
    if ((offset >= IPU_INT_CTRL_FIRST && offset <= IPU_INT_CTRL_LAST) ||
        (offset >= IPU_INT_STAT_FIRST && offset <= IPU_INT_STAT_LAST) ||
        (offset >= 0x60004 && offset <= 0x60014)) {
        return MEMTX_OK;
    }
    switch (offset) {
    case IPU_DISP_GEN:
    case 0x40004:
    case 0x48004:
    case 0x5801c:
    case 0x5805c:
    case 0x580d4:
        return MEMTX_OK;
    default:
        return MEMTX_DECODE_ERROR;
    }
}

static const MemoryRegionOps ipu_ops = {
    .read_with_attrs = ipu_read,
    .write_with_attrs = ipu_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 4, .max_access_size = 4 },
    .impl = { .min_access_size = 4, .max_access_size = 4 },
};

static void ipu_reset(DeviceState *dev)
{
    DglImx6IpuProbe *s = DGL_IMX6_IPU_PROBE(dev);

    s->reset_select = 0;
    memset(s->dc_ptr, 0, sizeof(s->dc_ptr));
    memset(s->dc_val, 0, sizeof(s->dc_val));
}

static const VMStateDescription ipu_vmstate = {
    .name = TYPE_DGL_IMX6_IPU_PROBE,
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32(reset_select, DglImx6IpuProbe),
        VMSTATE_UINT32_ARRAY(dc_ptr, DglImx6IpuProbe, 3),
        VMSTATE_UINT32_ARRAY(dc_val, DglImx6IpuProbe, 9),
        VMSTATE_END_OF_LIST()
    },
};

static void ipu_init(Object *obj)
{
    DglImx6IpuProbe *s = DGL_IMX6_IPU_PROBE(obj);

    memory_region_init(&s->aperture, obj, "imx6-ipu-probe", 0x60018);
    memory_region_init_io(&s->registers, obj, &ipu_ops, s,
                          "imx6-ipu-probe-registers", 0x60018);
    for (unsigned i = 0; i < G_N_ELEMENTS(ipu_windows); i++) {
        memory_region_init_alias(&s->windows[i], obj, "imx6-ipu-probe-window",
                                 &s->registers, ipu_windows[i].offset,
                                 ipu_windows[i].size);
        memory_region_add_subregion(&s->aperture, ipu_windows[i].offset,
                                    &s->windows[i]);
    }
    sysbus_init_mmio(SYS_BUS_DEVICE(obj), &s->aperture);
}

static void ipu_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);

    dc->desc = "i.MX6Q IPUv3H headless probe";
    dc->user_creatable = false;
    dc->vmsd = &ipu_vmstate;
    device_class_set_legacy_reset(dc, ipu_reset);
}

static const TypeInfo ipu_type = {
    .name = TYPE_DGL_IMX6_IPU_PROBE,
    .parent = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(DglImx6IpuProbe),
    .instance_init = ipu_init,
    .class_init = ipu_class_init,
};

static void ipu_register_types(void)
{
    type_register_static(&ipu_type);
}

type_init(ipu_register_types)
