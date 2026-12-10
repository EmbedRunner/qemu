/* i.MX6Q IOMUXC boot configuration. SPDX-License-Identifier: GPL-2.0-or-later */
#include "qemu/osdep.h"
#include "hw/core/sysbus.h"
#include "migration/vmstate.h"

#define TYPE_DGL_IMX6_IOMUXC_GPR "dgl-imx6-iomuxc-gpr"
OBJECT_DECLARE_SIMPLE_TYPE(DglImx6IomuxcGpr, DGL_IMX6_IOMUXC_GPR)

/* IMX6DQRM Rev. 4, section 36.4. The SATA adapter owns GPR13. */
static const struct {
    uint32_t reset;
    uint32_t mask;
} gpr_regs[13] = {
    [1]  = { 0x48400005, 0x002530ff }, /* Clock, interrupt, and WEIM controls */
    [2]  = { 0x00000000, 0x003707ff }, /* LVDS configuration */
    [4]  = { 0x00000000, 0x000000cf }, /* IPU and VPU AXI cache controls */
    [6]  = { 0x22222222, 0xffffffff }, /* IPU1 QoS */
    [7]  = { 0x22222222, 0xffffffff }, /* IPU2 QoS */
    [8]  = { 0x00000000, 0xffffffff }, /* PCIe PHY transmit tuning */
    [12] = { 0x0f000000, 0x0000f5f0 }, /* PCIe mode, LTSSM, and LOS level */
};

struct DglImx6IomuxcGpr {
    SysBusDevice parent_obj;
    MemoryRegion mmio;
    uint32_t reg[G_N_ELEMENTS(gpr_regs)];
};

static MemTxResult gpr_read(void *opaque, hwaddr offset, uint64_t *value,
                            unsigned size, MemTxAttrs attrs)
{
    DglImx6IomuxcGpr *s = opaque;
    unsigned index = offset / 4;

    *value = s->reg[index];
    return gpr_regs[index].mask ? MEMTX_OK : MEMTX_DECODE_ERROR;
}

static MemTxResult gpr_write(void *opaque, hwaddr offset, uint64_t value,
                             unsigned size, MemTxAttrs attrs)
{
    DglImx6IomuxcGpr *s = opaque;
    unsigned index = offset / 4;
    uint32_t mask = gpr_regs[index].mask;

    if (!mask) {
        return MEMTX_DECODE_ERROR;
    }
    s->reg[index] = (gpr_regs[index].reset & ~mask) | (value & mask);
    return MEMTX_OK;
}

static const MemoryRegionOps gpr_ops = {
    .read_with_attrs = gpr_read,
    .write_with_attrs = gpr_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 4, .max_access_size = 4 },
    .impl = { .min_access_size = 4, .max_access_size = 4 },
};

static void gpr_reset(DeviceState *dev)
{
    DglImx6IomuxcGpr *s = DGL_IMX6_IOMUXC_GPR(dev);

    for (unsigned i = 0; i < G_N_ELEMENTS(gpr_regs); i++) {
        s->reg[i] = gpr_regs[i].reset;
    }
}

static const VMStateDescription gpr_vmstate = {
    .name = TYPE_DGL_IMX6_IOMUXC_GPR,
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32_ARRAY(reg, DglImx6IomuxcGpr, G_N_ELEMENTS(gpr_regs)),
        VMSTATE_END_OF_LIST()
    },
};

static void gpr_init(Object *obj)
{
    DglImx6IomuxcGpr *s = DGL_IMX6_IOMUXC_GPR(obj);

    memory_region_init_io(&s->mmio, obj, &gpr_ops, s,
                          TYPE_DGL_IMX6_IOMUXC_GPR, sizeof(s->reg));
    sysbus_init_mmio(SYS_BUS_DEVICE(obj), &s->mmio);
}

static void gpr_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);

    dc->desc = "i.MX6Q IOMUXC general-purpose boot registers";
    dc->user_creatable = false;
    dc->vmsd = &gpr_vmstate;
    device_class_set_legacy_reset(dc, gpr_reset);
}

static const TypeInfo gpr_type = {
    .name = TYPE_DGL_IMX6_IOMUXC_GPR,
    .parent = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(DglImx6IomuxcGpr),
    .instance_init = gpr_init,
    .class_init = gpr_class_init,
};

static void gpr_register_types(void)
{
    type_register_static(&gpr_type);
}

type_init(gpr_register_types)
