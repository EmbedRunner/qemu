/* i.MX6Q IOMUXC boot pin configuration. SPDX-License-Identifier: GPL-2.0-or-later */
#include "qemu/osdep.h"
#include "hw/core/sysbus.h"
#include "hw/core/irq.h"
#include "migration/vmstate.h"
#include "dgl-node.h"
#include "hw/core/cpu.h"
#include "qemu/error-report.h"

#define TYPE_DGL_IMX6_PINCTRL "dgl-imx6-pinctrl"
OBJECT_DECLARE_SIMPLE_TYPE(DglImx6Pinctrl, DGL_IMX6_PINCTRL)

#define PINCTRL_FIRST 0x03c
#define PINCTRL_END   0x950
#define PINCTRL_WORDS ((PINCTRL_END - PINCTRL_FIRST) / sizeof(uint32_t))

typedef struct PinctrlRange {
    uint16_t first;
    uint16_t last;
    uint32_t reset;
    uint32_t mask;
} PinctrlRange;

/* Group adjacent registers with the same reset and mask (IMX6DQRM §36.4). */
static const PinctrlRange pinctrl_ranges[] = {
    /* Undocumented input-select field used by the supplied DTB. */
    { PINCTRL_FIRST, PINCTRL_FIRST, 0, 0x3f },
    /* Pad Mux */
    { 0x04c, 0x084, 0x00000005, 0x00000017 },
    { 0x088, 0x088, 0x00000000, 0x00000017 },
    { 0x08c, 0x0d0, 0x00000005, 0x00000017 },
    { 0x0d4, 0x158, 0x00000000, 0x00000017 },
    { 0x15c, 0x35c, 0x00000005, 0x00000017 },
    /* Pad Control */
    { 0x360, 0x368, 0x0001b0b0, 0x0001f8f9 },
    { 0x36c, 0x36c, 0x00013030, 0x000df038 },
    { 0x370, 0x37c, 0x0001b030, 0x000df038 },
    { 0x380, 0x380, 0x00013030, 0x000df038 },
    { 0x384, 0x384, 0x0001b030, 0x000df038 },
    { 0x388, 0x388, 0x00013030, 0x000df038 },
    { 0x38c, 0x394, 0x0001b030, 0x000df038 },
    { 0x398, 0x398, 0x00013030, 0x000df038 },
    { 0x39c, 0x39c, 0x0000b0b1, 0x0001f8f9 },
    { 0x3a0, 0x3e4, 0x0001b0b0, 0x0001f8f9 },
    { 0x3e8, 0x464, 0x0000b0b1, 0x0001f8f9 },
    { 0x468, 0x468, 0x0000b060, 0x0001f8f9 },
    { 0x46c, 0x46c, 0x0000b0b1, 0x0001f8f9 },
    { 0x470, 0x508, 0x0001b0b0, 0x0001f8f9 },
    /* DDR pads: 36.4.319–365; reserved fields retain reset values. */
    { 0x50c, 0x50c, 0x00002030, 0x000ff738 },
    { 0x510, 0x514, 0x00008030, 0x000f0738 },
    { 0x518, 0x51c, 0x00002030, 0x000ff738 },
    { 0x520, 0x520, 0x00008030, 0x000f0738 },
    { 0x524, 0x524, 0x00002030, 0x000ff738 },
    { 0x528, 0x528, 0x00008030, 0x000f0738 },
    { 0x52c, 0x568, 0x00008000, 0x000f0738 },
    { 0x56c, 0x56c, 0x00008030, 0x000f0738 },
    { 0x570, 0x574, 0x00008000, 0x000f0738 },
    { 0x578, 0x578, 0x00008030, 0x000f0738 },
    { 0x57c, 0x57c, 0x00083030, 0x000f0738 },
    { 0x580, 0x584, 0x00008000, 0x000f0738 },
    { 0x588, 0x588, 0x00008030, 0x000f0738 },
    { 0x58c, 0x58c, 0x0000b000, 0x000f0738 },
    { 0x590, 0x590, 0x00003000, 0x000f0738 },
    { 0x594, 0x594, 0x00008030, 0x000f0738 },
    { 0x598, 0x598, 0x00003000, 0x000f0738 },
    { 0x59c, 0x5a0, 0x00003030, 0x000f0738 },
    { 0x5a4, 0x5a4, 0x00008000, 0x000f0738 },
    { 0x5a8, 0x5a8, 0x00002030, 0x000ff738 },
    { 0x5ac, 0x5ac, 0x00008030, 0x000f0738 },
    { 0x5b0, 0x5b0, 0x00002030, 0x000ff738 },
    { 0x5b4, 0x5b4, 0x00008030, 0x000f0738 },
    { 0x5b8, 0x5b8, 0x00002030, 0x000ff738 },
    { 0x5bc, 0x5bc, 0x00008030, 0x000f0738 },
    { 0x5c0, 0x5c0, 0x00002030, 0x000ff738 },
    { 0x5c4, 0x5c4, 0x00008030, 0x000f0738 },
    { 0x5c8, 0x674, 0x0001b0b0, 0x0001f8f9 },
    { 0x678, 0x678, 0x00007060, 0x0001f8f9 },
    { 0x67c, 0x67c, 0x0000b060, 0x0001f8f9 },
    { 0x680, 0x688, 0x00007060, 0x0001f8f9 },
    { 0x68c, 0x68c, 0x000090b1, 0x0001f8f9 },
    { 0x690, 0x744, 0x0001b0b0, 0x0001f8f9 },
    /* Pad group configuration (36.4.462–487), no electrical side effects. */
    { 0x748, 0x748, 0x00000030, 0x00000038 },
    { 0x74c, 0x74c, 0x00000030, 0x00000038 },
    { 0x750, 0x750, 0x00000000, 0x00020000 },
    { 0x754, 0x754, 0x00000000, 0x00000700 },
    { 0x758, 0x758, 0x00001000, 0x00001000 },
    { 0x75c, 0x75c, 0x00000000, 0x00000700 },
    { 0x760, 0x760, 0x00000000, 0x00000700 },
    { 0x764, 0x764, 0x00000000, 0x00000700 },
    { 0x768, 0x768, 0x00002000, 0x00002000 },
    { 0x76c, 0x76c, 0x00000000, 0x00000700 },
    { 0x770, 0x770, 0x00000000, 0x00010000 },
    { 0x774, 0x774, 0x00000000, 0x00020000 },
    { 0x778, 0x778, 0x00000000, 0x00000700 },
    { 0x77c, 0x77c, 0x00000000, 0x00000700 },
    { 0x780, 0x780, 0x00000000, 0x00000700 },
    { 0x784, 0x784, 0x00000030, 0x00000038 },
    { 0x788, 0x788, 0x00000030, 0x00000038 },
    { 0x78c, 0x78c, 0x00000030, 0x00000038 },
    { 0x790, 0x790, 0x00080000, 0x000c0000 },
    { 0x794, 0x794, 0x00000030, 0x00000038 },
    { 0x798, 0x798, 0x00080000, 0x000c0000 },
    { 0x79c, 0x79c, 0x00000030, 0x00000038 },
    { 0x7a0, 0x7a0, 0x00000030, 0x00000038 },
    { 0x7a4, 0x7a4, 0x00000030, 0x00000038 },
    { 0x7a8, 0x7a8, 0x00000030, 0x00000038 },
    { 0x7ac, 0x7ac, 0x00000000, 0x00000700 },
    /* Select Input */
    { 0x7b0, 0x7b0, 0x00000000, 0x00000003 },
    { 0x7b4, 0x7e0, 0x00000000, 0x00000001 },
    { 0x7e4, 0x7e4, 0x00000000, 0x00000003 },
    { 0x7e8, 0x7e8, 0x00000000, 0x00000001 },
    { 0x7f0, 0x7f0, 0x00000000, 0x00000001 },
    { 0x7f4, 0x804, 0x00000000, 0x00000003 },
    { 0x808, 0x80c, 0x00000000, 0x00000001 },
    { 0x810, 0x81c, 0x00000000, 0x00000003 },
    { 0x820, 0x8a4, 0x00000000, 0x00000001 },
    { 0x8a8, 0x8ac, 0x00000000, 0x00000003 },
    { 0x8b0, 0x8e4, 0x00000000, 0x00000001 },
    { 0x8e8, 0x8fc, 0x00000000, 0x00000003 },
    { 0x900, 0x910, 0x00000000, 0x00000001 },
    { 0x914, 0x914, 0x00000000, 0x00000003 },
    { 0x918, 0x918, 0x00000000, 0x00000001 },
    { 0x91c, 0x920, 0x00000000, 0x00000003 },
    { 0x924, 0x92c, 0x00000000, 0x00000007 },
    { 0x930, 0x930, 0x00000000, 0x00000003 },
    { 0x934, 0x934, 0x00000000, 0x00000001 },
    { 0x938, 0x940, 0x00000000, 0x00000003 },
    { 0x944, 0x94c, 0x00000000, 0x00000001 },
};

