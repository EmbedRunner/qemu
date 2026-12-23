/* Node construction. SPDX-License-Identifier: GPL-2.0-or-later */
#include "qemu/osdep.h"
#include "exec/clocked-icount.h"
#include "qapi/error.h"
#include "qemu/error-report.h"
#include "qemu/main-loop.h"
#include "qemu/rcu.h"
#include "system/tcg.h"
#include "exec/tb-flush.h"
#include "qemu/thread.h"
#include "qemu/timer.h"
#include "qemu/units.h"
#include "qom/object.h"
#include "qom/qom-qobject.h"
#include "qobject/qbool.h"
#include "qobject/qdict.h"
#include "qobject/qjson.h"
#include "qobject/qlist.h"
#include "qobject/qnum.h"
#include "qobject/qstring.h"
#include "chardev/char.h"
#include "system/memory.h"
#include "system/address-spaces.h"
#include "hw/core/boards.h"
#include "hw/core/cpu.h"
#ifdef CONFIG_TCG
#include "accel/tcg/cpu-loop.h"
#include "exec/translation-block.h"
#include "exec/target_page.h"
#include "tcg/insn-start-words.h"
#endif
#include "hw/core/qdev-properties.h"
#include "hw/core/qdev-clock.h"
#include "hw/core/irq.h"
#include "hw/core/sysbus.h"
#include "hw/arm/armv7m.h"
#include "hw/arm/boot.h"
#include "hw/core/loader.h"
#include "hw/arm/machines-qom.h"
#include "system/reset.h"
#include "system/runstate.h"
#include "system/cpus.h"
#include "system/system.h"
#include "target/arm/arm-powerctl.h"
#include "target/arm/cpu.h"
#include "target/arm/multiprocessing.h"
#include "dgl-node.h"


#define DGL_DESC_FORMAT "digilator-node"
#define DGL_DESC_VERSION 5
#define DGL_ARENA_ALIGN (64 * KiB)

#define TYPE_DGL_IDAU "dgl-idau"
OBJECT_DECLARE_SIMPLE_TYPE(DglIDAU, DGL_IDAU)

typedef struct DglIDAURange {
    uint64_t base;
    uint64_t end;
    bool secure;
    bool exempt;
} DglIDAURange;

struct DglIDAU {
    Object parent_obj;
    GArray *ranges;
};

static void dgl_idau_check(IDAUInterface *ii, uint32_t address, int *iregion,
                           bool *exempt, bool *ns, bool *nsc)
{
    DglIDAU *idau = DGL_IDAU(ii);

    *iregion = IREGION_NOTVALID;
    *exempt = false;
    *ns = true;
    *nsc = false;
    for (unsigned i = 0; i < idau->ranges->len; i++) {
        DglIDAURange r = g_array_index(idau->ranges, DglIDAURange, i);

        if (address >= r.base && address < r.end) {
            *exempt = r.exempt;
            if (!r.exempt) {
                *iregion = i;
                *ns = !r.secure;
            }
            break;
        }
    }
}

static bool dgl_idau_subpage(IDAUInterface *ii, uint32_t base, uint32_t size)
{
    DglIDAU *idau = DGL_IDAU(ii);
    uint64_t end = (uint64_t)base + size;

    for (unsigned i = 0; i < idau->ranges->len; i++) {
        DglIDAURange r = g_array_index(idau->ranges, DglIDAURange, i);

        if ((r.base > base && r.base < end) || (r.end > base && r.end < end)) {
            return true;
        }
    }
    return false;
}

static void dgl_idau_class_init(ObjectClass *oc, const void *data)
{
    IDAUInterfaceClass *iic = IDAU_INTERFACE_CLASS(oc);

    iic->check = dgl_idau_check;
    iic->subpage = dgl_idau_subpage;
}

static void dgl_idau_finalize(Object *obj)
{
    g_array_unref(DGL_IDAU(obj)->ranges);
}

static const TypeInfo dgl_idau_type = {
    .name = TYPE_DGL_IDAU,
    .parent = TYPE_OBJECT,
    .instance_size = sizeof(DglIDAU),
    .instance_finalize = dgl_idau_finalize,
    .class_init = dgl_idau_class_init,
    .interfaces = (const InterfaceInfo[]) {
        { TYPE_IDAU_INTERFACE },
        { }
    },
};

static void dgl_idau_register_types(void)
{
    type_register_static(&dgl_idau_type);
}

type_init(dgl_idau_register_types)

