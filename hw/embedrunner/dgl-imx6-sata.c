/* i.MX6Q SATA adaptation of QEMU's AHCI controller.
 * Register references: IMX6DQRM Rev. 4, §§36.4.14, 53.7 and 54.5–54.7.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qemu/bswap.h"
#include "qapi/error.h"
#include "qemu/log.h"
#include "qemu/module.h"
#include "qemu/timer.h"
#include "hw/core/irq.h"
#include "hw/core/qdev-properties.h"
#include "hw/ide/ahci-sysbus.h"
#include "migration/vmstate.h"

#define TYPE_DGL_IMX6_SATA "dgl-imx6-sata"
OBJECT_DECLARE_SIMPLE_TYPE(DglImx6Sata, DGL_IMX6_SATA)

#define SATA_WINDOW 0x4000
#define SATA_DDR_BASE 0x10000000
#define GPR13_RESET 0x059124c4
#define GPR13_REF_ENABLE (1U << 1)
#define GPR13_SPEED (1U << 15)

#define PHY_CAP_ADDR (1U << 16)
#define PHY_CAP_DATA (1U << 17)
#define PHY_WRITE (1U << 18)
#define PHY_READ (1U << 19)
#define PHY_PDDQ (1U << 20)
#define PHY_REQUESTS (PHY_CAP_ADDR | PHY_CAP_DATA | PHY_WRITE | PHY_READ)
#define PHY_ACK (1U << 18)
#define PHY_RESET_ADDR 0x7f3f
#define PHY_OUT_STAT 0x2003
#define PHY_RX_PLL_STATE (1U << 1)
#define CMD_ST (1U << 0)
#define CMD_FRE (1U << 4)
#define CMD_FR (1U << 14)
#define CMD_CR (1U << 15)
#define CMD_RUNNING (CMD_ST | CMD_FRE | CMD_FR | CMD_CR)
#define IS_HBFS (1U << 29)
#define IS_IFS (1U << 27)
#define IS_OFS (1U << 24)
#define IS_PRCS (1U << 22)
#define SERR_INTERNAL (1U << 11)
#define SERR_COMM (1U << 9)
#define SERR_PHY_CHANGE (1U << 16)

/* Functional delay for the virtual PHY. Analog PLL timing is not modeled. */
#define PLL_LOCK_NS 100000

struct DglImx6Sata {
    SysBusDevice parent_obj;
    SysbusAHCIState core;
    MemoryRegion regs;
    MemoryRegion gpr;
    MemoryRegion dma;
    MemoryRegion dma_ram;
    MemoryRegion *ram;
    AddressSpace dma_as;
    QEMUTimer *pll_timer;
    uint32_t gpr13;
    uint32_t timer1ms;
    uint32_t dmacr;
    uint32_t phycr;
    uint16_t cr_addr;
    uint16_t cr_data;
    uint16_t cr_out;
    bool ack;
    bool pll_locked;
    bool fail_phy;
    bool dma_initialized;
    uint64_t test_link_loss_lba;
    bool test_link_loss_fired;
};

static uint32_t ahci_read_word(DglImx6Sata *s, hwaddr off);

static void link_lost(DglImx6Sata *s, uint32_t issued)
{
    bool active = issued || ahci_read_word(s, 0x138);

    ahci_port_error(&s->core.ahci, 0, issued,
                    IS_PRCS | (active ? IS_IFS : 0),
                    SERR_PHY_CHANGE | SERR_COMM, active);
}

static bool reference_enabled(const DglImx6Sata *s)
{
    return (s->gpr13 & GPR13_REF_ENABLE) && !(s->phycr & PHY_PDDQ);
}

static void pll_complete(void *opaque)
{
    DglImx6Sata *s = opaque;

    s->pll_locked = reference_enabled(s) && !s->fail_phy;
}

static void pll_restart(DglImx6Sata *s)
{
    if (s->pll_locked) {
        link_lost(s, 0);
    }
    s->pll_locked = false;
    timer_del(s->pll_timer);
    if (reference_enabled(s) && !s->fail_phy) {
        timer_mod_ns(s->pll_timer, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL)
                    + PLL_LOCK_NS);
    }
}

static void phy_reset(DglImx6Sata *s)
{
    s->phycr = 0;
    s->cr_addr = 0;
    s->cr_data = 0;
    s->cr_out = 0;
    s->ack = false;
    pll_restart(s);
}

