/* i.MX6Q APBH bridge DMA. SPDX-License-Identifier: GPL-2.0-or-later */
#include "qemu/osdep.h"
#include "qemu/bswap.h"
#include "qemu/log.h"
#include "qemu/timer.h"
#include "hw/core/irq.h"
#include "migration/vmstate.h"
#include "system/address-spaces.h"
#include "dgl-imx6-apbh.h"

OBJECT_DECLARE_SIMPLE_TYPE(DglImx6Apbh, DGL_IMX6_APBH)

#define APBH_CHANNELS    4
#define APBH_CH_MASK     0xfu
#define APBH_STATUS_MASK 0x000f000fu
#define APBH_CTRL0_RESET 0xe0000000u
#define APBH_CTRL0_MASK  0xf000000fu
#define APBH_SFTRST      (1u << 31)
#define APBH_CLKGATE     (1u << 30)
#define APBH_BURST_RESET 0x00555555u
#define APBH_CH_BASE     0x100
#define APBH_CH_STRIDE   0x70
#define APBH_STEP_NS     1000

enum {
    CMD_CHAIN = 1u << 2,
    CMD_IRQ = 1u << 3,
    CMD_LOCK = 1u << 4,
    CMD_WAIT_READY = 1u << 5,
    CMD_DEC_SEMA = 1u << 6,
    CMD_WAIT_END = 1u << 7,
    CMD_HALT = 1u << 8,
};

enum {
    CMD_NONE, CMD_WRITE_RAM, CMD_READ_RAM, CMD_SENSE,
};

typedef enum ApbhResult {
    APBH_OK, APBH_BUS_ERROR, APBH_TERMINATED,
} ApbhResult;

typedef enum ApbhPhase {
    APBH_FETCH, APBH_WAIT_READY, APBH_WAIT_END,
} ApbhPhase;

typedef struct ApbhChannel {
    uint32_t current;
    uint32_t next;
    uint32_t command;
    uint32_t buffer;
    uint8_t sema;
    uint8_t phase;
    bool halted;
} ApbhChannel;

struct DglImx6Apbh {
    SysBusDevice parent_obj;
    MemoryRegion mmio;
    qemu_irq irq;
    QEMUTimer *timer;
    const DglApbhEndpointOps *endpoint;
    void *endpoint_opaque;
    uint32_t ctrl0;
    uint32_t ctrl1;
    uint32_t ctrl2;
    uint32_t freeze;
    uint32_t burst;
    uint8_t cursor;
    uint8_t lock_owner; /* APBH_CHANNELS means unlocked. */
    ApbhChannel ch[APBH_CHANNELS];
};

void dgl_apbh_attach(DeviceState *dev, const DglApbhEndpointOps *ops,
                     void *opaque)
{
    DglImx6Apbh *s = DGL_IMX6_APBH(dev);

    assert(!dev->realized && ops && ops->pio_write && ops->transfer &&
           ops->ready && ops->ended && ops->sense);
    s->endpoint = ops;
    s->endpoint_opaque = opaque;
}

static void apbh_irq(DglImx6Apbh *s)
{
    qemu_set_irq(s->irq, !!(((s->ctrl1 & (s->ctrl1 >> 16)) | s->ctrl2)
                    & APBH_CH_MASK));
}

static void apbh_reset_channel(DglImx6Apbh *s, unsigned index)
{
    unsigned mask = 1u << index;

    s->ch[index] = (ApbhChannel) { 0 };
    s->ctrl1 &= ~mask;
    s->ctrl2 &= ~(mask | (mask << 16));
    if (s->lock_owner == index) {
        s->lock_owner = APBH_CHANNELS;
    }
}

static void apbh_reset(DeviceState *dev)
{
    DglImx6Apbh *s = DGL_IMX6_APBH(dev);

    timer_del(s->timer);
    s->ctrl0 = APBH_CTRL0_RESET;
    s->ctrl1 = 0;
    s->ctrl2 = 0;
    s->freeze = 0;
    s->burst = APBH_BURST_RESET;
    s->cursor = 0;
    s->lock_owner = APBH_CHANNELS;
    memset(s->ch, 0, sizeof(s->ch));
    apbh_irq(s);
}

static bool apbh_ram(uint32_t address, size_t len, bool write)
{
    MemoryRegionSection section;
    bool valid;

    if (len > (UINT64_C(1) << 32) - address) {
        return false;
    }
    section = memory_region_find(get_system_memory(), address, len);
    if (!section.mr) {
        return false;
    }
    valid = section.offset_within_address_space == address &&
            int128_ge(section.size, int128_make64(len)) &&
            memory_region_is_ram(section.mr) &&
            !memory_region_is_ram_device(section.mr) &&
            (!write || !section.readonly);
    memory_region_unref(section.mr);
    return valid;
}

