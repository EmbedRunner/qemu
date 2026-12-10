/* Synthetic NAND endpoint for APBH verification. SPDX-License-Identifier: GPL-2.0-or-later */
#include "qemu/osdep.h"
#include "qapi/error.h"
#include "hw/arm/fsl-imx6.h"
#include "hw/core/irq.h"
#include "hw/core/boards.h"
#include "migration/blocker.h"
#include "system/address-spaces.h"
#include "system/reset.h"
#include "dgl-imx6-apbh.h"

#define FIXTURE_PAGE 2048
#define FIXTURE_OOB 64
#define FIXTURE_PAGE_BYTES (FIXTURE_PAGE + FIXTURE_OOB)
#define FIXTURE_PAGES_PER_BLOCK 64
#define FIXTURE_NAND_PAGES (1u << 17)
#define FIXTURE_RESET 0xc0000000u

enum {
    NAND_READ = 0x00, NAND_READ_CONFIRM = 0x30,
    NAND_READ_ID = 0x90, NAND_STATUS = 0x70, NAND_RESET = 0xff,
    NAND_PROGRAM = 0x80, NAND_PROGRAM_CONFIRM = 0x10,
    NAND_ERASE = 0x60, NAND_ERASE_CONFIRM = 0xd0,
    NAND_RANDOM_OUT = 0x05, NAND_RANDOM_OUT_CONFIRM = 0xe0,
    NAND_PARAM = 0xec,
};

typedef struct ApbhFixture {
    MemoryRegion gpmi;
    MemoryRegion bch;
    qemu_irq bch_irq;
    uint32_t gpmi_regs[17];
    uint32_t bch_regs[23];
    GHashTable *pages;
    uint8_t staged[FIXTURE_PAGE_BYTES];
    uint8_t address[5];
    unsigned address_bytes;
    unsigned column;
    unsigned row;
    uint8_t command;
    bool failed;
    bool sense;
    bool data_address_valid;
} ApbhFixture;

static uint8_t *fixture_page(ApbhFixture *s, unsigned row)
{
    return g_hash_table_lookup(s->pages, GUINT_TO_POINTER(row + 1));
}

static void fixture_bch_irq(ApbhFixture *s)
{
    qemu_set_irq(s->bch_irq, (s->bch_regs[0] & 0x101) == 0x101);
}

static void fixture_decode_address(ApbhFixture *s, bool column)
{
    unsigned first = column ? 2 : 0;

    if (column && s->address_bytes >= 2) {
        s->column = s->address[0] | (s->address[1] << 8);
    }
    if (s->address_bytes > first) {
        s->row = 0;
        for (unsigned i = first; i < s->address_bytes; i++) {
            s->row |= s->address[i] << ((i - first) * 8);
        }
    }
}

static void fixture_nand_command(ApbhFixture *s, uint8_t cmd)
{
    uint8_t *page;

    switch (cmd) {
    case NAND_READ_CONFIRM:
        fixture_decode_address(s, true);
        break;
    case NAND_RANDOM_OUT_CONFIRM:
        fixture_decode_address(s, true);
        break;
    case NAND_PROGRAM_CONFIRM:
        fixture_decode_address(s, true);
        s->failed = s->row >= FIXTURE_NAND_PAGES ||
                    s->row / FIXTURE_PAGES_PER_BLOCK == 1;
        if (!s->failed) {
            page = fixture_page(s, s->row);
            if (!page) {
                page = g_memdup2(s->staged, sizeof(s->staged));
                g_hash_table_insert(s->pages, GUINT_TO_POINTER(s->row + 1), page);
            } else {
                for (unsigned i = 0; i < sizeof(s->staged); i++) {
                    page[i] &= s->staged[i];
                }
            }
        }
        break;
    case NAND_ERASE_CONFIRM:
        fixture_decode_address(s, false);
        s->failed = s->row >= FIXTURE_NAND_PAGES ||
                    s->row / FIXTURE_PAGES_PER_BLOCK == 1;
        if (!s->failed) {
            unsigned row = s->row & ~(FIXTURE_PAGES_PER_BLOCK - 1);
            for (unsigned i = 0; i < FIXTURE_PAGES_PER_BLOCK; i++) {
                g_hash_table_remove(s->pages, GUINT_TO_POINTER(row + i + 1));
            }
        }
        break;
    case NAND_PROGRAM:
        s->data_address_valid = false;
        memset(s->staged, 0xff, sizeof(s->staged));
        /* fall through */
    case NAND_READ:
    case NAND_RANDOM_OUT:
    case NAND_READ_ID:
    case NAND_PARAM:
    case NAND_ERASE:
        s->address_bytes = 0;
        s->column = 0;
        break;
    case NAND_RESET:
        s->failed = false;
        s->address_bytes = 0;
        s->column = 0;
        break;
    default:
        break;
    }
    s->command = cmd;
}