static void phy_write(DglImx6Sata *s, uint32_t value)
{
    bool was_enabled = reference_enabled(s);
    uint32_t old_request = s->phycr & PHY_REQUESTS;
    uint32_t request = value & PHY_REQUESTS;

    s->phycr = value & 0x001fffff;
    if (reference_enabled(s) != was_enabled) {
        pll_restart(s);
    }
    if (!request) {
        s->ack = false;
        return;
    }
    if (old_request || !reference_enabled(s)) {
        return;
    }
    switch (request) {
    case PHY_CAP_ADDR:
        s->cr_addr = value;
        break;
    case PHY_CAP_DATA:
        s->cr_data = value;
        break;
    case PHY_WRITE:
        if (s->cr_addr == PHY_RESET_ADDR && (s->cr_data & 1)) {
            /* §54.6.27: reset clears CR itself, so this write has no ACK. */
            phy_reset(s);
            return;
        }
        if (s->cr_addr != PHY_RESET_ADDR) {
            qemu_log_mask(LOG_UNIMP, "i.MX6 SATA PHY write at CR %#x\n",
                          s->cr_addr);
            return;
        }
        break;
    case PHY_READ:
        if (s->cr_addr != PHY_OUT_STAT) {
            qemu_log_mask(LOG_UNIMP, "i.MX6 SATA PHY read at CR %#x\n",
                          s->cr_addr);
            return;
        }
        s->cr_out = 0xffe0 | (s->pll_locked ? PHY_RX_PLL_STATE : 0);
        break;
    default:
        /* Each phase permits exactly one request line. */
        return;
    }
    s->ack = true;
}

static bool ahci_word(hwaddr off)
{
    switch (off) {
    case 0x00: case 0x04: case 0x08: case 0x0c: case 0x10:
    case 0x100: case 0x108: case 0x110: case 0x114: case 0x118:
    case 0x120: case 0x124: case 0x128: case 0x12c: case 0x130:
    case 0x138:
        return true;
    default:
        return false;
    }
}

static uint32_t ahci_read_word(DglImx6Sata *s, hwaddr off)
{
    uint64_t value = 0;

    memory_region_dispatch_read(&s->core.ahci.mem, off, &value, MO_LEUL,
                                MEMTXATTRS_UNSPECIFIED);
    return value;
}

static void ahci_write_word(DglImx6Sata *s, hwaddr off, uint32_t value)
{
    memory_region_dispatch_write(&s->core.ahci.mem, off, value, MO_LEUL,
                                 MEMTXATTRS_UNSPECIFIED);
}

static bool phy_online(DglImx6Sata *s)
{
    return s->pll_locked && !(ahci_read_word(s, 0x12c) & 0xf) &&
           (ahci_read_word(s, 0x128) & 0xf) == 3;
}

static uint32_t read_word(DglImx6Sata *s, hwaddr off)
{
    switch (off) {
    case 0xe0:
        return s->timer1ms;
    case 0xf8:
        return 0x3330302a;
    case 0x170:
        return s->dmacr;
    case 0x178:
        return s->phycr;
    case 0x17c:
        return s->cr_out | (s->ack ? PHY_ACK : 0);
    case 0x128:
        if (!phy_online(s)) {
            return 0;
        }
        break;
    case 0x124:
        if (!phy_online(s)) {
            return UINT32_MAX;
        }
        break;
    }
    return ahci_word(off) ? ahci_read_word(s, off) : 0;
}

static uint64_t sata_read(void *opaque, hwaddr offset, unsigned size)
{
    DglImx6Sata *s = opaque;

    return read_word(s, offset & ~3) >> ((offset & 3) * 8);
}

static uint32_t merge_write(uint32_t old, hwaddr offset, uint64_t value,
                            unsigned size)
{
    unsigned shift = (offset & 3) * 8;
    uint32_t mask = ((UINT64_C(1) << (size * 8)) - 1) << shift;

    return (old & ~mask) | ((value << shift) & mask);
}

static bool dma_buffer_valid(DglImx6Sata *s, hwaddr address, hwaddr size)
{
    hwaddr ram_size = memory_region_size(s->ram);

    return address >= SATA_DDR_BASE && size <= ram_size &&
           address - SATA_DDR_BASE <= ram_size - size;
}

static const uint8_t *dma_buffer(DglImx6Sata *s, hwaddr address, hwaddr size)
{
    const uint8_t *ram = memory_region_get_ram_ptr(s->ram);

    return dma_buffer_valid(s, address, size)
           ? ram + (address - SATA_DDR_BASE) : NULL;
}