static bool apbh_fetch_words(uint32_t address, uint32_t *words, size_t count)
{
    size_t size = count * sizeof(*words);

    if ((address & 3) || !apbh_ram(address, size, false) ||
        address_space_read(&address_space_memory, address, MEMTXATTRS_UNSPECIFIED,
                           words, size) != MEMTX_OK) {
        return false;
    }
    for (size_t i = 0; i < count; i++) {
        words[i] = le32_to_cpu(words[i]);
    }
    return true;
}

static ApbhResult apbh_fetch(DglImx6Apbh *s, unsigned index)
{
    ApbhChannel *c = &s->ch[index];
    uint32_t header[3], pio[15];
    unsigned count;

    c->current = c->next;
    if (!apbh_fetch_words(c->current, header, G_N_ELEMENTS(header))) {
        return APBH_BUS_ERROR;
    }
    c->next = header[0];
    c->command = header[1];
    c->buffer = header[2];
    if (c->command & CMD_LOCK) {
        s->lock_owner = index;
    }
    count = (c->command >> 12) & 0xf;
    if (count && (c->current > UINT32_MAX - sizeof(header) ||
                  !apbh_fetch_words(c->current + sizeof(header), pio, count))) {
        return APBH_BUS_ERROR;
    }
    for (unsigned i = 0; i < count; i++) {
        if (!s->endpoint || !s->endpoint->pio_write(s->endpoint_opaque, index,
                                                    i, pio[i])) {
            return APBH_TERMINATED;
        }
    }
    return APBH_OK;
}

static ApbhResult apbh_transfer(DglImx6Apbh *s, unsigned index)
{
    ApbhChannel *c = &s->ch[index];
    bool to_ram = (c->command & 3) == CMD_WRITE_RAM;
    size_t count = c->command >> 16;
    g_autofree uint8_t *data = NULL;

    if (!count) {
        count = 65536;
    }
    if (!apbh_ram(c->buffer, count, to_ram)) {
        return APBH_BUS_ERROR;
    }
    if (!s->endpoint) {
        return APBH_TERMINATED;
    }
    data = g_malloc(count);
    if (!to_ram && address_space_read(&address_space_memory, c->buffer,
                                      MEMTXATTRS_UNSPECIFIED, data, count)) {
        return APBH_BUS_ERROR;
    }
    if (!s->endpoint->transfer(s->endpoint_opaque, index, to_ram, data, count)) {
        return APBH_TERMINATED;
    }
    if (to_ram && address_space_write(&address_space_memory, c->buffer,
                                      MEMTXATTRS_UNSPECIFIED, data, count)) {
        return APBH_BUS_ERROR;
    }
    return APBH_OK;
}

static void apbh_finish(DglImx6Apbh *s, unsigned index, ApbhResult result)
{
    ApbhChannel *c = &s->ch[index];
    unsigned bit = 1u << index;
    unsigned command = c->command & 3;

    c->phase = APBH_FETCH;
    if (result != APBH_OK) {
        s->ctrl2 &= ~(bit << 16);
        s->ctrl2 |= bit;
        if (result == APBH_BUS_ERROR) {
            s->ctrl2 |= bit << 16;
        }
        if (result == APBH_BUS_ERROR || (c->command & CMD_HALT)) {
            c->halted = true;
            if (s->lock_owner == index) {
                s->lock_owner = APBH_CHANNELS;
            }
            apbh_irq(s);
            return;
        }
    }

    if (command == CMD_SENSE && s->endpoint &&
        s->endpoint->sense(s->endpoint_opaque, index)) {
        c->next = c->buffer;
    }
    if ((c->command & CMD_DEC_SEMA) && c->sema) {
        c->sema--;
    }
    if (c->command & CMD_IRQ) {
        s->ctrl1 |= bit;
    }
    if (command != CMD_SENSE && !(c->command & CMD_CHAIN)) {
        c->halted = true;
    }
    if (s->lock_owner == index && (!(c->command & CMD_LOCK) || c->halted)) {
        s->lock_owner = APBH_CHANNELS;
    }
    apbh_irq(s);
}

