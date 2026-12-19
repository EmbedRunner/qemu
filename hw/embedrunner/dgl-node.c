/*
 * EmbedRunner node machine.
 *
 * Builds a Cortex-M or Cortex-A node from a node description written by the
 * EmbedRunner core (docs/link-protocol.md §9, "Node description"):
 *
 *   -machine dgl-node,desc=<file.json>[,link=<name>][,memory-backend=<id>]
 *
 * The description lists the CPUs (an armv7m container, or Cortex-A CPU
 * objects built by dgl-node-a.c), the memories (aliases into one RAM arena),
 * QEMU devices created by type name, the signal wiring between them, the
 * MMIO proxy regions forwarded to the core over the link, the crossing table
 * that maps link line ids to QEMU signal lines, and how the node boots
 * (firmware via armv7m_load_kernel, or Linux via arm_load_kernel).
 *
 * Without desc=, the machine builds the fixed M0 layout (flash at 0, SRAM at
 * 0x2000_0000, one proxy region 0 at proxy-base/proxy-size, NVIC with 96
 * lines, SetIrq line N = NVIC input N):
 *
 *   -machine dgl-node,link=<name>,proxy-base=0x40000000,proxy-size=0x1000
 *
 * Without link=, proxy regions read as zero and ignore writes, so a node can
 * boot firmware standalone.
 *
 * Guest RAM: memories are aliases into one RAM arena, machine->ram
 * (docs/link-protocol.md §8). The EmbedRunner core shares the arena zero-copy
 * by creating it and passing
 *
 *   -object memory-backend-dgl-shm,id=ram0,name=<object>,size=<arena size>
 *   -machine dgl-node,...,memory-backend=ram0
 *
 * Without memory-backend=, QEMU allocates a private arena.
 *
 * Virtual time (DGL-46): every MMIO request and SignalOut carries
 * QEMU_CLOCK_VIRTUAL in ns, and the core arms timers on that clock with
 * ScheduleTimer / CancelTimer; an expired timer is reported as TimerFired
 * from its callback (BQL held).
 *
 * Sync effects (DGL-69, protocol v3): the frames an MMIO access causes (IRQ
 * changes, timers) come with the reply and are applied by the vCPU thread
 * before the access returns, so the guest never runs ahead of them. When the
 * core asks for sync events, TimerFired and SignalOut likewise wait for the
 * core and apply what it sends back before QEMU continues. Only frames the
 * core sends on its own (stimulus, other nodes) go through the event thread.
 *
 * UART crossings (DGL-65, protocol v5): a UART crossing's chardev that the
 * command line does not provide is a dgl-uart chardev (dgl-uart.c): the
 * guest's bytes go to the core as UartTx, UartRx bytes come back.
 *
 * Time grants (DGL-20, protocol v5): when the core is the time master
 * (dgl_link_lockstep), a QEMU_CLOCK_VIRTUAL timer at the end of the current
 * grant (first at time 0) sends a sync QuantumDone from the vCPU thread and
 * blocks there, BQL held, until the core lets every node go on; the reply's
 * TimeGrant re-arms the timer and its UartRx bytes are delivered before the
 * guest executes another instruction. Under -icount the timer fires exactly at
 * the boundary, so the node never runs past it. A reply without a grant (it
 * carries a Pause) leaves the node at the boundary; it asks again when the
 * vCPUs are restarted.
 *
 * Run control (DGL-16, protocol v4): Pause / Resume stop and restart the
 * vCPUs (vm_stop / vm_start). A Pause in a reply is applied by the vCPU
 * thread itself, which stops before the guest executes another instruction
 * (under -icount an I/O access ends its translation block) and stays busy
 * until the VM is stopped, so no icount warp moves virtual time meanwhile;
 * otherwise a
 * main-loop bottom half applies the latest requested state. Every stop
 * (RUN_STATE_PAUSED or DEBUG) and restart is reported with Paused / Resumed
 * and the virtual time. A gdbstub stop (breakpoint, step) holds its vCPU the
 * same way (dgl-debug.c, DGL-21). Since protocol v9 (DGL-100) every Pause /
 * Resume carries a generation: the node ignores one older than the last it
 * applied, echoes the last applied one in Paused / Resumed (also for a gdbstub
 * stop) and acknowledges a request that finds the VM in the state it asks for,
 * so the core can tell a stale report from the answer to its latest request.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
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
#include "hw/arm/machines-qom.h"
#include "system/runstate.h"
#include "system/cpus.h"
#include "system/system.h"
#include "target/arm/arm-powerctl.h"
#include "target/arm/multiprocessing.h"
#include "dgl-node.h"

/* Fallback description when desc= is absent. */
#define DGL_DESC_FORMAT  "digilator-node"