typedef struct DglEnginePad {
    uint32_t mux, control, select, alt, daisy;
    bool pull_up, pull_down;
} DglEnginePad;

struct DglPadRoute {
    DglImx6Pinctrl *controller;
    DglNodeMachineState *machine;
    uint32_t crossing;
    DglEnginePad pads[2];
    bool i2c;
    DeviceState *bridge;
};

void dgl_imx6_attach_bridge(DglPadRoute *route, DeviceState *bridge)
{
    route->bridge = bridge;
}

struct DglImx6Pinctrl {
    SysBusDevice parent_obj;
    DglPadRoute route[5]; /* I2C1, I2C2, UART1, UART4, UART5 */
    unsigned nroute;
    MemoryRegion mmio;
    uint32_t reg[PINCTRL_WORDS];
    bool enet_irq;
    qemu_irq gpio6;
};

/*
 * The IOMUXC and transfer callbacks run under the BQL. Read the actual
 * registers, including the reset/migration state, for every direction. A
 * remux followed by a remux back between bus bytes must still break I2C.
 */
static bool pad_live(DglPadRoute *route, unsigned index)
{
    DglEnginePad *p = &route->pads[index];
    DglImx6Pinctrl *s = route->controller;
    uint32_t mux, ctl;
    bool internal_pull, up;

    if (!p->mux) {
        return false;
    }
    mux = s->reg[(p->mux - PINCTRL_FIRST) / 4];
    ctl = s->reg[(p->control - PINCTRL_FIRST) / 4];
    if ((mux & 7) != p->alt ||
        (p->select && s->reg[(p->select - PINCTRL_FIRST) / 4] != p->daisy)) {
        return false;
    }
    if (!route->i2c && index == 1) {
        return true; /* UART RX does not require the output driver. */
    }
    if (!(ctl & (7 << 3))) {
        return false; /* DSE = high impedance */
    }

    /* IMX6DQRM §36.4: PKE, PUE, PUS, ODE. Ignore the keeper as a pull. */
    internal_pull = (ctl & (3 << 12)) == (3 << 12);
    up = (ctl & (3 << 14)) != 0;
    if (route->i2c) {
        if (!(mux & BIT(4)) || !(ctl & BIT(11))) {
            return false; /* SION and open-drain are both required. */
        }
    } else if (!(ctl & BIT(11))) {
        return true; /* push-pull UART TX */
    }
    return !p->pull_down && !(internal_pull && !up) &&
           (p->pull_up || (internal_pull && up));
}

