/*
 * EmbedRunner node machine: state and helpers shared by dgl-node.c (common
 * and M-profile code) and dgl-node-a.c (A-profile: CPUs, Linux boot).
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef HW_EMBEDRUNNER_DGL_NODE_H
#define HW_EMBEDRUNNER_DGL_NODE_H

#include "qemu/thread.h"
#include "qobject/qdict.h"
#include "qobject/qlist.h"
#include "hw/core/boards.h"
#include "hw/core/clock.h"
#include "hw/arm/armv7m.h"
#include "hw/arm/boot.h"
#include "system/runstate.h"
#include "qemu/timer.h"
#include <dgl_link.h>

#define TYPE_DGL_NODE_MACHINE MACHINE_TYPE_NAME("dgl-node")
OBJECT_DECLARE_SIMPLE_TYPE(DglNodeMachineState, DGL_NODE_MACHINE)

/* Most CPUs per node (a GICv2 serves at most 8). */
#define DGL_MAX_CPUS 8
#define DGL_SYSTICK_REF_DIVISOR 8

/* One memory of the description (arena.memories[]). */
typedef struct DglMemory {
    uint64_t base;
    uint64_t size;
    bool read_only;
    bool deny_reads;
    MemoryRegion *physical;
    MemoryRegion *boot_alias;
    struct DglProxyRegion *writes;
    uint64_t watch_start;        /* canonical guest-physical address */
    uint32_t watch_mask;
    uint8_t watch_shift;
    uint64_t busy_until;         /* zero unless held by the native model */
} DglMemory;

struct DglNodeMachineState {
    MachineState parent;

    /* Properties */
    char *desc_path;
    bool clocked; /* immutable CPU timing policy */
    bool stable_reads; /* immutable while CPUs run */
    char *link_name;
    uint64_t proxy_base;
    uint64_t proxy_size;

    /* Built from the description */
    char *node_name;
    ARMv7MState armv7m[DGL_MAX_CPUS]; /* M profile: one container per core */
    MemoryRegion armv7m_view[DGL_MAX_CPUS]; /* cores 1..: aliases of system memory */
    unsigned num_armv7m;          /* M profile: containers built */
    Object *idau;                 /* optional address attribution */
    QemuMutex memory_permissions_lock;
    GArray *memory_permissions;  /* optional CPU bus rights, by physical address */
    Object *cpus[DGL_MAX_CPUS];   /* A profile: CPU objects, first boots */
    unsigned num_cpus;
    struct arm_boot_info binfo;   /* A profile: kept for reset handlers */
    MemoryRegion private_arena;   /* only without a large enough machine->ram */
    GHashTable *devices;          /* instance path -> DeviceState * */
    GHashTable *memories;         /* memory path -> DglMemory * */
    GPtrArray *ram_overlays;     /* gated RAM views in description order */
    bool has_system_rom;         /* cold reset requires a native boot map */
    DglMemory *boot_memory;      /* NULL until the core selects a boot map */
    DglMemory *read_blocked_memory;
    MemoryRegion *zero_alias;    /* active static or core-selected alias */
    GHashTable *outputs;          /* "path#gpio#line" -> DglOutput * */
    GHashTable *crossing_in;      /* crossing id -> qemu_irq (SetIrq target) */
    GHashTable *timers;           /* core timer token (uint64_t *) -> DglTimer * */
    GHashTable *uarts;            /* UART crossing id -> dgl-uart chardev (dgl-uart.c) */
    Clock *cpu_clocks[DGL_MAX_CPUS]; /* Cortex-M HCLK roots, by CPU index */

    DglLink *link;
    struct DglEthernetCable *ethernet;
    QemuThread event_thread;
    bool event_thread_started;
    bool stopping;
    bool coherency_failed;        /* suppress later effects after invalidation failure */