/* Fixed M0 layout, used when desc= is absent. */
#define DGL_M0_FLASH_SIZE   (1 * MiB)
#define DGL_M0_SRAM_SIZE    (128 * KiB)
#define DGL_M0_ARENA_SIZE   (DGL_M0_FLASH_SIZE + DGL_M0_SRAM_SIZE)
#define DGL_M0_NUM_IRQ      96



/* ---- Node description: JSON helpers -------------------------------------- */

/* The file being built, for error messages. */
const char *dgl_desc_name = "<built-in M0 layout>";

void dgl_desc_fail(const char *fmt, ...)
{
    va_list ap;
    g_autofree char *msg = NULL;

    va_start(ap, fmt);
    msg = g_strdup_vprintf(fmt, ap);
    va_end(ap);
    error_report("dgl-node: %s: %s", dgl_desc_name, msg);
    exit(1);
}

QObject *dgl_desc_get(QDict *d, const char *key, const char *what)
{
    QObject *v = qdict_get(d, key);

    if (!v) {
        dgl_desc_fail("%s: missing \"%s\"", what, key);
    }
    return v;
}

QDict *dgl_desc_dict(QDict *d, const char *key, const char *what)
{
    QDict *v = qobject_to(QDict, dgl_desc_get(d, key, what));

    if (!v) {
        dgl_desc_fail("%s: \"%s\" must be an object", what, key);
    }
    return v;
}

QList *dgl_desc_list(QDict *d, const char *key, const char *what)
{
    QList *v = qobject_to(QList, dgl_desc_get(d, key, what));

    if (!v) {
        dgl_desc_fail("%s: \"%s\" must be an array", what, key);
    }
    return v;
}

const char *dgl_desc_str(QDict *d, const char *key, const char *what)
{
    QString *v = qobject_to(QString, dgl_desc_get(d, key, what));

    if (!v) {
        dgl_desc_fail("%s: \"%s\" must be a string", what, key);
    }
    return qstring_get_str(v);
}

const char *dgl_desc_opt_str(QDict *d, const char *key, const char *what)
{
    return qdict_haskey(d, key) ? dgl_desc_str(d, key, what) : NULL;
}

uint64_t dgl_desc_u64(QDict *d, const char *key, const char *what)
{
    QNum *v = qobject_to(QNum, dgl_desc_get(d, key, what));
    uint64_t value;

    if (!v || !qnum_get_try_uint(v, &value)) {
        dgl_desc_fail("%s: \"%s\" must be a non-negative integer", what, key);
    }
    return value;
}

uint32_t dgl_desc_u32(QDict *d, const char *key, const char *what)
{
    uint64_t value = dgl_desc_u64(d, key, what);

    if (value > UINT32_MAX) {
        dgl_desc_fail("%s: \"%s\" is out of range", what, key);
    }
    return value;
}

bool dgl_desc_bool(QDict *d, const char *key, const char *what)
{
    QBool *v = qobject_to(QBool, dgl_desc_get(d, key, what));

    if (!v) {
        dgl_desc_fail("%s: \"%s\" must be a boolean", what, key);
    }
    return qbool_get_bool(v);
}

QDict *dgl_desc_entry(const QListEntry *e, const char *what)
{
    QDict *d = qobject_to(QDict, qlist_entry_obj(e));

    if (!d) {
        dgl_desc_fail("%s: every entry must be an object", what);
    }
    return d;
}