static void dgl_build_permissions(DglNodeMachineState *s, QDict *desc)
{
    const QListEntry *e;

    if (qdict_haskey(desc, "idau")) {
        DglIDAU *idau = DGL_IDAU(object_new(TYPE_DGL_IDAU));

        idau->ranges = g_array_new(false, false, sizeof(DglIDAURange));
        QLIST_FOREACH_ENTRY(dgl_desc_list(desc, "idau", "description"), e) {
            QDict *d = dgl_desc_entry(e, "idau");
            DglIDAURange r = {
                .base = dgl_desc_u64(d, "base", "idau"),
                .exempt = qdict_haskey(d, "exempt") &&
                          dgl_desc_bool(d, "exempt", "idau"),
            };
            uint64_t size = dgl_desc_u64(d, "size", "idau");

            if (r.base > UINT32_MAX || !size ||
                size > (UINT64_C(1) << 32) - r.base || idau->ranges->len == 256) {
                dgl_desc_fail("idau: invalid range or more than 256 regions");
            }
            if (!r.exempt || qdict_haskey(d, "secure")) {
                r.secure = dgl_desc_bool(d, "secure", "idau");
            }
            r.end = r.base + size;
            for (unsigned i = 0; i < idau->ranges->len; i++) {
                DglIDAURange other = g_array_index(idau->ranges, DglIDAURange, i);

                if (r.base < other.end && other.base < r.end) {
                    dgl_desc_fail("idau: overlapping ranges");
                }
            }
            g_array_append_val(idau->ranges, r);
        }
        s->idau = OBJECT(idau);
        object_property_add_child(OBJECT(s), "address-attribution", s->idau);
        object_unref(s->idau);
    }
    if (qdict_haskey(desc, "memory_permissions")) {
        QLIST_FOREACH_ENTRY(dgl_desc_list(desc, "memory_permissions",
                                         "description"), e) {
            QDict *d = dgl_desc_entry(e, "memory_permissions");
            uint64_t base = dgl_desc_u64(d, "base", "memory_permissions");
            uint64_t size = dgl_desc_u64(d, "size", "memory_permissions");
            uint32_t rights = dgl_desc_u32(d, "rights", "memory_permissions");

            if (!dgl_set_memory_permissions(s, base, size, rights)) {
                dgl_desc_fail("memory_permissions: invalid range or rights");
            }
        }
        /* An empty array also enables subsequent provider updates. */
        if (!s->memory_permissions) {
            dgl_set_memory_permissions(s, 0, UINT64_C(1) << 32, 0x3f);
        }
    }
}

/* ---- Building the node ---------------------------------------------------- */

void dgl_set_properties(Object *obj, QDict *props, const char *path)
{
    for (const QDictEntry *e = qdict_first(props); e; e = qdict_next(props, e)) {
        Error *err = NULL;
        QObject *value = qdict_entry_value(e);

        switch (qobject_type(value)) {
        case QTYPE_QSTRING:
        case QTYPE_QNUM:
        case QTYPE_QBOOL:
            break;
        default:
            dgl_desc_fail("%s: property \"%s\" must be a string, integer or boolean",
                          path, qdict_entry_key(e));
        }
        if (!object_property_set_qobject(obj, qdict_entry_key(e), value, &err)) {
            error_prepend(&err, "dgl-node: %s: %s: ", dgl_desc_name, path);
            error_report_err(err);
            exit(1);
        }
    }
}

static DeviceState *dgl_device(DglNodeMachineState *s, const char *path)
{
    DeviceState *dev = g_hash_table_lookup(s->devices, path);

    if (!dev) {
        dgl_desc_fail("\"%s\" is not a CPU or a device of this node", path);
    }
    return dev;
}

/*
 * A GPIO input: line N of the named list "gpio" if given, else unnamed GPIO
 * input N (the armv7m container's are the NVIC lines, a Cortex-A CPU's are
 * IRQ, FIQ, VIRQ, VFIQ, ...).
 */
static qemu_irq dgl_input(DglNodeMachineState *s, QDict *ref, const char *what)
{
    const char *path = dgl_desc_str(ref, "device", what);
    uint32_t line = dgl_desc_u32(ref, "line", what);
    const char *gpio = dgl_desc_opt_str(ref, "gpio", what);
    DeviceState *dev = dgl_device(s, path);
    g_autofree char *prop = g_strdup_printf("%s[%u]", gpio ?: "unnamed-gpio-in", line);

    if (!object_property_find(OBJECT(dev), prop)) {
        dgl_desc_fail("%s: %s has no input line %s", what, path, prop);
    }
    return qdev_get_gpio_in_named(dev, gpio, line);
}

/*
 * A GPIO output: line N of the named list "gpio" if given, else sysbus IRQ N
 * of a sysbus device or unnamed GPIO output N of another device (a CPU's
 * generic timer outputs).
 */
static DglOutput *dgl_output(DglNodeMachineState *s, QDict *ref, const char *what)
{
    const char *path = dgl_desc_str(ref, "device", what);
    uint32_t line = dgl_desc_u32(ref, "line", what);
    const char *gpio = dgl_desc_opt_str(ref, "gpio", what);
    DeviceState *dev = dgl_device(s, path);
    g_autofree char *key = g_strdup_printf("%s#%s#%u", path, gpio ?: "", line);
    DglOutput *o = g_hash_table_lookup(s->outputs, key);
    const char *list = gpio;
    g_autofree char *prop = NULL;

    if (o) {
        return o;
    }
    if (!list) {
        list = object_dynamic_cast(OBJECT(dev), TYPE_SYS_BUS_DEVICE) ?
            SYSBUS_DEVICE_GPIO_IRQ : "unnamed-gpio-out";
    }
    prop = g_strdup_printf("%s[%u]", list, line);
    if (!object_property_find(OBJECT(dev), prop)) {
        dgl_desc_fail("%s: %s has no output line %s", what, path, prop);
    }
    o = g_new0(DglOutput, 1);
    o->s = s;
    o->dev = dev;
    o->gpio = g_strdup(gpio);
    o->line = line;
    o->level = -1;
    o->sinks = g_array_new(false, false, sizeof(qemu_irq));
    o->crossings = g_array_new(false, false, sizeof(uint32_t));
    g_hash_table_insert(s->outputs, g_steal_pointer(&key), o);
    return o;
}

