/* i.MX6 aggregate construction. SPDX-License-Identifier: GPL-2.0-or-later */
#include "qemu/osdep.h"
#include "qobject/qstring.h"
#include "qemu/units.h"
#include "qemu/error-report.h"
#include "hw/arm/fsl-imx6.h"
#include "hw/sd/sd.h"
#include "hw/ssi/ssi.h"
#include "block/block-global-state.h"
#include "exec/icount.h"
#include "system/address-spaces.h"
#include "hw/core/loader.h"
#include "hw/core/qdev-properties.h"
#include "chardev/char.h"
#include "hw/core/sysbus.h"
#include "migration/vmstate.h"
#include "system/runstate.h"
#include "system/reset.h"

/* Disk boot bypasses arm_load_kernel(), which normally registers CPU resets. */
static void dgl_imx6_disk_cpu_reset(void *opaque)
{
    cpu_reset(CPU(opaque));
}

/* The board's active-low WDOG_B output is wired to system reset. */
static void dgl_imx6_wdog_reset(void *opaque, int n, int level)
{
    if (!level) {
        info_report("dgl-node imx6q: reset requested: watchdog%u-output", n + 1);
        qemu_system_reset_request(SHUTDOWN_CAUSE_GUEST_RESET);
    }
}

#if __has_include("dgl-imx6-rom.inc")
#include "dgl-imx6-rom.inc"
#define DGL_HAVE_IMX6_ROM 1
#endif
#include "dgl-node.h"
#include "dgl-isolated-peer.h"
#include "hw/core/irq.h"
#include "dgl-imx6-apbh.h"
#include "dgl-imx6-gpio-board.h"

static void dgl_imx6_uart_reset(void *opaque)
{
    dgl_uart_reset(opaque);
}

/* Validate every claim before creating the aggregate or any card. */
static void dgl_imx6_validate_blocks(QList *blocks)
{
    bool claimed[6] = { false };
    g_autoptr(GHashTable) backends = g_hash_table_new(g_str_hash, g_str_equal);
    const QListEntry *e;

    QLIST_FOREACH_ENTRY(blocks, e) {
        QDict *block = dgl_desc_entry(e, "blocks");
        const char *slot = dgl_desc_str(block, "slot", "block");
        const char *backend = dgl_desc_str(block, "backend", "block");
        int index;

        if (!strcmp(slot, "sata0")) {
            index = 4;
        } else if (!strcmp(slot, "usdhc2")) {
            index = 1;
        } else if (!strcmp(slot, "usdhc3")) {
            index = 2;
        } else if (!strcmp(slot, "usdhc4")) {
            index = 3;
        } else if (!strcmp(slot, "ecspi1-cs0")) {
            index = 5;
        } else {
            dgl_desc_fail("imx6q: unsupported block slot \"%s\"", slot);
        }
        if (claimed[index]) {
            dgl_desc_fail("imx6q: block slot \"%s\" is claimed twice", slot);
        }
        claimed[index] = true;
        if (!*backend || !g_hash_table_add(backends, (gpointer)backend)) {
            dgl_desc_fail("imx6q: empty or duplicate block backend \"%s\"", backend);
        }
        if (!bdrv_find_node(backend)) {
            dgl_desc_fail("imx6q: block node \"%s\" does not exist", backend);
        }
    }
}