static void apbh_step(DglImx6Apbh *s, unsigned index)
{
    ApbhChannel *c = &s->ch[index];
    ApbhResult result = APBH_OK;

    if (c->phase == APBH_FETCH) {
        result = apbh_fetch(s, index);
        c->phase = APBH_WAIT_READY;
    }
    if (c->phase == APBH_WAIT_READY && result == APBH_OK) {
        unsigned command = c->command & 3;

        if ((c->command & (CMD_WAIT_READY | CMD_WAIT_END) ||
             command == CMD_SENSE) && !s->endpoint) {
            result = APBH_TERMINATED;
        } else if ((c->command & CMD_WAIT_READY) &&
                   !s->endpoint->ready(s->endpoint_opaque, index)) {
            return;
        } else if (command == CMD_WRITE_RAM || command == CMD_READ_RAM) {
            result = apbh_transfer(s, index);
        }
        c->phase = APBH_WAIT_END;
    }
    if (result == APBH_OK && (c->command & CMD_WAIT_END)) {
        if (!s->endpoint) {
            result = APBH_TERMINATED;
        } else if (!s->endpoint->ended(s->endpoint_opaque, index)) {
            return;
        }
    }
    apbh_finish(s, index, result);
}

static int apbh_next_channel(DglImx6Apbh *s)
{
    if (s->ctrl0 & (APBH_SFTRST | APBH_CLKGATE)) {
        return -1;
    }
    for (unsigned i = 0; i < APBH_CHANNELS; i++) {
        unsigned index = (s->cursor + i) % APBH_CHANNELS;
        ApbhChannel *c = &s->ch[index];

        if ((s->lock_owner == APBH_CHANNELS || s->lock_owner == index) &&
            !((s->ctrl0 | s->freeze) & (1u << index)) && !c->halted &&
            (c->sema || c->phase != APBH_FETCH)) {
            return index;
        }
    }
    return -1;
}

static void apbh_schedule(DglImx6Apbh *s)
{
    if (apbh_next_channel(s) < 0) {
        timer_del(s->timer);
    } else if (!timer_pending(s->timer)) {
        timer_mod(s->timer, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + APBH_STEP_NS);
    }
}

static void apbh_tick(void *opaque)
{
    DglImx6Apbh *s = opaque;
    int index = apbh_next_channel(s);

    if (index >= 0) {
        apbh_step(s, index);
        s->cursor = (index + 1) % APBH_CHANNELS;
    }
    apbh_schedule(s);
}

static uint32_t apbh_alias_write(hwaddr offset, uint32_t prev, uint32_t value)
{
    switch (offset & 0xf) {
    case 4:
        return prev | value;
    case 8:
        return prev & ~value;
    case 12:
        return prev ^ value;
    default:
        return value;
    }
}

static ApbhChannel *apbh_channel(DglImx6Apbh *s, hwaddr *offset)
{
    hwaddr relative = *offset - APBH_CH_BASE;
    unsigned index = relative / APBH_CH_STRIDE;

    *offset = relative % APBH_CH_STRIDE;
    return &s->ch[index];
}

static uint64_t apbh_read(void *opaque, hwaddr offset, unsigned size)
{
    DglImx6Apbh *s = opaque;

    if (offset >= APBH_CH_BASE &&
        offset < APBH_CH_BASE + APBH_CHANNELS * APBH_CH_STRIDE) {
        ApbhChannel *c = apbh_channel(s, &offset);

        switch (offset) {
        case 0x00: return c->current;
        case 0x10: return c->next;
        case 0x20: return c->command;
        case 0x30: return c->buffer;
        case 0x40: return (uint32_t)c->sema << 16;
        case 0x50: return 0x00a00000;
        default: return 0;
        }
    }
    switch (offset & ~0xf) {
    case 0x000: return s->ctrl0;
    case 0x010: return s->ctrl1;
    case 0x020: return s->ctrl2;
    case 0x030: return s->freeze;
    case 0x050: return offset == 0x050 ? s->burst : 0;
    case 0x800: return offset == 0x800 ? 0x03010000 : 0;
    default: return 0;
    }
}

static void apbh_write(void *opaque, hwaddr offset, uint64_t value, unsigned size)
{
    DglImx6Apbh *s = opaque;
    uint32_t previous;

    if (offset >= APBH_CH_BASE &&
        offset < APBH_CH_BASE + APBH_CHANNELS * APBH_CH_STRIDE) {
        ApbhChannel *c = apbh_channel(s, &offset);

        switch (offset) {
        case 0x00:
            c->current = value;
            break;
        case 0x10:
            c->next = value;
            c->halted = false;
            break;
        case 0x20:
            c->command = value;
            break;
        case 0x30:
            c->buffer = value;
            break;
        case 0x40:
            c->sema += value & 0xff;
            break;
        }
        apbh_schedule(s);
        return;
    }
    switch (offset & ~0xf) {
    case 0x000:
        previous = s->ctrl0;
        s->ctrl0 = apbh_alias_write(offset, previous, value & APBH_CTRL0_MASK);
        if (!(previous & APBH_SFTRST) && (s->ctrl0 & APBH_SFTRST)) {
            apbh_reset(DEVICE(s));
        }
        break;
    case 0x010:
        s->ctrl1 = apbh_alias_write(offset, s->ctrl1, value & APBH_STATUS_MASK);
        break;
    case 0x020:
        previous = apbh_alias_write(offset, s->ctrl2, value & APBH_CH_MASK);
        s->ctrl2 = (previous & APBH_CH_MASK) |
                   (s->ctrl2 & ((previous & APBH_CH_MASK) << 16));
        break;
    case 0x030:
        previous = apbh_alias_write(offset, s->freeze, value & APBH_STATUS_MASK);
        s->freeze = previous & APBH_CH_MASK;
        for (unsigned i = 0; i < APBH_CHANNELS; i++) {
            if (previous & (1u << (16 + i))) {
                apbh_reset_channel(s, i);
            }
        }
        break;
    case 0x050:
        if (offset == 0x050) {
            s->burst = value & 0x00ffffff;
        }
        break;
    default:
        qemu_log_mask(LOG_UNIMP, "imx6-apbh: unimplemented write at 0x%" HWADDR_PRIx
                      "\n", offset);
        break;
    }
    apbh_irq(s);
    apbh_schedule(s);
}