/* Connects every output: directly when it has one local sink, else via a handler. */
static void dgl_connect_outputs(DglNodeMachineState *s)
{
    GHashTableIter it;
    gpointer value;

    g_hash_table_iter_init(&it, s->outputs);
    while (g_hash_table_iter_next(&it, NULL, &value)) {
        DglOutput *o = value;
        qemu_irq irq;

        if (o->sinks->len == 1 && o->crossings->len == 0) {
            irq = g_array_index(o->sinks, qemu_irq, 0);
        } else {
            irq = qemu_allocate_irq(dgl_output_handler, o, 0);
        }
        if (!o->gpio && object_dynamic_cast(OBJECT(o->dev), TYPE_SYS_BUS_DEVICE)) {
            sysbus_connect_irq(SYS_BUS_DEVICE(o->dev), o->line, irq);
        } else {
            qdev_connect_gpio_out_named(o->dev, o->gpio, o->line, irq);
        }
    }
}

/*
 * Maps the addresses listed in d[key] (optional) as further aliases of
 * target[offset, offset + size) (DGL-48), e.g. flash at 0x0800_0000 also
 * seen at 0.
 */
static void dgl_map_alias_list(DglNodeMachineState *s, QList *list, const char *path,
                               MemoryRegion *target, uint64_t offset, uint64_t size,
                               bool read_only)
{
    const QListEntry *e;
    unsigned n = 0;
    QLIST_FOREACH_ENTRY(list, e) {
        QNum *num = qobject_to(QNum, qlist_entry_obj(e));
        MemoryRegion *mr = g_new0(MemoryRegion, 1);
        g_autofree char *name = g_strdup_printf("%s.alias%u", path, n++);
        uint64_t addr;

        if (!num || !qnum_get_try_uint(num, &addr)) {
            dgl_desc_fail("%s: aliases must hold addresses", path);
        }
        memory_region_init_alias(mr, OBJECT(s), name, target, offset, size);
        memory_region_set_readonly(mr, read_only);
        memory_region_add_subregion(get_system_memory(), addr, mr);
        if (addr == 0) {
            s->zero_alias = mr;
        }
    }
}

static void dgl_map_aliases(DglNodeMachineState *s, QDict *d, const char *key,
                            const char *path, MemoryRegion *target, uint64_t offset,
                            uint64_t size, bool read_only)
{
    if (qdict_haskey(d, key)) {
        dgl_map_alias_list(s, dgl_desc_list(d, key, path), path, target, offset,
                           size, read_only);
    }
}

static MemoryRegion *dgl_arena(DglNodeMachineState *s, MachineState *machine, uint64_t size)
{
    MachineClass *mc = MACHINE_GET_CLASS(machine);
    bool own_backend = machine->memdev &&
        g_strcmp0(object_get_canonical_path_component(OBJECT(machine->memdev)),
                  mc->default_ram_id) != 0;

    if (size % DGL_ARENA_ALIGN) {
        dgl_desc_fail("arena size 0x%" PRIx64 " is not a multiple of 64 KiB", size);
    }
    if (machine->ram && machine->ram_size >= size) {
        return machine->ram;
    }
    if (own_backend) {
        error_report("dgl-node: the RAM arena needs 0x%" PRIx64 " bytes, but the "
                     "memory backend has 0x%" PRIx64, size, (uint64_t)machine->ram_size);
        exit(1);
    }
    /*
     * The default RAM block is too small for this node: allocate a private
     * one (a NULL owner registers it for migration globally; the machine is
     * not a device).
     */
    memory_region_init_ram(&s->private_arena, NULL, "dgl.arena", size, &error_fatal);
    return &s->private_arena;
}

/*
 * A native controller owns the decode. Disabling the view exposes the
 * underlying proxy again, including its access checks and fault behavior.
 */
static void dgl_ram_enable(void *opaque, int n, int level)
{
    memory_region_set_enabled(opaque, level != 0);
}