/*
 * The M0 layout as a description: flash at 0, SRAM at 0x2000_0000, proxy
 * region 0 and crossing id N = NVIC input N (as the M0 core sends SetIrq).
 */
static char *dgl_m0_description(DglNodeMachineState *s, MachineState *machine)
{
    GString *json = g_string_new(NULL);

    if (s->proxy_size == 0 || s->proxy_size > 64 * KiB) {
        error_report("dgl-node: proxy-size must be between 1 and 64 KiB");
        exit(1);
    }
    g_string_append_printf(json,
        "{\"format\": \"%s\", \"version\": %d, \"node\": \"dgl-node\","
        " \"cpu\": {\"path\": \"cpu\", \"type\": \"armv7m\", \"properties\":"
        "  {\"cpu-type\": \"%s\", \"num-irq\": %d, \"enable-bitband\": true}},"
        " \"arena\": {\"size\": %" PRIu64 ", \"memories\": ["
        "  {\"path\": \"dgl.flash\", \"base\": 0, \"size\": %" PRIu64 ","
        "   \"offset\": 0, \"read_only\": true},"
        "  {\"path\": \"dgl.sram\", \"base\": 536870912, \"size\": %" PRIu64 ","
        "   \"offset\": %" PRIu64 ", \"read_only\": false}]},"
        " \"devices\": [], \"wires\": [],"
        " \"proxy_regions\": [{\"id\": 0, \"base\": %" PRIu64 ", \"size\": %" PRIu64 "}],"
        " \"crossings\": [",
        DGL_DESC_FORMAT, 1, machine->cpu_type, DGL_M0_NUM_IRQ,
        (uint64_t)DGL_M0_ARENA_SIZE, (uint64_t)DGL_M0_FLASH_SIZE,
        (uint64_t)DGL_M0_SRAM_SIZE, (uint64_t)DGL_M0_FLASH_SIZE,
        s->proxy_base, s->proxy_size);
    for (int i = 0; i < DGL_M0_NUM_IRQ; i++) {
        g_string_append_printf(json,
            "%s{\"id\": %d, \"type\": \"signal\", \"input\": {\"device\": \"cpu\", \"line\": %d}}",
            i ? ", " : "", i, i);
    }
    g_string_append(json, "]}");
    return g_string_free(json, false);
}

void dgl_node_init_tables(DglNodeMachineState *s)
{
    s->devices = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
    s->outputs = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
    s->memories = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_free);
    s->crossing_in = g_hash_table_new(g_direct_hash, g_direct_equal);
    s->timers = g_hash_table_new_full(g_int64_hash, g_int64_equal, NULL, dgl_timer_free);
    s->uarts = g_hash_table_new(g_direct_hash, g_direct_equal);
}

static void dgl_node_init(MachineState *machine)
{
    DglNodeMachineState *s = DGL_NODE_MACHINE(machine);
    g_autofree char *text = NULL;
    QObject *obj;
    QDict *desc;
    Error *err = NULL;

    dgl_node_init_tables(s);

    if (s->desc_path && *s->desc_path) {
        GError *gerr = NULL;

        dgl_desc_name = s->desc_path;
        if (!g_file_get_contents(s->desc_path, &text, NULL, &gerr)) {
            error_report("dgl-node: cannot read node description: %s", gerr->message);
            g_error_free(gerr);
            exit(1);
        }
    } else {
        text = dgl_m0_description(s, machine);
    }
    obj = qobject_from_json(text, &err);
    if (!obj) {
        error_prepend(&err, "dgl-node: %s: ", dgl_desc_name);
        error_report_err(err);
        exit(1);
    }
    desc = qobject_to(QDict, obj);
    if (!desc) {
        dgl_desc_fail("the description must be a JSON object");
    }
    dgl_build(s, machine, desc);
    qobject_unref(obj);
}

static char *dgl_node_get_link(Object *obj, Error **errp)
{
    return g_strdup(DGL_NODE_MACHINE(obj)->link_name);
}