static void dgl_imx6_attach_blocks(FslIMX6State *soc, MachineState *machine, QList *blocks)
{
    const QListEntry *e;

    QLIST_FOREACH_ENTRY(blocks, e) {
        QDict *block = dgl_desc_entry(e, "blocks");
        const char *slot = dgl_desc_str(block, "slot", "block");
        const char *backend = dgl_desc_str(block, "backend", "block");
        DeviceState *controller;
        BusState *bus;
        DeviceState *card;
        Error *err = NULL;

        if (!strcmp(slot, "ecspi1-cs0")) {
            /*
             * Board serial NOR: a 64 Mbit Micron N25Q064A (3 V, JEDEC 20 ba 17,
             * 4 KiB subsector erase) on eCSPI1 SS0, selected through GPIO3_19
             * like the SABRE Lite wiring. Writes go to the disposable overlay.
             */
            DeviceState *flash = qdev_new("n25q064a13");
            BusState *spi = qdev_get_child_bus(DEVICE(&soc->spi[0]), "spi");

            object_property_add_child(OBJECT(machine), "ecspi1-cs0", OBJECT(flash));
            if (!spi || !object_property_set_str(OBJECT(flash), "drive", backend, &err) ||
                !qdev_realize_and_unref(flash, spi, &err)) {
                if (err) {
                    error_prepend(&err, "dgl-node: block %s: ", slot);
                    error_report_err(err);
                } else {
                    error_report("dgl-node: block %s has no SPI bus", slot);
                }
                exit(1);
            }
            qdev_connect_gpio_out(DEVICE(&soc->gpio[2]), 19,
                                  qdev_get_gpio_in_named(flash, SSI_GPIO_CS, 0));
            continue;
        }
        if (!strcmp(slot, "sata0")) {
            DeviceState *sata = qdev_new("dgl-imx6-sata");
            Object *ahci;
            object_property_add_child(OBJECT(machine), "sata0", OBJECT(sata));
            object_property_set_link(OBJECT(sata), "dma-ram", OBJECT(machine->ram),
                                     &error_fatal);
            sysbus_realize_and_unref(SYS_BUS_DEVICE(sata), &error_fatal);
            sysbus_mmio_map(SYS_BUS_DEVICE(sata), 0, FSL_IMX6_SATA_ADDR);
            sysbus_mmio_map_overlap(SYS_BUS_DEVICE(sata), 1, 0x020e0034, 1);
            sysbus_connect_irq(SYS_BUS_DEVICE(sata), 0,
                qdev_get_gpio_in(DEVICE(&soc->a9mpcore), FSL_IMX6_SATA_IRQ));
            ahci = object_resolve_path_component(OBJECT(sata), "ahci");
            controller = ahci ? DEVICE(ahci) : NULL;
            bus = controller ? qdev_get_child_bus(controller, "ide.0") : NULL;
            card = qdev_new("ide-hd");
        } else {
            unsigned index = slot[5] - '1';
            controller = DEVICE(&soc->usdhc[index]);
            bus = qdev_get_child_bus(controller, "sd-bus");
            card = qdev_new(TYPE_SD_CARD);
        }
        if (controller) {
            object_property_add_child(OBJECT(controller), "card", OBJECT(card));
        }
        if (!bus || !object_property_set_str(OBJECT(card), "drive", backend, &err) ||
            !qdev_realize_and_unref(card, bus, &err)) {
            if (err) {
                error_prepend(&err, "dgl-node: block %s: ", slot);
                error_report_err(err);
            } else {
                error_report("dgl-node: block %s has no attachment bus", slot);
            }
            exit(1);
        }
    }
}

/*
 * I2C crossings (DGL-105.4): every crossing is an I2C slot's connection to a
 * native target, served by one dgl-i2c-bridge per slot. table[bus][addr] gets
 * the crossing descriptor, so addresses are checked for duplicates. Validated
 * before the SoC exists.
 */