/* Maps the memories; returns the boot memory (first read-only one, else first). */
static void dgl_build_memories(DglNodeMachineState *s, MachineState *machine, QDict *arena,
                               uint64_t version, hwaddr *boot_base,
                               uint64_t *boot_size)
{
    MemoryRegion *sysmem = get_system_memory();
    uint64_t arena_size = dgl_desc_u64(arena, "size", "arena");
    MemoryRegion *ram = dgl_arena(s, machine, arena_size);
    QList *memories = dgl_desc_list(arena, "memories", "arena");
    const QListEntry *e;
    bool have_boot = false, boot_ro = false;

    QLIST_FOREACH_ENTRY(memories, e) {
        QDict *m = dgl_desc_entry(e, "arena.memories");
        const char *path = dgl_desc_str(m, "path", "memory");
        uint64_t base = dgl_desc_u64(m, "base", path);
        uint64_t size = dgl_desc_u64(m, "size", path);
        uint64_t offset = dgl_desc_u64(m, "offset", path);
        bool read_only = dgl_desc_bool(m, "read_only", path);
        MemoryRegion *mr = g_new0(MemoryRegion, 1);
        MemoryRegion *target = ram;
        DglMemory *mem = g_new0(DglMemory, 1);

        if (offset % DGL_ARENA_ALIGN || size == 0 || offset > arena_size ||
            size > arena_size - offset) {
            dgl_desc_fail("%s: slice 0x%" PRIx64 "+0x%" PRIx64 " does not fit the 0x%"
                          PRIx64 "-byte arena at a 64 KiB-aligned offset",
                          path, offset, size, arena_size);
        }
        mem->base = base;
        mem->size = size;
        mem->read_only = read_only;
        mem->physical = mr;
        if (qdict_haskey(m, "system_rom")) {
            s->has_system_rom |= dgl_desc_bool(m, "system_rom", path);
        }
        if (!g_hash_table_insert(s->memories, g_strdup(path), mem)) {
            dgl_desc_fail("%s: duplicate memory path", path);
        }
        if (qdict_haskey(m, "write_region")) {
            DglProxyRegion *r = g_new0(DglProxyRegion, 1);
            g_autofree char *name = g_strdup_printf("%s.writes", path);

            r->s = s;
            r->id = dgl_desc_u32(m, "write_region", path);
            r->base = base;
            r->offset = offset;
            r->memory = mem;
            r->fault_on_error = true;
            memory_region_init_rom_device_view(&r->mr, ram, &dgl_proxy_ops,
                                               r, name);
            mem->writes = r;
            target = &r->mr;
        }
        /* Ordinary read-only aliases still discard guest stores. */
        memory_region_init_alias(mr, OBJECT(s), path, target, offset, size);
        if (qdict_haskey(m, "enable_line")) {
            uint32_t line = dgl_desc_u32(m, "enable_line", path);
            qemu_irq in;

            if (version < 5 || read_only || mem->writes || !base ||
                qdict_haskey(m, "aliases")) {
                dgl_desc_fail("%s: expected one writable RAM view", path);
            }
            if (!s->ram_overlays) {
                s->ram_overlays = g_ptr_array_new();
            }
            memory_region_set_enabled(mr, false);
            memory_region_add_subregion_overlap(sysmem, base, mr, 1);
            g_ptr_array_add(s->ram_overlays, mr);
            in = qemu_allocate_irq(dgl_ram_enable, mr, 0);
            if (!g_hash_table_insert(s->crossing_in, GUINT_TO_POINTER(line),
                                     in)) {
                dgl_desc_fail("%s: duplicate RAM enable line %u", path, line);
            }
            continue;
        }
        memory_region_set_readonly(mr, read_only && !mem->writes);
        memory_region_add_subregion(sysmem, base, mr);
        dgl_map_aliases(s, m, "aliases", path, target, offset, size,
                       read_only && !mem->writes);

        if (!have_boot || (read_only && !boot_ro)) {
            *boot_base = base;
            *boot_size = size;
            have_boot = true;
            boot_ro = read_only;
        }
    }
}

/*
 * boot.images: raw files (a boot ROM next to the firmware, DGL-160.1). Each is
 * a ROM blob, so QEMU copies it into memory again at every system reset. They
 * go into core 0's address space, as armv7m_load_kernel puts the firmware, so
 * QEMU's own overlap check sees both. The core checked before the engine
 * started that each fits its memory ("limit") and overlaps nothing.
 */
static void dgl_load_images(AddressSpace *as, QList *images)
{
    const QListEntry *e;

    QLIST_FOREACH_ENTRY(images, e) {
        QDict *image = dgl_desc_entry(e, "boot.images");
        const char *file = dgl_desc_str(image, "file", "boot image");
        uint64_t addr = dgl_desc_u64(image, "addr", file);
        uint64_t limit = dgl_desc_u64(image, "limit", file);

        if (load_image_targphys_as(file, addr, limit, as, NULL) < 0) {
            dgl_desc_fail("boot image %s: cannot load %" PRIu64 " bytes at most at 0x%"
                          PRIx64, file, limit, addr);
        }
    }
}

/* Default HCLK for legacy descriptions and CPUs without a clock wire. */
#define DGL_DEFAULT_HCLK_HZ 168000000

void dgl_warm_reset(void *opaque, int line, int level)
{
    if (level) {
        /*
         * Native reset effects precede the pulse. Finish the current reply
         * before resetting the CPUs and QEMU devices.
         */
        qemu_system_reset_request(SHUTDOWN_CAUSE_SUBSYSTEM_RESET);
    }
}

/* Reset handler of an M-profile core after the first (see armv7m_load_kernel). */
static void dgl_reset_cpu(void *opaque)
{
    cpu_reset(CPU(opaque));
}

/*
 * M profile: one armv7m container (CPU + NVIC + SysTick) per core. Each
 * container's view overlays the shared system memory with its own private
 * peripheral bus, so the cores share memory and devices but not their NVICs.
 * QEMU numbers the CPUs in creation order, which is the description's order.
 */