    /* Run control (protocol v4) */
    QEMUBH *run_state_bh;         /* applies want_run in the main loop */
    int want_run;                 /* DglWantRun: last Pause / Resume (atomic) */
    int reported_running;         /* last state sent to the core, -1 none */
    uint64_t run_gen;             /* generation of the last Pause / Resume applied (v9) */
    uint64_t reported_gen;        /* generation sent with the last Paused / Resumed */
    VMChangeStateEntry *vm_state;
    Notifier machine_ready;       /* applies a Resume that came during init */

    /* Time grants (protocol v5, lockstep) */
    QEMUTimer *grant_timer;       /* QEMU_CLOCK_VIRTUAL, at the end of the grant */
    bool granted;                 /* the last QuantumDone reply carried a grant */
    bool grant_pending;           /* no grant yet: ask again when the vCPUs run */

    /* Reset release (boot.start_ns, firmware nodes) */
    QEMUTimer *start_timer;
    uint64_t start_ns;
    bool start_delayed;
    bool run_held;                /* RUN pin asserted low */
};

/*
 * One QEMU output line: a sysbus IRQ, an unnamed GPIO output of a non-sysbus
 * device (a CPU's generic timer) or a line of a named GPIO output list. It
 * drives local inputs (wires) and crossing ids reported to the core with
 * SignalOut. Owned by s->outputs.
 */
typedef struct DglOutput {
    DglNodeMachineState *s;
    DeviceState *dev;
    char *gpio;         /* named GPIO output list, NULL: unnamed / sysbus IRQ */
    int line;
    GArray *sinks;      /* qemu_irq */
    GArray *crossings;  /* uint32_t crossing ids */
    int level;          /* last level, -1 before the first change */
} DglOutput;

/* Shared construction/runtime interfaces; all remain inside the QEMU module. */
typedef struct DglProxyRegion {
    DglNodeMachineState *s;
    MemoryRegion mr;
    uint32_t id;
    uint32_t view;     /* zero for the canonical window */
    uint64_t base;
    uint64_t offset;   /* For a RAM-backed ROM device view, slice offset. */
    DglMemory *memory; /* only for a controlled memory */
    bool fault_on_error;
    bool split_word_pairs; /* M-profile memory aperture, not registers */
    bool external_ppb;
} DglProxyRegion;
extern const char *dgl_desc_name;
extern const MemoryRegionOps dgl_proxy_ops;
void dgl_output_handler(void *opaque, int n, int level);
void dgl_timer_free(gpointer p);
void dgl_start_cb(void *opaque);
void dgl_run_input(void *opaque, int n, int level);
void dgl_warm_reset(void *opaque, int line, int level);
void dgl_machine_reset(MachineState *machine, ResetType type);
void dgl_node_init_tables(DglNodeMachineState *s);
void dgl_node_open_link(DglNodeMachineState *s);
NetClientState *dgl_ethernet_create(DglNodeMachineState *s, QDict *desc,
                                    const char **mac);
void dgl_ethernet_ready(DglNodeMachineState *s);
void dgl_ethernet_seal(DglNodeMachineState *s);
void dgl_ethernet_advance(DglNodeMachineState *s, uint64_t now);
void dgl_build(DglNodeMachineState *s, MachineState *machine, QDict *desc);
void dgl_diagnostic_mmio_init(MachineState *machine);
void dgl_imx6_build(DglNodeMachineState *s, MachineState *machine, QDict *desc, QDict *boot);

/* ---- Node description helpers (dgl-node.c); errors exit QEMU ------------- */

G_NORETURN G_GNUC_PRINTF(1, 2) void dgl_desc_fail(const char *fmt, ...);
QObject *dgl_desc_get(QDict *d, const char *key, const char *what);
QDict *dgl_desc_dict(QDict *d, const char *key, const char *what);
QList *dgl_desc_list(QDict *d, const char *key, const char *what);
const char *dgl_desc_str(QDict *d, const char *key, const char *what);
/* The string d[key], or NULL if absent. */
const char *dgl_desc_opt_str(QDict *d, const char *key, const char *what);
uint64_t dgl_desc_u64(QDict *d, const char *key, const char *what);
uint32_t dgl_desc_u32(QDict *d, const char *key, const char *what);
bool dgl_desc_bool(QDict *d, const char *key, const char *what);
QDict *dgl_desc_entry(const QListEntry *e, const char *what);