static void dgl_node_set_link(Object *obj, const char *value, Error **errp)
{
    DglNodeMachineState *s = DGL_NODE_MACHINE(obj);

    g_free(s->link_name);
    s->link_name = g_strdup(value);
}

static char *dgl_node_get_desc(Object *obj, Error **errp)
{
    return g_strdup(DGL_NODE_MACHINE(obj)->desc_path);
}

static void dgl_node_set_desc(Object *obj, const char *value, Error **errp)
{
    DglNodeMachineState *s = DGL_NODE_MACHINE(obj);

    g_free(s->desc_path);
    s->desc_path = g_strdup(value);
}

static void dgl_node_instance_init(Object *obj)
{
    DglNodeMachineState *s = DGL_NODE_MACHINE(obj);

    s->proxy_base = 0x40000000;
    s->proxy_size = 0x1000;
    object_property_add_uint64_ptr(obj, "proxy-base", &s->proxy_base,
                                   OBJ_PROP_FLAG_READWRITE);
    object_property_set_description(obj, "proxy-base",
                                    "M0 layout (no desc=): guest address of proxy region 0");
    object_property_add_uint64_ptr(obj, "proxy-size", &s->proxy_size,
                                   OBJ_PROP_FLAG_READWRITE);
    object_property_set_description(obj, "proxy-size",
                                    "M0 layout (no desc=): size of proxy region 0");
}

static void dgl_node_instance_finalize(Object *obj)
{
    DglNodeMachineState *s = DGL_NODE_MACHINE(obj);

    qatomic_set(&s->stopping, true);
    dgl_link_close(s->link);
    s->link = NULL;
    g_free(s->link_name);
    g_clear_pointer(&s->ram_overlays, g_ptr_array_unref);
    g_free(s->desc_path);
    g_free(s->node_name);
}

static bool dgl_node_clocked(Object *obj, Error **errp)
{
    return DGL_NODE_MACHINE(obj)->clocked;
}

static void dgl_node_set_clocked(Object *obj, bool value, Error **errp)
{
    DglNodeMachineState *s = DGL_NODE_MACHINE(obj);

    if (s->devices) {
        error_setg(errp, "CPU timing is fixed after machine startup");
        return;
    }
    s->clocked = value;
}

static void dgl_node_class_init(ObjectClass *oc, const void *data)
{
    MachineClass *mc = MACHINE_CLASS(oc);
    static const char * const valid_cpu_types[] = {
        ARM_CPU_TYPE_NAME("cortex-m4"),
        NULL
    };

    mc->desc = "EmbedRunner node (Cortex-M or Cortex-A, built from a node description)";
    mc->init = dgl_node_init;
    mc->reset = dgl_machine_reset;
    mc->max_cpus = DGL_MAX_CPUS;
    mc->default_cpu_type = ARM_CPU_TYPE_NAME("cortex-m4");
    mc->valid_cpu_types = valid_cpu_types;
    mc->default_ram_id = "dgl.ram";
    mc->default_ram_size = DGL_M0_ARENA_SIZE;

    object_class_property_add_bool(oc, "cortex-m-clocked", dgl_node_clocked,
                                   dgl_node_set_clocked);
    object_class_property_add_str(oc, "desc", dgl_node_get_desc, dgl_node_set_desc);
    object_class_property_set_description(oc, "desc",
                                          "Node description (JSON) written by the core");
    object_class_property_add_str(oc, "link", dgl_node_get_link, dgl_node_set_link);
    object_class_property_set_description(oc, "link",
                                          "Name of the shared-memory link created by the core");
}

static const TypeInfo dgl_node_info = {
    .name = TYPE_DGL_NODE_MACHINE,
    .parent = TYPE_MACHINE,
    .instance_size = sizeof(DglNodeMachineState),
    .instance_init = dgl_node_instance_init,
    .instance_finalize = dgl_node_instance_finalize,
    .class_init = dgl_node_class_init,
    .interfaces = arm_machine_interfaces,
};

static void dgl_node_register_types(void)
{
    type_register_static(&dgl_node_info);
}

type_init(dgl_node_register_types)