static bool dgl_imx6_i2c_crossings(QList *crossings, QDict *table[][128])
{
    static const char *slots[] = { "i2c1", "i2c2" };
    const QListEntry *e;
    bool any = false;

    QLIST_FOREACH_ENTRY(crossings, e) {
        QDict *c = dgl_desc_entry(e, "crossings");
        uint32_t id = dgl_desc_u32(c, "id", "crossing");
        g_autofree char *what = g_strdup_printf("crossing %u", id);
        const char *slot = dgl_desc_opt_str(c, "slot", what);
        unsigned bus = G_N_ELEMENTS(slots);
        uint32_t addr;

        if (!strcmp(dgl_desc_str(c, "type", what), "uart")) {
            continue; /* validated and attached by dgl_imx6_uart_crossings */
        }
        if (strcmp(dgl_desc_str(c, "type", what), "i2c") || !slot ||
            strcmp(dgl_desc_str(c, "direction", what), "engine-to-core")) {
            dgl_desc_fail("imx6q: %s: only I2C slots to native targets are supported", what);
        }
        for (unsigned i = 0; i < G_N_ELEMENTS(slots); i++) {
            if (!strcmp(slot, slots[i])) {
                bus = i;
            }
        }
        if (bus == G_N_ELEMENTS(slots)) {
            dgl_desc_fail("imx6q: %s: unsupported I2C slot \"%s\"", what, slot);
        }
        addr = dgl_desc_u32(c, "addr", what);
        if (addr == 0 || addr > 0x7f) {
            dgl_desc_fail("imx6q: %s: I2C address %#x is not supported", what, addr);
        }
        if (table[bus][addr]) {
            dgl_desc_fail("imx6q: %s: %s address %#x is used twice", what, slot, addr);
        }
        table[bus][addr] = c;
        any = true;
    }
    return any;
}

/* Only an explicit test fixture can attach an unpinned UART or I2C bus.
 * Reject old logical crossings, even in a hand-written descriptor. */
static bool dgl_imx6_synthetic(QDict *desc, const char *name)
{
    const QListEntry *e;

    if (!qdict_haskey(desc, "synthetic_slots")) {
        return false;
    }
    QLIST_FOREACH_ENTRY(dgl_desc_list(desc, "synthetic_slots", "description"), e) {
        QString *item = qobject_to(QString, qlist_entry_obj(e));

        if (!item) {
            dgl_desc_fail("imx6q: expected synthetic slot name");
        }
        if (!strcmp(qstring_get_str(item), name)) {
            return true;
        }
    }
    return false;
}

static void dgl_imx6_validate_pads(QDict *desc)
{
    const QListEntry *e;
    uint32_t version = dgl_desc_u32(desc, "version", "description");

    QLIST_FOREACH_ENTRY(dgl_desc_list(desc, "crossings", "description"), e) {
        QDict *c = dgl_desc_entry(e, "crossings");
        const char *slot = dgl_desc_str(c, "slot", "crossing");
        bool pads = qdict_haskey(c, "pads");

        if (pads == dgl_imx6_synthetic(desc, slot) || (pads && version < 4)) {
            dgl_desc_fail("imx6q: %s requires physical pads in a v4 descriptor "
                          "or an explicit synthetic slot", slot);
        }
    }
}

static bool dgl_imx6_unwired(void *opaque, bool rx)
{
    return false;
}

/* The aggregate's declared UART slots reuse the ordinary link chardevs. */
static void dgl_imx6_uart_crossings(DglNodeMachineState *s, FslIMX6State *soc,
                                   QList *crossings, DeviceState *pinctrl)
{
    const QListEntry *e;
    bool used[FSL_IMX6_NUM_UARTS] = { false };

    QLIST_FOREACH_ENTRY(crossings, e) {
        QDict *c = dgl_desc_entry(e, "crossings");
        uint32_t id = dgl_desc_u32(c, "id", "crossing");
        g_autofree char *what = g_strdup_printf("crossing %u", id);
        const char *slot, *name;
        unsigned port;

        if (strcmp(dgl_desc_str(c, "type", what), "uart")) {
            continue;
        }
        slot = dgl_desc_str(c, "slot", what);
        name = dgl_desc_str(c, "chardev", what);
        if (!strcmp(slot, "uart1")) {
            port = 0;
        } else if (!strcmp(slot, "uart4")) {
            port = 3;
        } else if (!strcmp(slot, "uart5")) {
            port = 4;
        } else {
            dgl_desc_fail("imx6q: %s: unsupported UART slot %s", what, slot);
        }
        if (used[port] || !*name ||
            strcmp(dgl_desc_str(c, "direction", what), "both")) {
            dgl_desc_fail("imx6q: %s: invalid or duplicate UART slot %s", what, slot);
        }
        used[port] = true;
        soc->uart[port].pad_opaque = dgl_imx6_pads(s, pinctrl, c, false);
        soc->uart[port].pad_active = soc->uart[port].pad_opaque ?
                                    dgl_uart_pad_live : NULL;
        if (soc->uart[port].pad_opaque) {
            soc->uart[port].pad_event = dgl_uart_pad_event;
        }
        if (!qemu_chr_find(name)) {
            dgl_uart_create(s, name, id);
        }
        qdev_prop_set_chr(DEVICE(&soc->uart[port]), "chardev", qemu_chr_find(name));
    }
}