/* Sets QOM properties from a description "properties" object. */
void dgl_set_properties(Object *obj, QDict *props, const char *path);

/* Applies one frame from the core (BQL held); see dgl_link.h DglApplyFn. */
void dgl_node_apply(DglNodeMachineState *s, const DglEvent *ev);
DglMemory *dgl_managed_memory_at(DglNodeMachineState *s, uint64_t base);
void dgl_memory_set_busy(DglMemory *mem, uint64_t deadline);
bool dgl_set_memory_permissions(DglNodeMachineState *s, hwaddr base, hwaddr size,
                                uint32_t rights);
int dgl_bus_permissions(void *opaque, hwaddr addr, unsigned size,
                        MemTxAttrs attrs, bool *split_page);
void dgl_bus_fault(void *opaque, hwaddr addr, unsigned size, MemTxAttrs attrs,
                   bool write, uint64_t pc);
bool dgl_memory_set_watch(DglMemory *mem, uint64_t start, uint32_t mask,
                          uint32_t shift);
bool dgl_set_boot_map(DglNodeMachineState *s, uint64_t vector_base,
                      bool alias_zero, uint64_t deny_base, Error **errp);

/* ---- UART crossings (dgl-uart.c) ------------------------------------------ */

/* Creates the dgl-uart chardev id bridging UART crossing over the link. */
/* Discard bridged receive bytes on an aggregate guest reset. */
void dgl_uart_reset(DglNodeMachineState *s);
void dgl_uart_create(DglNodeMachineState *s, const char *id, uint32_t crossing);

/* Delivers bytes from the core to the UART of crossing (BQL held). */
void dgl_uart_rx(DglNodeMachineState *s, uint32_t crossing, const uint8_t *data,
                 uint32_t len);

/* Snapshot of the UART crossings' receive queues (dgl-snapshot.c). */
void dgl_uart_save(DglNodeMachineState *s, QEMUFile *f);
bool dgl_uart_load(DglNodeMachineState *s, QEMUFile *f, Error **errp);

typedef struct DglPadRoute DglPadRoute;
DglPadRoute *dgl_imx6_pads(DglNodeMachineState *machine, DeviceState *dev,
                           QDict *crossing, bool i2c);
void dgl_uart_pad_event(void *opaque, bool rx, bool delivered,
                        const uint8_t *bytes, size_t count);
bool dgl_uart_pad_live(void *opaque, bool rx);
bool dgl_i2c_pads_live(DglPadRoute *route);
void dgl_i2c_disconnect(DeviceState *bridge);
void dgl_imx6_attach_bridge(DglPadRoute *route, DeviceState *bridge);

/* ---- I2C crossings (dgl-i2c-bridge.c, DGL-105.4) -------------------------- */

/*
 * Attaches a dgl-i2c-bridge for slot to bus; crossing is any I2C crossing of the
 * slot (the core finds the slot's bus of native targets by it).
 */
void dgl_i2c_bridge_attach(DglNodeMachineState *s, Object *parent, I2CBus *bus,
                           const char *slot, uint32_t crossing, DglPadRoute *route);

/* ---- Snapshots (dgl-snapshot.c, DGL-22) ----------------------------------- */

/* Registers the bridge's state for QEMU's migration stream. */
void dgl_snapshot_init(DglNodeMachineState *s);

/* ---- GDB stops (dgl-debug.c) ---------------------------------------------- */

/* Holds the vCPU at a gdbstub stop until the VM is stopped (machine ready). */
void dgl_debug_install(void);

/* ---- A profile (dgl-node-a.c) --------------------------------------------- */

/* Creates, configures and realizes one CPU object of cpus[] (not armv7m). */
void dgl_a_build_cpu(DglNodeMachineState *s, QDict *cpu);

/* Linux boot (boot.kind "linux"): arm_load_kernel on the first CPU. */
void dgl_a_boot_linux(DglNodeMachineState *s, MachineState *machine, QDict *boot,
                      bool imx6q);

#endif