/* AHCI §4: bound the command table and every PRD before the core can DMA. */
static uint32_t command_error(DglImx6Sata *s, unsigned slot)
{
    hwaddr header_addr = (hwaddr)ahci_read_word(s, 0x100) + slot * 32;
    const uint8_t *header = dma_buffer(s, header_addr, 32);
    const uint8_t *table;
    unsigned entries, count, required = 0;
    uint32_t flags, table_addr;
    uint64_t provided = 0;

    if (!header) {
        return IS_HBFS;
    }
    flags = ldl_le_p(header);
    entries = flags >> 16;
    table_addr = ldl_le_p(header + 8);
    if ((flags & 31) != 5 || (table_addr & 127) || ldl_le_p(header + 12)) {
        return IS_HBFS;
    }
    table = dma_buffer(s, table_addr, 128 + entries * 16);
    if (!table) {
        return IS_HBFS;
    }
    if (table[0] != 0x27) {
        return IS_IFS;
    }
    for (unsigned i = 0; i < entries; i++) {
        const uint8_t *prd = table + 128 + i * 16;
        uint32_t data = ldl_le_p(prd);
        uint32_t bytes = (ldl_le_p(prd + 12) & 0x3fffff) + 1;

        if (ldl_le_p(prd + 4) || (data & 1) || (bytes & 1) ||
            !dma_buffer_valid(s, data, bytes)) {
            return IS_HBFS;
        }
        provided += bytes;
    }

    if (table[1] & 0x80) {
        switch (table[2]) {
        case 0xec: /* IDENTIFY DEVICE */
            required = 512;
            break;
        case 0x25: case 0x35: /* READ/WRITE DMA EXT */
            count = lduw_le_p(table + 12);
            required = (count ? count : 65536) * 512;
            break;
        case 0xc8: case 0xca: /* READ/WRITE DMA */
            count = table[12];
            required = (count ? count : 256) * 512;
            break;
        }
    }
    if (required && !provided) {
        return IS_IFS; /* IMX6DQRM 53.7.20: zero PRD byte count. */
    }
    return provided >= required ? 0 : IS_OFS;
}