static bool fixture_transfer(void *opaque, unsigned channel, bool to_ram,
                             uint8_t *data, size_t len)
{
    static const uint8_t id[] = { 0xec, 0xda, 0x10, 0x95, 0x44, 0, 0, 0 };
    ApbhFixture *s = opaque;
    uint32_t ctrl = s->gpmi_regs[0];
    unsigned port = (ctrl >> 17) & 7;
    uint8_t *page;

    if ((ctrl & FIXTURE_RESET) || ((ctrl >> 20) & 7) || channel) {
        return false;
    }
    if (to_ram) {
        memset(data, 0xff, len);
        if (s->command == NAND_READ_ID && s->address_bytes &&
            s->address[0] == 0) {
            for (size_t i = 0; i < len; i++, s->column++) {
                data[i] = id[s->column % sizeof(id)];
            }
        } else if (s->command == NAND_STATUS) {
            memset(data, 0xc0 | s->failed, len);
        } else if (s->command == NAND_READ_CONFIRM ||
                   s->command == NAND_RANDOM_OUT_CONFIRM ||
                   s->command == NAND_READ) {
            if (s->command == NAND_READ) {
                fixture_decode_address(s, true);
            }
            page = fixture_page(s, s->row);
            for (size_t i = 0; i < len; i++, s->column++) {
                if (page && s->column < FIXTURE_PAGE_BYTES) {
                    data[i] = page[s->column];
                }
            }
        }
        return true;
    }
    if (port == 1 && len) {
        fixture_nand_command(s, *data++);
        len--;
        if (!(ctrl & (1u << 16))) {
            while (len--) {
                fixture_nand_command(s, *data++);
            }
            return true;
        }
        port = 2;
    }
    if (port == 2) {
        if (len > sizeof(s->address) - s->address_bytes) {
            return false;
        }
        memcpy(s->address + s->address_bytes, data, len);
        s->address_bytes += len;
    } else if (port == 0 && s->command == NAND_PROGRAM) {
        if (!s->data_address_valid) {
            fixture_decode_address(s, true);
            s->data_address_valid = true;
        }
        if (s->column > sizeof(s->staged) ||
            len > sizeof(s->staged) - s->column) {
            return false;
        }
        memcpy(s->staged + s->column, data, len);
        s->column += len;
    }
    return true;
}

/* A fixture-only BCH surrogate supplies clean-page completion and metadata.
 * It deliberately does not compute parity or correct errors. */