#define DGL_IMX6_WEIM_CS0_ADDR 0x08000000
#define DGL_IMX6_WEIM_CS0_SIZE (128 * MiB)

/*
 * Persistent memory on WEIM CS0 (D-91). The core created, sized and locked the
 * state file; it is mapped shared so guest writes reach it directly. The rest
 * of the CS0 window stays unmapped, so accesses past the attachment fail.
 */
static void dgl_imx6_validate_nvrams(QList *nvrams)
{
    const QListEntry *e;

    if (qlist_size(nvrams) > 1) {
        dgl_desc_fail("imx6q: at most one nvram attachment is supported");
    }
    QLIST_FOREACH_ENTRY(nvrams, e) {
        QDict *nvram = dgl_desc_entry(e, "nvrams");
        const char *slot = dgl_desc_str(nvram, "slot", "nvram");
        uint64_t base = dgl_desc_u64(nvram, "base", slot);
        uint64_t size = dgl_desc_u64(nvram, "size", slot);

        dgl_desc_str(nvram, "path", slot);
        if (strcmp(slot, "weim-cs0")) {
            dgl_desc_fail("imx6q: unsupported nvram slot \"%s\"", slot);
        }
        if (base != DGL_IMX6_WEIM_CS0_ADDR || !size || size % 4096 ||
            size > DGL_IMX6_WEIM_CS0_SIZE) {
            dgl_desc_fail("imx6q: nvram %s must start at 0x08000000 and fit 128 MiB "
                          "in whole pages", slot);
        }
    }
}

static void dgl_imx6_attach_nvrams(MachineState *machine, QList *nvrams)
{
#ifdef CONFIG_POSIX
    const QListEntry *e;

    QLIST_FOREACH_ENTRY(nvrams, e) {
        QDict *nvram = dgl_desc_entry(e, "nvrams");
        const char *slot = dgl_desc_str(nvram, "slot", "nvram");
        const char *path = dgl_desc_str(nvram, "path", slot);
        MemoryRegion *mr = g_new0(MemoryRegion, 1);
        g_autofree char *name = g_strdup_printf("dgl-nvram-%s", slot);
        Error *err = NULL;

        if (!memory_region_init_ram_from_file(mr, OBJECT(machine), name,
                                              dgl_desc_u64(nvram, "size", slot), 0,
                                              RAM_SHARED, path, 0, &err)) {
            error_prepend(&err, "dgl-node: nvram %s: ", slot);
            error_report_err(err);
            exit(1);
        }
        /*
         * File-backed RAM is not registered for migration by default. Register
         * it so snapshots carry the contents: without RAM_NAMED_FILE, the
         * x-ignore-shared capability does not skip it (D-71, D-91).
         */
        vmstate_register_ram_global(mr);
        memory_region_add_subregion(get_system_memory(),
                                    dgl_desc_u64(nvram, "base", slot), mr);
    }
#else
    if (!qlist_empty(nvrams)) {
        dgl_desc_fail("imx6q: file-backed NVRAM requires a POSIX host");
    }
#endif
}