static void dgl_build_armv7m(DglNodeMachineState *s, QDict *cpu)
{
    const char *path = dgl_desc_str(cpu, "path", "cpu");
    unsigned n = s->num_armv7m;
    ARMv7MState *container;
    DeviceState *armv7m;
    g_autofree char *name = NULL;
    Clock *hclk;
    Clock *refclk;

    if (n >= DGL_MAX_CPUS) {
        dgl_desc_fail("cpus: at most %d CPUs", DGL_MAX_CPUS);
    }
    if (g_hash_table_contains(s->devices, path)) {
        dgl_desc_fail("%s: duplicate path", path);
    }
    container = &s->armv7m[n];
    name = n == 0 ? g_strdup("armv7m") : g_strdup_printf("armv7m%u", n);
    object_initialize_child(OBJECT(s), name, container, TYPE_ARMV7M);
    armv7m = DEVICE(container);
    qdev_init_gpio_in_named_with_opaque(armv7m, dgl_run_input, s, "dgl-run", 1);
    qdev_init_gpio_in_named(armv7m, dgl_warm_reset, "dgl-warm-reset", 1);
    dgl_set_properties(OBJECT(armv7m), dgl_desc_dict(cpu, "properties", path), path);
    if (s->start_delayed) {
        /* Held in reset until boot.start_ns (dgl_start_cb). */
        object_property_set_bool(OBJECT(armv7m), "start-powered-off", true, &error_abort);
    }
    if (s->clocked) {
        const char *type = dgl_desc_str(dgl_desc_dict(cpu, "properties", path),
                                        "cpu-type", path);
        if (strcmp(type, "cortex-m3-arm-cpu") &&
            strcmp(type, "cortex-m4-arm-cpu") &&
            strcmp(type, "cortex-m33-arm-cpu")) {
            dgl_desc_fail("clocked timing requires Cortex-M3, M4 or M33");
        }
        object_property_set_bool(OBJECT(armv7m), "stop-on-no-cpu-clock",
                                 true, &error_abort);
        icount_clocked_init(DGL_DEFAULT_HCLK_HZ, &error_fatal);
    }
    hclk = clock_new(OBJECT(container), "hclk");
    clock_set_hz(hclk, DGL_DEFAULT_HCLK_HZ);
    s->cpu_clocks[n] = hclk;

    refclk = clock_new(OBJECT(container), "hclk-div");
    clock_set_mul_div(refclk, DGL_SYSTICK_REF_DIVISOR, 1);
    clock_set_source(refclk, hclk);
    qdev_connect_clock_in(armv7m, "cpuclk", hclk);
    qdev_connect_clock_in(armv7m, "refclk", refclk);
    /*
     * A container takes its memory as a subregion, and a region has one
     * container: core 0 gets system memory itself, later cores an alias of all
     * of it (which follows regions mapped into system memory afterwards).
     */
    if (n == 0) {
        object_property_set_link(OBJECT(container), "memory", OBJECT(get_system_memory()),
                                 &error_abort);
    } else {
        g_autofree char *view = g_strdup_printf("armv7m%u-memory", n);

        memory_region_init_alias(&s->armv7m_view[n], OBJECT(s), view, get_system_memory(),
                                 0, UINT64_MAX);
        object_property_set_link(OBJECT(container), "memory", OBJECT(&s->armv7m_view[n]),
                                 &error_abort);
    }
    if (s->idau) {
        object_property_set_link(OBJECT(armv7m), "idau", s->idau, &error_fatal);
    }
    sysbus_realize(SYS_BUS_DEVICE(container), &error_fatal);
    if (s->idau && !container->cpu->idau) {
        dgl_desc_fail("%s: CPU does not support IDAU attribution", path);
    }
    if (s->memory_permissions) {
        container->cpu->m_bus_permissions = dgl_bus_permissions;
        container->cpu->m_bus_fault = dgl_bus_fault;
        container->cpu->m_bus_opaque = s;
    }
    g_hash_table_insert(s->devices, g_strdup(path), armv7m);
    s->num_armv7m = n + 1;
}

/*
 * The CPUs: version 1 has one "cpu" (armv7m), version 2 a list "cpus" of
 * either armv7m containers (M profile) or Cortex-A CPU objects (A profile),
 * never both. Returns true for the M profile.
 */
static bool dgl_build_cpus(DglNodeMachineState *s, QDict *desc, uint64_t version)
{
    QList *cpus;
    const QListEntry *e;
    bool m_profile = false;
    unsigned n = 0, n_m = 0;

    if (version == 1) {
        QDict *cpu = dgl_desc_dict(desc, "cpu", "description");

        if (strcmp(dgl_desc_str(cpu, "type", "cpu"), TYPE_ARMV7M) != 0) {
            dgl_desc_fail("cpu: version 1 supports only \"%s\"", TYPE_ARMV7M);
        }
        dgl_build_armv7m(s, cpu);
        return true;
    }
    cpus = dgl_desc_list(desc, "cpus", "description");
    QLIST_FOREACH_ENTRY(cpus, e) {
        QDict *cpu = dgl_desc_entry(e, "cpus");

        if (strcmp(dgl_desc_str(cpu, "type", "cpu"), TYPE_ARMV7M) == 0) {
            n_m++;
        }
        n++;
    }
    if (s->clocked && (n != 1 || n_m != 1)) {
        dgl_desc_fail("clocked timing requires a single Cortex-M CPU per node");
    }
    if (n == 0) {
        dgl_desc_fail("cpus: needs at least one CPU");
    }
    if (n > DGL_MAX_CPUS) {
        dgl_desc_fail("cpus: at most %d CPUs", DGL_MAX_CPUS);
    }
    m_profile = n_m > 0;
    if (m_profile && n_m != n) {
        dgl_desc_fail("cpus: \"%s\" CPUs cannot share a node with Cortex-A CPUs",
                      TYPE_ARMV7M);
    }
    QLIST_FOREACH_ENTRY(cpus, e) {
        if (m_profile) {
            dgl_build_armv7m(s, dgl_desc_entry(e, "cpus"));
        } else {
            dgl_a_build_cpu(s, dgl_desc_entry(e, "cpus"));
        }
    }
    return m_profile;
}

/*
 * Maps the device's MMIO regions: "mmio" is the guest address of region 0
 * (version 1) or a list with one address per region index (version 2;
 * both forms are accepted). "mmio_aliases" are further addresses of region 0;
 * "mmio_region_aliases" is a list of alias lists indexed by region.
 */