static bool fixture_ecc(ApbhFixture *s)
{
    uint8_t payload[FIXTURE_PAGE];
    uint8_t aux[FIXTURE_OOB];
    unsigned meta = (s->bch_regs[8] >> 16) & 0xff;
    unsigned blocks = (s->bch_regs[8] >> 24) + 1;
    unsigned stat = (meta + 3) & ~3u;
    uint32_t payload_addr = s->gpmi_regs[4];
    uint32_t aux_addr = s->gpmi_regs[5];
    unsigned mask = s->gpmi_regs[2] & 0x1ff;
    bool encode = (s->gpmi_regs[2] & 0x6000) == 0x2000;
    uint8_t *page;

    if ((s->bch_regs[0] & FIXTURE_RESET) || stat + blocks > sizeof(aux) ||
        (mask != 0x100 && mask != 0x1ff) || payload_addr < 0x10000000 ||
        payload_addr > 0x4ffff800 || aux_addr < 0x10000000 ||
        aux_addr > 0x4fffffc0) {
        return false;
    }
    if (encode) {
        if (mask != 0x1ff || s->command != NAND_PROGRAM ||
            address_space_read(&address_space_memory, payload_addr,
                               MEMTXATTRS_UNSPECIFIED, payload, sizeof(payload)) ||
            address_space_read(&address_space_memory, aux_addr,
                               MEMTXATTRS_UNSPECIFIED, aux, meta)) {
            return false;
        }
        memcpy(s->staged, payload, sizeof(payload));
        memcpy(s->staged + sizeof(payload), aux, meta);
    } else {
        page = fixture_page(s, s->row);
        memset(aux, 0xff, sizeof(aux));
        memset(payload, 0xff, sizeof(payload));
        if (page) {
            memcpy(payload, page, sizeof(payload));
            memcpy(aux, page + sizeof(payload), meta);
        }
        memset(aux + stat, page ? 0 : 0xff, blocks);
        if ((mask == 0x1ff &&
             address_space_write(&address_space_memory, payload_addr,
                                 MEMTXATTRS_UNSPECIFIED, payload, sizeof(payload))) ||
            address_space_write(&address_space_memory, aux_addr,
                                MEMTXATTRS_UNSPECIFIED, aux, stat + blocks)) {
            return false;
        }
    }
    s->bch_regs[0] |= 1;
    fixture_bch_irq(s);
    return true;
}

static bool fixture_pio(void *opaque, unsigned channel, unsigned word,
                        uint32_t value)
{
    ApbhFixture *s = opaque;
    unsigned mode;

    if (channel || word > 5) {
        return false;
    }
    s->gpmi_regs[word] = value;
    mode = (s->gpmi_regs[0] >> 24) & 3;
    if (word == 1 && mode == 2) {
        uint8_t status = 0xc0 | s->failed;
        s->sense = ((status ^ (value & 0xffff)) & (value >> 16)) != 0;
    }
    return word != 5 || !(s->gpmi_regs[2] & (1u << 12)) || fixture_ecc(s);
}

static bool fixture_ready(void *opaque, unsigned channel)
{
    return channel == 0;
}

static bool fixture_sense(void *opaque, unsigned channel)
{
    ApbhFixture *s = opaque;

    return s->sense;
}

static const DglApbhEndpointOps fixture_endpoint = {
    .pio_write = fixture_pio,
    .transfer = fixture_transfer,
    .ready = fixture_ready,
    .ended = fixture_ready,
    .sense = fixture_sense,
};

static uint32_t fixture_alias(hwaddr offset, uint32_t old, uint32_t value)
{
    switch (offset & 0xf) {
    case 4: return old | value;
    case 8: return old & ~value;
    case 12: return old ^ value;
    default: return value;
    }
}

static uint64_t fixture_gpmi_read(void *opaque, hwaddr offset, unsigned size)
{
    ApbhFixture *s = opaque;

    if (offset == 0xb0) {
        return 0x01000005;
    }
    if (offset == 0xd0) {
        return 0x05020000;
    }
    return offset / 16 < G_N_ELEMENTS(s->gpmi_regs) ?
           s->gpmi_regs[offset / 16] : 0;
}

static void fixture_gpmi_write(void *opaque, hwaddr offset, uint64_t value,
                               unsigned size)
{
    ApbhFixture *s = opaque;
    unsigned reg = offset / 16;

    if (reg >= G_N_ELEMENTS(s->gpmi_regs)) {
        return;
    }
    s->gpmi_regs[reg] = fixture_alias(offset, s->gpmi_regs[reg], value);
    if (!reg && (s->gpmi_regs[0] & (1u << 31))) {
        s->gpmi_regs[0] |= 1u << 30;
    }
}

static uint64_t fixture_bch_read(void *opaque, hwaddr offset, unsigned size)
{
    ApbhFixture *s = opaque;

    return offset / 16 < G_N_ELEMENTS(s->bch_regs) ?
           s->bch_regs[offset / 16] : 0;
}

