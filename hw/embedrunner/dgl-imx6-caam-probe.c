/* i.MX6Q CAAM initialization registers. SPDX-License-Identifier: GPL-2.0-or-later */
#include "qemu/osdep.h"
#include "hw/core/sysbus.h"
#include "migration/vmstate.h"

#define TYPE_DGL_IMX6_CAAM_PROBE "dgl-imx6-caam-probe"
OBJECT_DECLARE_SIMPLE_TYPE(DglImx6CaamProbe, DGL_IMX6_CAAM_PROBE)

#define CAAM_PAGE_SIZE 0x1000
#define CAAM_MCFGR     0x0004
#define JR_IRSAR       0x0014
#define JR_ORSFR       0x003c
#define JR_INTR        0x004c
#define JR_COMMAND     0x006c
#define JR_HALT_DONE   (1u << 3)
#define JR_RESET       1u

typedef struct CaamProbeRing {
    uint32_t input_base[2];
    uint32_t output_base[2];
    uint32_t input_size;
    uint32_t output_size;
    uint32_t config;
    bool halted;
} CaamProbeRing;

struct DglImx6CaamProbe {
    SysBusDevice parent_obj;
    MemoryRegion mmio;
    uint32_t mcfgr;
    CaamProbeRing ring[2];
};

static uint32_t *caam_ring_config(CaamProbeRing *ring, hwaddr offset)
{
    switch (offset) {
    case 0x00:
        return &ring->input_base[0];
    case 0x04:
        return &ring->input_base[1];
    case 0x0c:
        return &ring->input_size;
    case 0x20:
        return &ring->output_base[0];
    case 0x24:
        return &ring->output_base[1];
    case 0x2c:
        return &ring->output_size;
    case 0x54:
        return &ring->config;
    default:
        return NULL;
    }
}

static MemTxResult caam_read(void *opaque, hwaddr offset, uint64_t *value,
                             unsigned size, MemTxAttrs attrs)
{
    DglImx6CaamProbe *s = opaque;
    unsigned page = offset / CAAM_PAGE_SIZE;

    *value = 0;
    if (!page) {
        switch (offset) {
        case CAAM_MCFGR:
            *value = s->mcfgr;
            return MEMTX_OK;
        case 0x000c: /* Security configuration */
        case 0x0fa4:
        case 0x0fa8:
        case 0x0fd4:
        case 0x0fe4:
        case 0x0fec:
        case 0x0ff4:
        case 0x0ff8:
        case 0x0ffc:
            /* Idle controller with no advertised crypto engines. */
            return MEMTX_OK;
        default:
            return MEMTX_DECODE_ERROR;
        }
    }

    CaamProbeRing *ring = &s->ring[page - 1];
    hwaddr reg = offset % CAAM_PAGE_SIZE;
    uint32_t *word = caam_ring_config(ring, reg);

    if (word) {
        *value = *word;
        return MEMTX_OK;
    }
    switch (reg) {
    case JR_INTR:
        *value = ring->halted ? JR_HALT_DONE : 0;
        return MEMTX_OK;
    case JR_COMMAND:
    case JR_IRSAR:
    case JR_ORSFR:
        /* Reset completes immediately. No jobs can enter or leave the ring. */
        return MEMTX_OK;
    default:
        return MEMTX_DECODE_ERROR;
    }
}

static MemTxResult caam_write(void *opaque, hwaddr offset, uint64_t value,
                              unsigned size, MemTxAttrs attrs)
{
    DglImx6CaamProbe *s = opaque;
    unsigned page = offset / CAAM_PAGE_SIZE;

    if (!page) {
        if (offset != CAAM_MCFGR) {
            return MEMTX_DECODE_ERROR;
        }
        s->mcfgr = value;
        return MEMTX_OK;
    }

    CaamProbeRing *ring = &s->ring[page - 1];
    hwaddr reg = offset % CAAM_PAGE_SIZE;
    uint32_t *word = caam_ring_config(ring, reg);

    if (word) {
        *word = value;
        return MEMTX_OK;
    }
    if (reg == JR_COMMAND) {
        /* The first request flushes the empty ring, the second resets it.
         * The ring base, size and configuration survive the ring reset. */
        if (value & JR_RESET) {
            ring->halted = !ring->halted;
        }
        return MEMTX_OK;
    }
    return MEMTX_DECODE_ERROR;
}

static const MemoryRegionOps caam_ops = {
    .read_with_attrs = caam_read,
    .write_with_attrs = caam_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 4, .max_access_size = 4 },
    .impl = { .min_access_size = 4, .max_access_size = 4 },
};

static void caam_reset(DeviceState *dev)
{
    DglImx6CaamProbe *s = DGL_IMX6_CAAM_PROBE(dev);

    s->mcfgr = 0;
    memset(s->ring, 0, sizeof(s->ring));
}

static const VMStateDescription caam_ring_vmstate = {
    .name = "imx6-caam-probe-ring",
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32_ARRAY(input_base, CaamProbeRing, 2),
        VMSTATE_UINT32_ARRAY(output_base, CaamProbeRing, 2),
        VMSTATE_UINT32(input_size, CaamProbeRing),
        VMSTATE_UINT32(output_size, CaamProbeRing),
        VMSTATE_UINT32(config, CaamProbeRing),
        VMSTATE_BOOL(halted, CaamProbeRing),
        VMSTATE_END_OF_LIST()
    },
};

static const VMStateDescription caam_vmstate = {
    .name = TYPE_DGL_IMX6_CAAM_PROBE,
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32(mcfgr, DglImx6CaamProbe),
        VMSTATE_STRUCT_ARRAY(ring, DglImx6CaamProbe, 2, 1,
                             caam_ring_vmstate, CaamProbeRing),
        VMSTATE_END_OF_LIST()
    },
};

static void caam_init(Object *obj)
{
    DglImx6CaamProbe *s = DGL_IMX6_CAAM_PROBE(obj);

    memory_region_init_io(&s->mmio, obj, &caam_ops, s,
                          TYPE_DGL_IMX6_CAAM_PROBE, 3 * CAAM_PAGE_SIZE);
    sysbus_init_mmio(SYS_BUS_DEVICE(obj), &s->mmio);
}

static void caam_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);

    dc->desc = "i.MX6Q CAAM boot probe";
    dc->user_creatable = false;
    dc->vmsd = &caam_vmstate;
    device_class_set_legacy_reset(dc, caam_reset);
}

static const TypeInfo caam_type = {
    .name = TYPE_DGL_IMX6_CAAM_PROBE,
    .parent = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(DglImx6CaamProbe),
    .instance_init = caam_init,
    .class_init = caam_class_init,
};

static void caam_register_types(void)
{
    type_register_static(&caam_type);
}

type_init(caam_register_types)