static const MemoryRegionOps apbh_ops = {
    .read = apbh_read,
    .write = apbh_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 4, .max_access_size = 4 },
    .impl = { .min_access_size = 4, .max_access_size = 4 },
};

static int apbh_post_load(void *opaque, int version)
{
    DglImx6Apbh *s = opaque;

    if (s->cursor >= APBH_CHANNELS || s->lock_owner > APBH_CHANNELS) {
        return -EINVAL;
    }
    for (unsigned i = 0; i < APBH_CHANNELS; i++) {
        if (s->ch[i].phase > APBH_WAIT_END) {
            return -EINVAL;
        }
    }
    apbh_irq(s);
    return 0;
}

static const VMStateDescription apbh_channel_vmstate = {
    .name = "imx6-apbh-channel",
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32(current, ApbhChannel),
        VMSTATE_UINT32(next, ApbhChannel),
        VMSTATE_UINT32(command, ApbhChannel),
        VMSTATE_UINT32(buffer, ApbhChannel),
        VMSTATE_UINT8(sema, ApbhChannel),
        VMSTATE_UINT8(phase, ApbhChannel),
        VMSTATE_BOOL(halted, ApbhChannel),
        VMSTATE_END_OF_LIST()
    },
};

static const VMStateDescription apbh_vmstate = {
    .name = TYPE_DGL_IMX6_APBH,
    .version_id = 2,
    .minimum_version_id = 1,
    .post_load = apbh_post_load,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32(ctrl0, DglImx6Apbh),
        VMSTATE_UINT32(ctrl1, DglImx6Apbh),
        VMSTATE_UINT32_V(ctrl2, DglImx6Apbh, 2),
        VMSTATE_UINT32_V(freeze, DglImx6Apbh, 2),
        VMSTATE_UINT32_V(burst, DglImx6Apbh, 2),
        VMSTATE_UINT8_V(cursor, DglImx6Apbh, 2),
        VMSTATE_UINT8_V(lock_owner, DglImx6Apbh, 2),
        VMSTATE_STRUCT_ARRAY(ch, DglImx6Apbh, APBH_CHANNELS, 2,
                             apbh_channel_vmstate, ApbhChannel),
        VMSTATE_TIMER_PTR_V(timer, DglImx6Apbh, 2),
        VMSTATE_END_OF_LIST()
    },
};

static void apbh_init(Object *obj)
{
    DglImx6Apbh *s = DGL_IMX6_APBH(obj);
    SysBusDevice *bus = SYS_BUS_DEVICE(obj);

    memory_region_init_io(&s->mmio, obj, &apbh_ops, s, TYPE_DGL_IMX6_APBH,
                          0x2000);
    sysbus_init_mmio(bus, &s->mmio);
    sysbus_init_irq(bus, &s->irq);
    s->timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, apbh_tick, s);
}

static void apbh_finalize(Object *obj)
{
    DglImx6Apbh *s = DGL_IMX6_APBH(obj);

    timer_free(s->timer);
}

static void apbh_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);

    dc->desc = "i.MX6Q APBH DMA";
    dc->user_creatable = false;
    dc->vmsd = &apbh_vmstate;
    device_class_set_legacy_reset(dc, apbh_reset);
}

static const TypeInfo apbh_type = {
    .name = TYPE_DGL_IMX6_APBH,
    .parent = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(DglImx6Apbh),
    .instance_init = apbh_init,
    .instance_finalize = apbh_finalize,
    .class_init = apbh_class_init,
};

static void apbh_register_types(void)
{
    type_register_static(&apbh_type);
}

type_init(apbh_register_types)