static void fixture_bch_write(void *opaque, hwaddr offset, uint64_t value,
                              unsigned size)
{
    ApbhFixture *s = opaque;
    unsigned reg = offset / 16;

    if (reg >= G_N_ELEMENTS(s->bch_regs)) {
        return;
    }
    s->bch_regs[reg] = fixture_alias(offset, s->bch_regs[reg], value);
    if (!reg) {
        if (s->bch_regs[0] & (1u << 31)) {
            s->bch_regs[0] |= 1u << 30;
        }
        fixture_bch_irq(s);
    }
}

static const MemoryRegionOps gpmi_ops = {
    .read = fixture_gpmi_read,
    .write = fixture_gpmi_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 4, .max_access_size = 4 },
};

static const MemoryRegionOps bch_ops = {
    .read = fixture_bch_read,
    .write = fixture_bch_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 4, .max_access_size = 4 },
};

static void fixture_reset(void *opaque)
{
    ApbhFixture *s = opaque;

    memset(s->gpmi_regs, 0, sizeof(s->gpmi_regs));
    memset(s->bch_regs, 0, sizeof(s->bch_regs));
    s->gpmi_regs[0] = FIXTURE_RESET;
    s->bch_regs[0] = FIXTURE_RESET;
    s->bch_regs[0x160 / 16] = 0x01000000;
    fixture_nand_command(s, NAND_RESET);
    s->sense = false;
    fixture_bch_irq(s);
}

static void fixture_init(MachineState *machine)
{
    MachineClass *parent = MACHINE_CLASS(object_class_get_parent(
        object_get_class(OBJECT(machine))));
    DeviceState *apbh;
    ApbhFixture *s = g_new0(ApbhFixture, 1);
    FslIMX6State *soc;

    static Error *migration_blocker;

    error_setg(&migration_blocker, "the APBH test fixture has volatile NAND");
    migrate_add_blocker(&migration_blocker, &error_fatal);
    parent->init(machine);
    soc = FSL_IMX6(object_resolve_path_component(OBJECT(machine), "soc"));
    s->pages = g_hash_table_new_full(g_direct_hash, g_direct_equal, NULL, g_free);
    s->bch_irq = qdev_get_gpio_in(DEVICE(&soc->a9mpcore), 15);
    memory_region_init_io(&s->gpmi, OBJECT(machine), &gpmi_ops, s,
                          "apbh-fixture-gpmi", 0x2000);
    memory_region_init_io(&s->bch, OBJECT(machine), &bch_ops, s,
                          "apbh-fixture-bch", 0x2000);
    memory_region_add_subregion(get_system_memory(), 0x00112000, &s->gpmi);
    memory_region_add_subregion(get_system_memory(), 0x00114000, &s->bch);
    qemu_register_reset(fixture_reset, s);

    apbh = qdev_new(TYPE_DGL_IMX6_APBH);
    dgl_apbh_attach(apbh, &fixture_endpoint, s);
    object_property_add_child(OBJECT(soc), "apbh", OBJECT(apbh));
    sysbus_realize_and_unref(SYS_BUS_DEVICE(apbh), &error_fatal);
    sysbus_mmio_map(SYS_BUS_DEVICE(apbh), 0, FSL_IMX6_APBH_BRIDGE_DMA_ADDR);
    sysbus_connect_irq(SYS_BUS_DEVICE(apbh), 0,
        qdev_get_gpio_in(DEVICE(&soc->a9mpcore), FSL_IMX6_APBH_BRIDGE_DMA_IRQ));
}

static void fixture_class_init(ObjectClass *klass, const void *data)
{
    MachineClass *mc = MACHINE_CLASS(klass);

    mc->desc = "i.MX6Q APBH verification fixture";
    mc->init = fixture_init;
}

static const TypeInfo fixture_type = {
    .name = MACHINE_TYPE_NAME("dgl-imx6-apbh-test"),
    .parent = MACHINE_TYPE_NAME("sabrelite"),
    .class_init = fixture_class_init,
};

static void fixture_register_types(void)
{
    type_register_static(&fixture_type);
}

type_init(fixture_register_types)