static void dgl_map_mmio(DglNodeMachineState *s, QDict *d, const char *path,
                         SysBusDevice *sbd)
{
    QObject *mmio = qdict_get(d, "mmio");
    QList *list;
    const QListEntry *e;
    int n = 0;

    if (!mmio) {
        return;
    }
    if (qobject_type(mmio) == QTYPE_QNUM) {
        list = qlist_new();
        qlist_append_obj(list, qobject_ref(mmio));
    } else {
        list = qobject_ref(dgl_desc_list(d, "mmio", path));
    }
    QLIST_FOREACH_ENTRY(list, e) {
        QNum *num = qobject_to(QNum, qlist_entry_obj(e));
        uint64_t addr;

        if (!num || !qnum_get_try_uint(num, &addr)) {
            dgl_desc_fail("%s: \"mmio\" must hold addresses", path);
        }
        if (!sysbus_has_mmio(sbd, n)) {
            dgl_desc_fail("%s: \"%s\" has no MMIO region %d", path,
                          object_get_typename(OBJECT(sbd)), n);
        }
        sysbus_mmio_map(sbd, n, addr);
        n++;
    }
    qobject_unref(list);
    if (n > 0) {
        MemoryRegion *mr = sysbus_mmio_get_region(sbd, 0);

        dgl_map_aliases(s, d, "mmio_aliases", path, mr, 0, memory_region_size(mr), false);
    }
    if (qdict_haskey(d, "mmio_region_aliases")) {
        int region = 0;
        QLIST_FOREACH_ENTRY(dgl_desc_list(d, "mmio_region_aliases", path), e) {
            QList *aliases = qobject_to(QList, qlist_entry_obj(e));
            MemoryRegion *mr;
            g_autofree char *region_path = g_strdup_printf("%s.mmio%d", path, region);
            if (!aliases || region >= n) {
                dgl_desc_fail("%s: invalid mmio_region_aliases entry %d", path, region);
            }
            mr = sysbus_mmio_get_region(sbd, region++);
            dgl_map_alias_list(s, aliases, region_path, mr, 0, memory_region_size(mr), false);
        }
    }
}

static void dgl_build_device(DglNodeMachineState *s, QDict *d)
{
    const char *path = dgl_desc_str(d, "path", "device");
    const char *type = dgl_desc_str(d, "type", path);
    ObjectClass *oc = object_class_by_name(type);
    DeviceState *dev;
    Error *err = NULL;

    if (!oc || object_class_is_abstract(oc) ||
        !object_class_dynamic_cast(oc, TYPE_SYS_BUS_DEVICE)) {
        dgl_desc_fail("%s: \"%s\" is not a sysbus device type in this QEMU", path, type);
    }
    if (g_hash_table_contains(s->devices, path)) {
        dgl_desc_fail("%s: duplicate path", path);
    }
    dev = qdev_new(type);
    object_property_add_child(OBJECT(s), path, OBJECT(dev));
    dgl_set_properties(OBJECT(dev), dgl_desc_dict(d, "properties", path), path);

    if (qdict_haskey(d, "chardev")) {
        const char *id = dgl_desc_str(d, "chardev", path);

        if (!qemu_chr_find(id)) {
            warn_report("dgl-node: %s is not connected: no chardev '%s' "
                        "(add -chardev <backend>,id=%s)", path, id, id);
        } else if (!object_property_set_str(OBJECT(dev), "chardev", id, &err)) {
            error_prepend(&err, "dgl-node: %s: ", path);
            error_report_err(err);
            exit(1);
        }
    }
    if (!sysbus_realize_and_unref(SYS_BUS_DEVICE(dev), &err)) {
        error_prepend(&err, "dgl-node: %s (%s): ", path, type);
        error_report_err(err);
        exit(1);
    }
    dgl_map_mmio(s, d, path, SYS_BUS_DEVICE(dev));
    g_hash_table_insert(s->devices, g_strdup(path), dev);
}

static void dgl_build_proxy_regions(DglNodeMachineState *s, QList *regions)
{
    const QListEntry *e;

    QLIST_FOREACH_ENTRY(regions, e) {
        QDict *d = dgl_desc_entry(e, "proxy_regions");
        DglProxyRegion *r = g_new0(DglProxyRegion, 1);
        uint64_t size;
        g_autofree char *name = NULL;

        r->s = s;
        r->id = dgl_desc_u32(d, "id", "proxy region");
        name = g_strdup_printf("dgl.proxy%u", r->id);
        r->base = dgl_desc_u64(d, "base", name);
        r->fault_on_error = qdict_haskey(d, "fault_on_error") &&
                            dgl_desc_bool(d, "fault_on_error", name);
        r->split_word_pairs = s->num_armv7m &&
                              qdict_haskey(d, "split_word_pairs") &&
                              dgl_desc_bool(d, "split_word_pairs", name);
        size = dgl_desc_u64(d, "size", name);
        if (size == 0) {
            dgl_desc_fail("%s: size must not be 0", name);
        }
        memory_region_init_io(&r->mr, OBJECT(s), &dgl_proxy_ops, r, name, size);
        memory_region_add_subregion(get_system_memory(), r->base, &r->mr);
        /*
         * An M-profile container shadows board memory throughout the PPB.
         * Expose explicitly fitted external PPB devices above its fallback,
         * leaving internal core registers and unassigned addresses alone.
         */
        if (s->num_armv7m && r->base >= 0xe0040000 &&
            r->base < 0xe0100000 && size <= 0xe0100000 - r->base) {
            r->external_ppb = true;
            for (unsigned i = 0; i < s->num_armv7m; i++) {
                MemoryRegion *view = g_new0(MemoryRegion, 1);
                g_autofree char *label = g_strdup_printf("%s.ppb%u", name, i);

                memory_region_init_alias(view, OBJECT(s), label, &r->mr,
                                         0, size);
                memory_region_add_subregion_overlap(&s->armv7m[i].container,
                                                    r->base, view, 0);
            }
        }
        if (qdict_haskey(d, "aliases")) {
            const QListEntry *alias;
            uint32_t view = 0;

            QLIST_FOREACH_ENTRY(dgl_desc_list(d, "aliases", name), alias) {
                DglProxyRegion *a = g_new0(DglProxyRegion, 1);
                QNum *num = qobject_to(QNum, qlist_entry_obj(alias));
                g_autofree char *label = g_strdup_printf("%s.alias%u", name, view);

                if (!num || !qnum_get_try_uint(num, &a->base)) {
                    dgl_desc_fail("%s: aliases must hold addresses", name);
                }
                if (view == UINT16_MAX) {
                    dgl_desc_fail("%s: too many alias windows", name);
                }
                a->s = s;
                a->id = r->id;
                a->view = ++view;
                a->fault_on_error = r->fault_on_error;
                a->split_word_pairs = r->split_word_pairs;
                memory_region_init_io(&a->mr, OBJECT(s), &dgl_proxy_ops, a,
                                      label, size);
                memory_region_add_subregion(get_system_memory(), a->base, &a->mr);
                if (a->base == 0) {
                    s->zero_alias = &a->mr;
                }
            }
        }
    }
}