bool dgl_i2c_pads_live(DglPadRoute *route)
{
    return !route || (pad_live(route, 0) && pad_live(route, 1));
}

bool dgl_uart_pad_live(void *opaque, bool rx)
{
    return pad_live(opaque, rx ? 1 : 0);
}

static void pad_apply(void *opaque, const DglEvent *ev)
{
    dgl_node_apply(opaque, ev);
}

/* Version 4 reserves the two high bits of the UART frame's crossing ID.
 * Only actual TX data (00) is eligible for routing. The other three
 * events report the outcome after the UART and its pads checked the byte.
 */
void dgl_uart_pad_event(void *opaque, bool rx, bool delivered,
                        const uint8_t *bytes, size_t count)
{
    DglPadRoute *route = opaque;
    DglNodeMachineState *s = route->machine;
    uint32_t cpu = current_cpu ? current_cpu->cpu_index : 0;
    uint32_t id = route->crossing | (rx ? BIT(31) : 0) |
                  (delivered ? 0 : BIT(30));

    if (s->link && dgl_link_uart_tx(s->link, cpu, id, bytes, count,
                                     qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL),
                                     pad_apply, s) != DGL_OK) {
        warn_report_once("dgl-node: UART pad observation failed");
    }
}

DglPadRoute *dgl_imx6_pads(DglNodeMachineState *machine, DeviceState *dev,
                           QDict *crossing, bool i2c)
{
    DglImx6Pinctrl *s = DGL_IMX6_PINCTRL(dev);
    const QListEntry *e;
    DglPadRoute *route;
    const char *name = dgl_desc_str(crossing, "slot", "crossing");

    if (!qdict_haskey(crossing, "pads")) {
        return NULL; /* synthetic controller test */
    }
    if (s->nroute == G_N_ELEMENTS(s->route)) {
        dgl_desc_fail("imx6q: too many physical routes");
    }
    route = &s->route[s->nroute++];
    route->machine = machine;
    route->crossing = dgl_desc_u32(crossing, "id", name);
    if (route->crossing >= BIT(30)) {
        dgl_desc_fail("imx6q: invalid physical crossing ID for %s", name);
    }
    route->controller = s;
    route->i2c = i2c;
    QLIST_FOREACH_ENTRY(dgl_desc_list(crossing, "pads", name), e) {
        QDict *d = dgl_desc_entry(e, name);
        const char *line = dgl_desc_str(d, "line", name);
        const char *pull = dgl_desc_str(d, "pull", name);
        unsigned i = !strcmp(line, i2c ? "scl" : "tx") ? 0 :
                     !strcmp(line, i2c ? "sda" : "rx") ? 1 : 2;
        DglEnginePad p = {
            .mux = dgl_desc_u32(d, "mux", name),
            .control = dgl_desc_u32(d, "control", name),
            .select = dgl_desc_u32(d, "select", name),
            .alt = dgl_desc_u32(d, "alt", name),
            .daisy = dgl_desc_u32(d, "daisy", name),
            .pull_up = !strcmp(pull, "up"),
            .pull_down = !strcmp(pull, "down"),
        };

        if (i > 1 || route->pads[i].mux || p.alt > 7 || p.daisy > 3 ||
            ((p.mux | p.control | p.select) & 3) ||
            p.mux < 0x04c || p.mux > 0x35c ||
            p.control < 0x360 || p.control > 0x744 ||
            ((i2c || i == 1) ? (p.select < 0x7b0 || p.select >= PINCTRL_END)
                             : p.select != 0) ||
            (!p.pull_up && !p.pull_down && strcmp(pull, "none"))) {
            dgl_desc_fail("imx6q: invalid %s pad on %s", line, name);
        }
        route->pads[i] = p;
    }
    if ((!route->pads[0].mux && !route->pads[1].mux) ||
        (i2c && (!route->pads[0].mux || !route->pads[1].mux))) {
        dgl_desc_fail("imx6q: missing physical pads on %s", name);
    }
    return route;
}