static MemTxResult sata_write(void *opaque, hwaddr offset, uint64_t value,
                              unsigned size, MemTxAttrs attrs)
{
    DglImx6Sata *s = opaque;
    hwaddr off = offset & ~3;
    bool bit_write = off == 0x08 || off == 0x110 || off == 0x130 ||
                     off == 0x138;
    uint32_t old = size == 4 || bit_write ? 0 : read_word(s, off);
    uint32_t word = merge_write(old, offset, value, size);

    switch (off) {
    case 0x04:
        if (word & 1) {
            s->dmacr = 0x44;
            ahci_write_word(s, off, word);
            qemu_set_irq(s->core.ahci.irq, 0);
            return MEMTX_OK;
        }
        break;
    case 0xe0:
        s->timer1ms = word & 0xfffff;
        return MEMTX_OK;
    case 0x100:
        if (ahci_read_word(s, 0x118) & (CMD_ST | CMD_CR)) {
            return MEMTX_OK;
        }
        word &= ~0x3ff;
        break;
    case 0x108:
        if (ahci_read_word(s, 0x118) & (CMD_FRE | CMD_FR)) {
            return MEMTX_OK;
        }
        word &= ~0xff;
        break;
    case 0x118:
        if ((word & CMD_ST) &&
            !dma_buffer_valid(s, ahci_read_word(s, 0x100), 1024)) {
            qemu_log_mask(LOG_GUEST_ERROR, "i.MX6 SATA CLB outside DDR\n");
            word &= ~CMD_ST;
            ahci_port_error(&s->core.ahci, 0, 0, IS_HBFS,
                            SERR_INTERNAL, false);
        }
        if ((word & CMD_FRE) &&
            !dma_buffer_valid(s, ahci_read_word(s, 0x108), 256)) {
            qemu_log_mask(LOG_GUEST_ERROR, "i.MX6 SATA FIS buffer outside DDR\n");
            word &= ~(CMD_FRE | CMD_ST);
            ahci_port_error(&s->core.ahci, 0, 0, IS_HBFS,
                            SERR_INTERNAL, false);
        }
        break;
    case 0x170:
        if (!(ahci_read_word(s, 0x118) & CMD_ST)) {
            s->dmacr = word & 0xff;
        }
        return MEMTX_OK;
    case 0x12c:
        if ((word & 0xf) == 1) {
            s->dmacr = 0x44;
        }
        break;
    case 0x178:
        if (size == 4) {
            phy_write(s, word);
        }
        return MEMTX_OK;
    case 0x138:
        /* AHCI 3.3.14 forbids CI with ST=0. Ignore that illegal write;
         * never fetch descriptors from an engine which is stopped. */
        if (!(ahci_read_word(s, 0x118) & CMD_ST)) {
            return MEMTX_OK;
        }
        if (word && (!phy_online(s) ||
                     (ahci_read_word(s, 0x118) & CMD_RUNNING) != CMD_RUNNING)) {
            qemu_log_mask(LOG_GUEST_ERROR,
                          "i.MX6 SATA command issued before PHY/engine ready\n");
            ahci_port_error(&s->core.ahci, 0, word, IS_IFS, SERR_COMM, true);
            return MEMTX_OK;
        }
        for (unsigned slot = 0; slot < 32; slot++) {
            uint32_t error = (word & (1U << slot)) ? command_error(s, slot) : 0;

            if (error) {
                qemu_log_mask(LOG_GUEST_ERROR,
                              "i.MX6 SATA invalid DMA for slot %u\n", slot);
                ahci_port_error(&s->core.ahci, 0, word, error,
                                error == IS_HBFS ? SERR_INTERNAL : 0, true);
                return MEMTX_OK;
            }
        }
        /* Test-only, one-shot loss at a DMA command boundary. The command
         * remains pending for the unmodified driver's recovery path. */
        for (unsigned slot = 0; !s->test_link_loss_fired &&
             s->test_link_loss_lba != UINT64_MAX && slot < 32; slot++) {
            if (word & (1U << slot)) {
                const uint8_t *header = dma_buffer(s,
                    (hwaddr)ahci_read_word(s, 0x100) + slot * 32, 32);
                const uint8_t *fis = dma_buffer(s, ldl_le_p(header + 8), 128);
                uint64_t lba = (uint64_t)fis[4] | ((uint64_t)fis[5] << 8) |
                    ((uint64_t)fis[6] << 16) | ((uint64_t)fis[8] << 24) |
                    ((uint64_t)fis[9] << 32) | ((uint64_t)fis[10] << 40);
                bool dma = fis[2] == 0x25 || fis[2] == 0x35 ||
                           fis[2] == 0xc8 || fis[2] == 0xca;

                if (fis[2] == 0xc8 || fis[2] == 0xca) {
                    lba = (lba & 0xffffff) | ((uint64_t)(fis[7] & 15) << 24);
                }
                if ((fis[1] & 0x80) && dma && lba == s->test_link_loss_lba) {
                    s->test_link_loss_fired = true;
                    s->pll_locked = false;
                    link_lost(s, word);
                    timer_mod_ns(s->pll_timer,
                        qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + PLL_LOCK_NS);
                    return MEMTX_OK;
                }
            }
        }
        break;
    case 0x130:
        /* PRCS reflects SERR.DIAG_N and is cleared through SERR, not IS. */
        if (word & SERR_PHY_CHANGE) {
            ahci_write_word(s, 0x110, IS_PRCS);
        }
        break;
    case 0x110:
        word &= ~IS_PRCS;
        break;
    }
    if (ahci_word(off)) {
        ahci_write_word(s, off, word);
    }
    return MEMTX_OK;
}

static uint64_t gpr_read(void *opaque, hwaddr offset, unsigned size)
{
    DglImx6Sata *s = opaque;

    return s->gpr13 >> (offset * 8);
}

static void gpr_write(void *opaque, hwaddr offset, uint64_t value,
                      unsigned size)
{
    DglImx6Sata *s = opaque;
    uint32_t previous = s->gpr13;

    s->gpr13 = merge_write(previous, offset, value, size) & 0x7fffffff;
    if ((previous ^ s->gpr13) & (GPR13_REF_ENABLE | GPR13_SPEED)) {
        pll_restart(s);
    }
}

static const MemoryRegionOps sata_ops = {
    .read = sata_read,
    .write_with_attrs = sata_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid.min_access_size = 1,
    .valid.max_access_size = 4,
    .impl.min_access_size = 1,
    .impl.max_access_size = 4,
};

static const MemoryRegionOps gpr_ops = {
    .read = gpr_read,
    .write = gpr_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid.min_access_size = 1,
    .valid.max_access_size = 4,
    .impl.min_access_size = 1,
    .impl.max_access_size = 4,
};

static void sata_reset(DeviceState *dev)
{
    DglImx6Sata *s = DGL_IMX6_SATA(dev);

    s->gpr13 = GPR13_RESET;
    s->timer1ms = 100000;
    s->dmacr = 0x44;
    s->pll_locked = false; /* A machine reset is not a live link-loss event. */
    s->test_link_loss_fired = false;
    phy_reset(s);
    qemu_set_irq(s->core.ahci.irq, 0);
}