static void dgl_build_wires(DglNodeMachineState *s, QList *wires)
{
    const QListEntry *e;

    QLIST_FOREACH_ENTRY(wires, e) {
        QDict *w = dgl_desc_entry(e, "wires");
        DglOutput *o = dgl_output(s, dgl_desc_dict(w, "from", "wire"), "wire");
        qemu_irq in = dgl_input(s, dgl_desc_dict(w, "to", "wire"), "wire");

        g_array_append_val(o->sinks, in);
    }
}

static void dgl_build_crossings(DglNodeMachineState *s, QList *crossings)
{
    const QListEntry *e;

    QLIST_FOREACH_ENTRY(crossings, e) {
        QDict *c = dgl_desc_entry(e, "crossings");
        uint32_t id = dgl_desc_u32(c, "id", "crossing");
        g_autofree char *what = g_strdup_printf("crossing %u", id);
        const char *type = dgl_desc_str(c, "type", what);

        if (strcmp(type, "signal") == 0 && qdict_haskey(c, "input")) {
            qemu_irq in = dgl_input(s, dgl_desc_dict(c, "input", what), what);

            if (!g_hash_table_insert(s->crossing_in, GUINT_TO_POINTER(id), in)) {
                dgl_desc_fail("%s: duplicate id", what);
            }
        } else if (strcmp(type, "signal") == 0 && qdict_haskey(c, "output")) {
            DglOutput *o = dgl_output(s, dgl_desc_dict(c, "output", what), what);

            g_array_append_val(o->crossings, id);
        } else if (strcmp(type, "uart") != 0) {
            /* UARTs are chardevs (dgl_build_uart_crossings); buses are not bridged yet. */
            warn_report("dgl-node: %s (%s, %s) is not supported yet and is ignored",
                        what, type, qdict_get_try_str(c, "local") ?: "?");
        }
    }
}

/*
 * UART crossings (before the devices, which connect to the chardevs by id):
 * the crossing's chardev is a dgl-uart bridged over the link, unless the
 * command line created it (a host endpoint routed by QEMU itself). Without a
 * link (standalone) the device stays unconnected. Version 1 descriptions and
 * entries without "chardev" (before DGL-65) have nothing to bridge.
 */
static void dgl_build_uart_crossings(DglNodeMachineState *s, QList *crossings)
{
    const QListEntry *e;

    QLIST_FOREACH_ENTRY(crossings, e) {
        QDict *c = dgl_desc_entry(e, "crossings");
        uint32_t id = dgl_desc_u32(c, "id", "crossing");
        g_autofree char *what = g_strdup_printf("crossing %u", id);
        const char *chardev;

        if (strcmp(dgl_desc_str(c, "type", what), "uart") != 0) {
            continue;
        }
        chardev = dgl_desc_opt_str(c, "chardev", what);
        if (!chardev || qemu_chr_find(chardev) || !(s->link_name && *s->link_name)) {
            continue;
        }
        dgl_uart_create(s, chardev, id);
    }
}