static void pinctrl_check_routes(DglImx6Pinctrl *s)
{
    for (unsigned i = 0; i < s->nroute; i++) {
        DglPadRoute *route = &s->route[i];

        if (route->bridge && !dgl_i2c_pads_live(route)) {
            dgl_i2c_disconnect(route->bridge);
        }
    }
}

/* IMX6DQRM GPIO6 ALT1 + SION; ERR006687 ENET wake-up workaround. */
static void pinctrl_enet_update(DglImx6Pinctrl *s)
{
    qemu_set_irq(s->gpio6, s->enet_irq &&
                 (s->reg[(0x230 - PINCTRL_FIRST) / 4] & 0x17) == 0x11);
}

static void pinctrl_enet_irq(void *opaque, int n, int level)
{
    DglImx6Pinctrl *s = opaque;
    s->enet_irq = level;
    pinctrl_enet_update(s);
}

static int pinctrl_post_load(void *opaque, int version)
{
    pinctrl_enet_update(opaque);
    return 0;
}

static const PinctrlRange *pinctrl_range(hwaddr offset)
{
    hwaddr addr = offset + PINCTRL_FIRST;

    for (unsigned i = 0; i < G_N_ELEMENTS(pinctrl_ranges); i++) {
        const PinctrlRange *range = &pinctrl_ranges[i];

        if (addr < range->first) {
            break;
        }
        if (addr <= range->last) {
            return range;
        }
    }
    return NULL;
}