void dgl_imx6_build(DglNodeMachineState *s, MachineState *machine,
                    QDict *desc, QDict *boot)
{
    QDict *arena = dgl_desc_dict(desc, "arena", "description");
    QList *memories = dgl_desc_list(arena, "memories", "arena");
    QList *blocks = qdict_haskey(desc, "blocks") ?
        dgl_desc_list(desc, "blocks", "description") : NULL;
    QList *nvrams = qdict_haskey(desc, "nvrams") ?
        dgl_desc_list(desc, "nvrams", "description") : NULL;
    QDict *m;
    DglMemory *mem;
    DeviceState *dev;
    DeviceState *gpc;
    DeviceState *mmdc;
    DeviceState *iomuxc_gpr;
    DeviceState *iomuxc_pinctrl;
    DeviceState *apbh;
    DeviceState *caam;
    DeviceState *ocotp;
    DeviceState *ssi;
    DeviceState *audmux;
    DeviceState *weim;
    DeviceState *sdma;
    DeviceState *usbmisc;
    static const hwaddr ipu_bases[] = { FSL_IMX6_IPU_1_ADDR, FSL_IMX6_IPU_2_ADDR };
    FslIMX6State *soc;
    const char *path;
    const char *kind = dgl_desc_str(boot, "kind", "boot");
    bool disk = !strcmp(kind, "imx6-disk");
    const char *psci = dgl_desc_opt_str(boot, "psci", "boot");
    const char *empty[] = { "cpus", "devices", "proxy_regions", "wires" };
    QDict *i2c[2][128] = { { 0 } };
    bool bridged;

    if (disk) {
        const char *forbidden[] = { "kernel", "initrd", "dtb", "cmdline", "psci", "start_ns" };
        for (unsigned i = 0; i < G_N_ELEMENTS(forbidden); i++) {
            if (qdict_haskey(boot, forbidden[i])) {
                dgl_desc_fail("imx6q: disk boot forbids boot.%s", forbidden[i]);
            }
        }
        if (machine->firmware || machine->kernel_filename || machine->initrd_filename || machine->dtb ||
            (machine->kernel_cmdline && *machine->kernel_cmdline)) {
            dgl_desc_fail("imx6q: disk boot forbids firmware, kernel, initrd, DTB and command line overrides");
        }
#ifndef DGL_HAVE_IMX6_ROM
        dgl_desc_fail("imx6q: bundled disk boot ROM is unavailable; rebuild with qemu/build.sh");
#endif
    } else if (strcmp(kind, "linux") || !psci || strcmp(psci, "none") ||
               qdict_haskey(boot, "start_ns")) {
        dgl_desc_fail("imx6q: boot requires linux with psci none or imx6-disk");
    }
    for (unsigned i = 0; i < G_N_ELEMENTS(empty); i++) {
        if (!qlist_empty(dgl_desc_list(desc, empty[i], "description"))) {
            dgl_desc_fail("imx6q: %s must be empty; SoC attachments are not supported yet", empty[i]);
        }
    }
    dgl_imx6_validate_pads(desc);
    bridged = dgl_imx6_i2c_crossings(dgl_desc_list(desc, "crossings", "description"), i2c);
    if (blocks) {
        dgl_imx6_validate_blocks(blocks);
    }
    if (nvrams) {
        dgl_imx6_validate_nvrams(nvrams);
    }
    if (disk) {
        unsigned sata = 0;
        const QListEntry *e;

        if (blocks) {
            QLIST_FOREACH_ENTRY(blocks, e) {
                sata += !strcmp(dgl_desc_str(dgl_desc_entry(e, "blocks"), "slot", "block"),
                                "sata0");
            }
        }
        /* Other storage, such as the SPI flash, may be attached alongside. */
        if (sata != 1) {
            dgl_desc_fail("imx6q: disk boot requires exactly one sata0 attachment");
        }
    }
    if (!s->link_name || !*s->link_name || !icount_enabled()) {
        dgl_desc_fail("imx6q: link and icount are required");
    }
    if (machine->smp.cpus != FSL_IMX6_NUM_CPUS || machine->ram_size != GiB ||
        !machine->ram || !machine->memdev ||
        !object_dynamic_cast(OBJECT(machine->memdev), "memory-backend-dgl-shm")) {
        dgl_desc_fail("imx6q: requires four CPUs and 1 GiB shared DDR backend");
    }
    if (dgl_desc_u64(arena, "size", "arena") != GiB || qlist_size(memories) != 1) {
        dgl_desc_fail("imx6q: arena must contain exactly 1 GiB DDR");
    }
    m = dgl_desc_entry(qlist_first(memories), "arena.memories");
    path = dgl_desc_str(m, "path", "memory");
    if (dgl_desc_u64(m, "base", path) != FSL_IMX6_MMDC_ADDR ||
        dgl_desc_u64(m, "size", path) != GiB || dgl_desc_u64(m, "offset", path) ||
        dgl_desc_bool(m, "read_only", path) ||
        (qdict_haskey(m, "aliases") && !qlist_empty(dgl_desc_list(m, "aliases", path)))) {
        dgl_desc_fail("imx6q: DDR must be writable at 0x10000000 without aliases");
    }
    if (!disk && strcmp(dgl_desc_str(boot, "memory", "boot"), path)) {
        dgl_desc_fail("imx6q: boot.memory must name DDR");
    }
    mem = g_new0(DglMemory, 1);
    mem->base = FSL_IMX6_MMDC_ADDR;
    mem->size = GiB;
    g_hash_table_insert(s->memories, g_strdup(path), mem);
    dev = qdev_new(TYPE_FSL_IMX6);
    soc = FSL_IMX6(dev);
    object_property_add_child(OBJECT(machine), "soc", OBJECT(dev));
    for (unsigned i = 0; i < 2; i++) {
        g_autofree char *name = g_strdup_printf("can%u-internal", i + 1);
        g_autofree char *property = g_strdup_printf("canbus%u", i);
        object_property_set_link(OBJECT(soc), property,
            OBJECT(dgl_imx6_can_bus(OBJECT(machine), name)), &error_fatal);
    }
    object_property_set_bool(OBJECT(&soc->eth), "strict-irq-routing", true, &error_fatal);
    const char *cable_mac = NULL;
    NetClientState *cable = dgl_ethernet_create(s, desc, &cable_mac);
    if (cable) {
        if (qdict_haskey(desc, "network")) {
            dgl_desc_fail("Ethernet prototype conflicts with "
                          "isolated-network");
        }
        qdev_prop_set_netdev(DEVICE(&soc->eth), "netdev", cable);
        object_property_set_str(OBJECT(&soc->eth), "mac", cable_mac,
                                &error_fatal);
    } else if (qdict_haskey(desc, "network")) {
        QDict *network = dgl_desc_dict(desc, "network", "description");
        NetClientState *peer = dgl_isolated_peer_create(OBJECT(machine), network, s->node_name);
        qdev_prop_set_netdev(DEVICE(&soc->eth), "netdev", peer);
        object_property_set_str(OBJECT(&soc->eth), "mac",
                                dgl_desc_str(network, "mac", "network"), &error_fatal);
    }
    /* FSL_IMX6 otherwise falls back to serial_hd(i), which can bypass
     * board wiring via command line -serial even on an undeclared UART. */
    for (unsigned i = 0; i < FSL_IMX6_NUM_UARTS; i++) {
        if (i || !dgl_imx6_synthetic(desc, "uart1")) {
            soc->uart[i].pad_active = dgl_imx6_unwired;
        }
    }
    iomuxc_pinctrl = qdev_new("dgl-imx6-pinctrl");
    dgl_imx6_uart_crossings(s, soc, dgl_desc_list(desc, "crossings", "description"),
                            iomuxc_pinctrl);
    qdev_realize_and_unref(dev, NULL, &error_fatal);
    dgl_imx6_gpio_board(OBJECT(machine), soc);
    qemu_register_reset(dgl_imx6_uart_reset, s);
    for (unsigned i = 0; i < FSL_IMX6_NUM_WDTS; i++) {
        qdev_connect_gpio_out_named(DEVICE(&soc->wdt[i]), "wdog-b", 0,
                                   qemu_allocate_irq(dgl_imx6_wdog_reset, s, i));
    }
    memory_region_add_subregion(get_system_memory(), FSL_IMX6_MMDC_ADDR, machine->ram);
    if (blocks) {
        dgl_imx6_attach_blocks(soc, machine, blocks);
    }
    if (nvrams) {
        dgl_imx6_attach_nvrams(machine, nvrams);
    }
    for (unsigned bus = 0; bridged && bus < G_N_ELEMENTS(i2c); bus++) {
        for (unsigned addr = 0; addr < G_N_ELEMENTS(i2c[bus]); addr++) {
            if (i2c[bus][addr]) {
                g_autofree char *slot = g_strdup_printf("i2c%u", bus + 1);

                QDict *c = i2c[bus][addr];
                DglPadRoute *route = dgl_imx6_pads(s, iomuxc_pinctrl, c, true);

                dgl_i2c_bridge_attach(s, OBJECT(soc), soc->i2c[bus].bus, slot,
                                      dgl_desc_u32(c, "id", slot), route);
                break;
            }
        }
    }
    gpc = qdev_new("dgl-imx6-gpc-probe");
    object_property_add_child(OBJECT(soc), "gpc-probe", OBJECT(gpc));
    sysbus_realize_and_unref(SYS_BUS_DEVICE(gpc), &error_fatal);
    sysbus_mmio_map(SYS_BUS_DEVICE(gpc), 0, FSL_IMX6_GPC_ADDR + 0x08);
    mmdc = qdev_new("dgl-imx6-mmdc-probe");
    object_property_add_child(OBJECT(soc), "mmdc0-probe", OBJECT(mmdc));
    sysbus_realize_and_unref(SYS_BUS_DEVICE(mmdc), &error_fatal);
    sysbus_mmio_map(SYS_BUS_DEVICE(mmdc), 0, FSL_IMX6_MMDC0_ADDR);
    iomuxc_gpr = qdev_new("dgl-imx6-iomuxc-gpr");
    object_property_add_child(OBJECT(soc), "iomuxc-gpr", OBJECT(iomuxc_gpr));
    sysbus_realize_and_unref(SYS_BUS_DEVICE(iomuxc_gpr), &error_fatal);
    sysbus_mmio_map(SYS_BUS_DEVICE(iomuxc_gpr), 0, FSL_IMX6_IOMUXC_ADDR);
    object_property_add_child(OBJECT(soc), "iomuxc-pinctrl", OBJECT(iomuxc_pinctrl));
    sysbus_realize_and_unref(SYS_BUS_DEVICE(iomuxc_pinctrl), &error_fatal);
    sysbus_mmio_map(SYS_BUS_DEVICE(iomuxc_pinctrl), 0, FSL_IMX6_IOMUXC_ADDR + 0x03c);
    qdev_connect_gpio_out_named(iomuxc_pinctrl, "gpio6", 0,
                                qdev_get_gpio_in(DEVICE(&soc->gpio[0]), 6));
    DeviceState *enet_split = qdev_new("split-irq");
    object_property_add_child(OBJECT(soc), "enet-irq-split", OBJECT(enet_split));
    qdev_prop_set_uint16(enet_split, "num-lines", 2);
    qdev_realize_and_unref(enet_split, NULL, &error_fatal);
    qdev_connect_gpio_out(enet_split, 0,
                         qdev_get_gpio_in(DEVICE(&soc->a9mpcore), FSL_IMX6_ENET_MAC_IRQ));
    qdev_connect_gpio_out(enet_split, 1,
                         qdev_get_gpio_in_named(iomuxc_pinctrl, "enet-irq", 0));
    sysbus_connect_irq(SYS_BUS_DEVICE(&soc->eth), 0, qdev_get_gpio_in(enet_split, 0));

    apbh = qdev_new(TYPE_DGL_IMX6_APBH);
    object_property_add_child(OBJECT(soc), "apbh", OBJECT(apbh));
    sysbus_realize_and_unref(SYS_BUS_DEVICE(apbh), &error_fatal);
    sysbus_mmio_map(SYS_BUS_DEVICE(apbh), 0, FSL_IMX6_APBH_BRIDGE_DMA_ADDR);
    sysbus_connect_irq(SYS_BUS_DEVICE(apbh), 0,
        qdev_get_gpio_in(DEVICE(&soc->a9mpcore), FSL_IMX6_APBH_BRIDGE_DMA_IRQ));
    /* IPUv3H common registers start 2 MiB into each DT aperture. */
    for (unsigned i = 0; i < G_N_ELEMENTS(ipu_bases); i++) {
        DeviceState *ipu = qdev_new("dgl-imx6-ipu-probe");
        g_autofree char *name = g_strdup_printf("ipu%u", i + 1);

        object_property_add_child(OBJECT(soc), name, OBJECT(ipu));
        sysbus_realize_and_unref(SYS_BUS_DEVICE(ipu), &error_fatal);
        sysbus_mmio_map(SYS_BUS_DEVICE(ipu), 0, ipu_bases[i] + 0x200000);
    }
    caam = qdev_new("dgl-imx6-caam-probe");
    object_property_add_child(OBJECT(soc), "caam-probe", OBJECT(caam));
    sysbus_realize_and_unref(SYS_BUS_DEVICE(caam), &error_fatal);
    sysbus_mmio_map(SYS_BUS_DEVICE(caam), 0, FSL_IMX6_CAAM_ADDR);
    ocotp = qdev_new("dgl-imx6-ocotp-probe");
    object_property_add_child(OBJECT(soc), "ocotp-probe", OBJECT(ocotp));
    sysbus_realize_and_unref(SYS_BUS_DEVICE(ocotp), &error_fatal);
    sysbus_mmio_map(SYS_BUS_DEVICE(ocotp), 0, FSL_IMX6_OCOTPCTRL_ADDR);
    ssi = qdev_new("dgl-imx6-ssi-probe");
    object_property_add_child(OBJECT(soc), "ssi1-probe", OBJECT(ssi));
    sysbus_realize_and_unref(SYS_BUS_DEVICE(ssi), &error_fatal);
    sysbus_mmio_map(SYS_BUS_DEVICE(ssi), 0, FSL_IMX6_SSI1_ADDR);
    audmux = qdev_new("dgl-imx6-audmux");
    object_property_add_child(OBJECT(soc), "audmux", OBJECT(audmux));
    sysbus_realize_and_unref(SYS_BUS_DEVICE(audmux), &error_fatal);
    sysbus_mmio_map(SYS_BUS_DEVICE(audmux), 0, FSL_IMX6_AUDMUX_ADDR);
    weim = qdev_new("dgl-imx6-weim");
    object_property_add_child(OBJECT(soc), "weim", OBJECT(weim));
    sysbus_realize_and_unref(SYS_BUS_DEVICE(weim), &error_fatal);
    sysbus_mmio_map(SYS_BUS_DEVICE(weim), 0, FSL_IMX6_EIM_ADDR);
    sdma = qdev_new("dgl-imx6-sdma-probe");
    object_property_add_child(OBJECT(soc), "sdma", OBJECT(sdma));
    sysbus_realize_and_unref(SYS_BUS_DEVICE(sdma), &error_fatal);
    sysbus_mmio_map(SYS_BUS_DEVICE(sdma), 0, FSL_IMX6_SDMA_ADDR);
    usbmisc = qdev_new("dgl-imx6-usbmisc-probe");
    object_property_add_child(OBJECT(soc), "usbmisc-probe", OBJECT(usbmisc));
    sysbus_realize_and_unref(SYS_BUS_DEVICE(usbmisc), &error_fatal);
    sysbus_mmio_map(SYS_BUS_DEVICE(usbmisc), 0, FSL_IMX6_USBOH3_USB_ADDR + 0x800);
    dgl_diagnostic_mmio_init(machine);
#ifdef DGL_HAVE_IMX6_ROM
    if (disk) {
        rom_add_blob_fixed("dgl-imx6-disk-rom", dgl_imx6_rom,
                           sizeof(dgl_imx6_rom), 0);
    }
#endif
    s->num_cpus = FSL_IMX6_NUM_CPUS;
    for (unsigned i = 0; i < s->num_cpus; i++) {
        s->cpus[i] = OBJECT(&soc->cpu[i]);
        if (disk) {
            qemu_register_reset(dgl_imx6_disk_cpu_reset, s->cpus[i]);
        }
    }
}