void dgl_build(DglNodeMachineState *s, MachineState *machine, QDict *desc)
{
    const char *format = dgl_desc_str(desc, "format", "description");
    uint64_t version = dgl_desc_u64(desc, "version", "description");
    QList *devices;
    const QListEntry *e;
    hwaddr boot_base = 0;
    uint64_t boot_size = 0;
    QDict *boot = NULL;
    const char *boot_kind = "firmware";
    bool m_profile;
    const char *soc = dgl_desc_opt_str(desc, "soc", "description");

    if (strcmp(format, DGL_DESC_FORMAT) != 0 || version < 1 ||
        version > DGL_DESC_VERSION) {
        dgl_desc_fail("unsupported description \"%s\" version %" PRIu64
                      " (this QEMU reads \"%s\" versions 1 to %d)",
                      format, version, DGL_DESC_FORMAT, DGL_DESC_VERSION);
    }
    if (version == 4) {
        if (!soc || strcmp(soc, "imx6q")) {
            dgl_desc_fail("v4 requires an i.MX6Q aggregate");
        }
    } else if (version == 3) {
        if (!soc || strcmp(soc, "imx6q") ||
            !qdict_haskey(desc, "ethernet") ||
            qdict_haskey(desc, "network")) {
            dgl_desc_fail("v3 requires a direct i.MX6Q Ethernet cable");
        }
    } else if (qdict_haskey(desc, "ethernet")) {
        dgl_desc_fail("direct Ethernet requires description version 3");
    }
    s->node_name = g_strdup(dgl_desc_str(desc, "node", "description"));
    if (version >= 2) {
        boot = dgl_desc_dict(desc, "boot", "description");
        boot_kind = dgl_desc_str(boot, "kind", "boot");
    }

    if (soc) {
        if (version < 2 || strcmp(soc, "imx6q")) {
            dgl_desc_fail("description: unsupported SoC \"%s\"", soc);
        }
        dgl_imx6_build(s, machine, desc, boot);
        dgl_node_open_link(s);
        if (!dgl_link_lockstep(s->link)) {
            dgl_desc_fail("imx6q: link must use lockstep");
        }
        dgl_snapshot_init(s);
        if (strcmp(boot_kind, "imx6-disk")) {
            dgl_a_boot_linux(s, machine, boot, true);
        }
        return;
    }

    if (qdict_haskey(desc, "blocks") &&
        !qlist_empty(dgl_desc_list(desc, "blocks", "description"))) {
        dgl_desc_fail("description: block attachments require imx6q");
    }
    if (qdict_haskey(desc, "nvrams") &&
        !qlist_empty(dgl_desc_list(desc, "nvrams", "description"))) {
        dgl_desc_fail("description: nvram attachments require imx6q");
    }

    if (boot && qdict_haskey(boot, "start_ns")) {
        s->start_ns = dgl_desc_u64(boot, "start_ns", "boot");
        s->start_delayed = s->start_ns > 0;
    }
    dgl_build_memories(s, machine, dgl_desc_dict(desc, "arena", "description"),
                       version, &boot_base, &boot_size);
    dgl_build_permissions(s, desc);
    m_profile = dgl_build_cpus(s, desc, version);
    if (!m_profile && (s->idau || s->memory_permissions)) {
        dgl_desc_fail("description: CPU bus protection requires M-profile CPUs");
    }
    if (strcmp(boot_kind, "firmware") == 0 && !m_profile) {
        dgl_desc_fail("boot: kind \"firmware\" needs an \"%s\" CPU", TYPE_ARMV7M);
    } else if (strcmp(boot_kind, "linux") == 0 && m_profile) {
        dgl_desc_fail("boot: kind \"linux\" needs Cortex-A CPUs, not \"%s\"",
                      TYPE_ARMV7M);
    } else if (strcmp(boot_kind, "firmware") != 0 && strcmp(boot_kind, "linux") != 0) {
        dgl_desc_fail("boot: unknown kind \"%s\" (\"firmware\" or \"linux\")", boot_kind);
    }
    if (s->start_delayed && !m_profile) {
        dgl_desc_fail("boot: \"start_ns\" is supported for firmware nodes only");
    }
    if (s->start_delayed) {
        s->start_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, dgl_start_cb, s);
        timer_mod(s->start_timer, MIN(s->start_ns, (uint64_t)INT64_MAX));
    }
    dgl_build_uart_crossings(s, dgl_desc_list(desc, "crossings", "description"));
    devices = dgl_desc_list(desc, "devices", "description");
    QLIST_FOREACH_ENTRY(devices, e) {
        dgl_build_device(s, dgl_desc_entry(e, "devices"));
    }
    dgl_build_proxy_regions(s, dgl_desc_list(desc, "proxy_regions", "description"));
    dgl_build_wires(s, dgl_desc_list(desc, "wires", "description"));
    dgl_build_crossings(s, dgl_desc_list(desc, "crossings", "description"));
    dgl_connect_outputs(s);

    if (s->link_name && *s->link_name) {
        dgl_node_open_link(s);
    }
    dgl_snapshot_init(s);
    if (!m_profile) {
        dgl_a_boot_linux(s, machine, boot, false);
        return;
    }
    if (boot && qdict_haskey(boot, "memory")) {
        const char *path = dgl_desc_str(boot, "memory", "boot");
        DglMemory *mem = g_hash_table_lookup(s->memories, path);

        if (!mem) {
            dgl_desc_fail("boot: \"%s\" is not a memory of this node", path);
        }
        boot_base = mem->base;
        boot_size = mem->size;
    }
    if (boot_size > INT_MAX) {
        boot_size = INT_MAX;
    }
    /* Loads the firmware once (shared memory) and registers core 0's reset. */
    armv7m_load_kernel(s->armv7m[0].cpu,
                       machine->kernel_filename ?:
                       (boot ? dgl_desc_opt_str(boot, "kernel", "boot") : NULL),
                       boot_base, boot_size);
    /* CPU objects are not reset with the machine: register the other cores. */
    for (unsigned i = 1; i < s->num_armv7m; i++) {
        qemu_register_reset(dgl_reset_cpu, s->armv7m[i].cpu);
    }
    if (boot && qdict_haskey(boot, "images")) {
        dgl_load_images(CPU(s->armv7m[0].cpu)->as, dgl_desc_list(boot, "images", "boot"));
    }
}