static MemTxResult pinctrl_read(void *opaque, hwaddr offset, uint64_t *value,
                                unsigned size, MemTxAttrs attrs)
{
    DglImx6Pinctrl *s = opaque;

    if (!pinctrl_range(offset)) {
        *value = 0;
        return MEMTX_DECODE_ERROR;
    }
    *value = s->reg[offset / 4];
    return MEMTX_OK;
}

static MemTxResult pinctrl_write(void *opaque, hwaddr offset, uint64_t value,
                                 unsigned size, MemTxAttrs attrs)
{
    DglImx6Pinctrl *s = opaque;
    const PinctrlRange *range = pinctrl_range(offset);

    if (!range) {
        return MEMTX_DECODE_ERROR;
    }
    s->reg[offset / 4] = (range->reset & ~range->mask) | (value & range->mask);
    pinctrl_enet_update(s);
    pinctrl_check_routes(s);
    return MEMTX_OK;
}

static const MemoryRegionOps pinctrl_ops = {
    .read_with_attrs = pinctrl_read,
    .write_with_attrs = pinctrl_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 4, .max_access_size = 4 },
    .impl = { .min_access_size = 4, .max_access_size = 4 },
};

static void pinctrl_reset(DeviceState *dev)
{
    DglImx6Pinctrl *s = DGL_IMX6_PINCTRL(dev);

    for (unsigned i = 0; i < G_N_ELEMENTS(pinctrl_ranges); i++) {
        const PinctrlRange *range = &pinctrl_ranges[i];

        for (unsigned addr = range->first; addr <= range->last; addr += 4) {
            s->reg[(addr - PINCTRL_FIRST) / 4] = range->reset;
        }
    }
    s->enet_irq = false;
    pinctrl_check_routes(s);
    pinctrl_enet_update(s);
}

static const VMStateDescription pinctrl_vmstate = {
    .name = TYPE_DGL_IMX6_PINCTRL,
    .version_id = 2,
    .post_load = pinctrl_post_load,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32_ARRAY(reg, DglImx6Pinctrl, PINCTRL_WORDS),
        VMSTATE_BOOL_V(enet_irq, DglImx6Pinctrl, 2),
        VMSTATE_END_OF_LIST()
    },
};

static void pinctrl_init(Object *obj)
{
    DglImx6Pinctrl *s = DGL_IMX6_PINCTRL(obj);

    qdev_init_gpio_in_named(DEVICE(obj), pinctrl_enet_irq, "enet-irq", 1);
    qdev_init_gpio_out_named(DEVICE(obj), &s->gpio6, "gpio6", 1);
    memory_region_init_io(&s->mmio, obj, &pinctrl_ops, s, TYPE_DGL_IMX6_PINCTRL,
                          sizeof(s->reg));
    sysbus_init_mmio(SYS_BUS_DEVICE(obj), &s->mmio);
}

static void pinctrl_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);

    dc->desc = "i.MX6Q IOMUXC boot pin configuration";
    dc->user_creatable = false;
    dc->vmsd = &pinctrl_vmstate;
    device_class_set_legacy_reset(dc, pinctrl_reset);
}

static const TypeInfo pinctrl_type = {
    .name = TYPE_DGL_IMX6_PINCTRL,
    .parent = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(DglImx6Pinctrl),
    .instance_init = pinctrl_init,
    .class_init = pinctrl_class_init,
};

static void pinctrl_register_types(void)
{
    type_register_static(&pinctrl_type);
}

type_init(pinctrl_register_types)
