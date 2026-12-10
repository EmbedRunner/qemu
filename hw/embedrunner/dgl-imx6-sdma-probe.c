/* i.MX6Q SDMA boot stub. SPDX-License-Identifier: GPL-2.0-or-later */
#include "qemu/osdep.h"
#include "qemu/log.h"
#include "hw/core/sysbus.h"

#define TYPE_DGL_IMX6_SDMA_PROBE "dgl-imx6-sdma-probe"
OBJECT_DECLARE_SIMPLE_TYPE(DglImx6SdmaProbe, DGL_IMX6_SDMA_PROBE)

struct DglImx6SdmaProbe {
    SysBusDevice parent_obj;
    MemoryRegion mmio;
};

/*
 * IMX6DQRM Rev. 4, §55.8 SDMAARM memory map. The holes at 0x020, 0x054,
 * 0x068-0x06c, 0x078-0x0fc and 0x180-0x1fc have no register.
 */
static bool sdma_probe_register(hwaddr offset)
{
    if (offset <= 0x074) {
        return offset != 0x020 && offset != 0x054 && offset != 0x068 &&
               offset != 0x06c;
    }
    return (offset >= 0x100 && offset <= 0x17c) || /* CHNPRI0-31 */
           (offset >= 0x200 && offset <= 0x2bc);   /* CHNENBL0-47 */
}

/*
 * Every documented register reads as zero and ignores writes. The stub runs
 * no scripts, so a driver that waits for a channel sees it never finish and
 * times out instead of taking a bus error.
 */
static MemTxResult sdma_probe_read(void *opaque, hwaddr offset, uint64_t *value,
                                   unsigned size, MemTxAttrs attrs)
{
    *value = 0;
    return sdma_probe_register(offset) ? MEMTX_OK : MEMTX_DECODE_ERROR;
}

static MemTxResult sdma_probe_write(void *opaque, hwaddr offset, uint64_t value,
                                    unsigned size, MemTxAttrs attrs)
{
    if (!sdma_probe_register(offset)) {
        return MEMTX_DECODE_ERROR;
    }
    if (offset == 0x00c) { /* HSTART: a channel start the stub cannot run */
        qemu_log_mask(LOG_UNIMP,
                      "dgl-imx6-sdma-probe: ignored HSTART write 0x%08" PRIx64 "\n",
                      value);
    }
    return MEMTX_OK;
}

static const MemoryRegionOps sdma_probe_ops = {
    .read_with_attrs = sdma_probe_read,
    .write_with_attrs = sdma_probe_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 4, .max_access_size = 4 },
    .impl = { .min_access_size = 4, .max_access_size = 4 },
};

static void sdma_probe_init(Object *obj)
{
    DglImx6SdmaProbe *s = DGL_IMX6_SDMA_PROBE(obj);

    memory_region_init_io(&s->mmio, obj, &sdma_probe_ops, s,
                          TYPE_DGL_IMX6_SDMA_PROBE, 0x2c0);
    sysbus_init_mmio(SYS_BUS_DEVICE(obj), &s->mmio);
}

static void sdma_probe_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);

    dc->desc = "i.MX6Q SDMA boot stub";
    dc->user_creatable = false;
}

static const TypeInfo sdma_probe_type = {
    .name = TYPE_DGL_IMX6_SDMA_PROBE,
    .parent = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(DglImx6SdmaProbe),
    .instance_init = sdma_probe_init,
    .class_init = sdma_probe_class_init,
};

static void sdma_probe_register_types(void)
{
    type_register_static(&sdma_probe_type);
}

type_init(sdma_probe_register_types)