static void sata_realize(DeviceState *dev, Error **errp)
{
    DglImx6Sata *s = DGL_IMX6_SATA(dev);

    if (!s->ram || !memory_region_is_ram(s->ram) ||
        memory_region_size(s->ram) > UINT64_C(0x100000000) - SATA_DDR_BASE) {
        error_setg(errp, "i.MX6 SATA needs guest DDR below 4 GiB");
        return;
    }
    if (!sysbus_realize(SYS_BUS_DEVICE(&s->core), errp)) {
        return;
    }
    /* Limit the inherited DMA master to the machine's DDR aperture. */
    memory_region_init(&s->dma, OBJECT(s), "imx6-sata-dma", UINT64_MAX);
    memory_region_init_alias(&s->dma_ram, OBJECT(s), "imx6-sata-ddr", s->ram,
                             0, memory_region_size(s->ram));
    memory_region_add_subregion(&s->dma, SATA_DDR_BASE, &s->dma_ram);
    address_space_init(&s->dma_as, &s->dma, "imx6-sata-dma");
    s->dma_initialized = true;
    s->core.ahci.as = &s->dma_as;

    /* Functional subset: 32-bit DMA, no NCQ. The inner ATA engine is reused. */
    s->core.ahci.control_regs.cap &= ~((1U << 31) | (1U << 30));
    s->core.ahci.control_regs.version = 0x00010300;
    sysbus_pass_irq(SYS_BUS_DEVICE(s), SYS_BUS_DEVICE(&s->core));
}

static void sata_init(Object *obj)
{
    DglImx6Sata *s = DGL_IMX6_SATA(obj);

    object_initialize_child(obj, "ahci", &s->core, TYPE_SYSBUS_AHCI);
    memory_region_init_io(&s->regs, obj, &sata_ops, s, "imx6-sata", SATA_WINDOW);
    memory_region_init_io(&s->gpr, obj, &gpr_ops, s, "imx6-sata-gpr13", 4);
    sysbus_init_mmio(SYS_BUS_DEVICE(s), &s->regs);
    sysbus_init_mmio(SYS_BUS_DEVICE(s), &s->gpr);
    s->pll_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, pll_complete, s);
}

static void sata_finalize(Object *obj)
{
    DglImx6Sata *s = DGL_IMX6_SATA(obj);

    timer_free(s->pll_timer);
    if (s->dma_initialized) {
        address_space_destroy(&s->dma_as);
        memory_region_del_subregion(&s->dma, &s->dma_ram);
    }
}

static const VMStateDescription vmstate_sata = {
    .name = TYPE_DGL_IMX6_SATA,
    .version_id = 2,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32(gpr13, DglImx6Sata),
        VMSTATE_UINT32(timer1ms, DglImx6Sata),
        VMSTATE_UINT32(dmacr, DglImx6Sata),
        VMSTATE_UINT32(phycr, DglImx6Sata),
        VMSTATE_UINT16(cr_addr, DglImx6Sata),
        VMSTATE_UINT16(cr_data, DglImx6Sata),
        VMSTATE_UINT16(cr_out, DglImx6Sata),
        VMSTATE_BOOL(ack, DglImx6Sata),
        VMSTATE_BOOL(pll_locked, DglImx6Sata),
        VMSTATE_BOOL_V(test_link_loss_fired, DglImx6Sata, 2),
        VMSTATE_TIMER_PTR(pll_timer, DglImx6Sata),
        VMSTATE_END_OF_LIST()
    }
};

static const Property sata_properties[] = {
    DEFINE_PROP_LINK("dma-ram", DglImx6Sata, ram, TYPE_MEMORY_REGION,
                     MemoryRegion *),
    DEFINE_PROP_BOOL("test-phy-failure", DglImx6Sata, fail_phy, false),
    DEFINE_PROP_UINT64("test-link-loss-lba", DglImx6Sata, test_link_loss_lba,
                       UINT64_MAX),
};

static void sata_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);

    dc->realize = sata_realize;
    dc->vmsd = &vmstate_sata;
    dc->user_creatable = false;
    device_class_set_props(dc, sata_properties);
    device_class_set_legacy_reset(dc, sata_reset);
}

static const TypeInfo sata_info = {
    .name = TYPE_DGL_IMX6_SATA,
    .parent = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(DglImx6Sata),
    .instance_init = sata_init,
    .instance_finalize = sata_finalize,
    .class_init = sata_class_init,
};

static void sata_register_types(void)
{
    type_register_static(&sata_info);
}

type_init(sata_register_types)
