/*
 * EmbedRunner node snapshots (DGL-22): the bridge's own state in QEMU's
 * migration stream.
 *
 * A whole-system snapshot saves every node with QEMU's migration ("migrate"
 * to a file over QMP, while the node is paused) and restores it into a fresh
 * engine started with -incoming. QEMU migrates the CPUs and devices; guest RAM
 * lives in the core's shared object (memory-backend-dgl-shm, marked as a named
 * file so x-ignore-shared skips it) and is saved by the core. What only the
 * bridge knows is registered here as one vmstate section, "dgl-node":
 *
 *   - time grants (lockstep, DGL-20): whether the last reply carried a grant,
 *     whether a grant is still to be asked for, and the grant timer;
 *   - the reset-release timer (boot.start_ns), so a restored node does not
 *     release its CPU a second time;
 *   - the last level of every QEMU output that fans out through the bridge,
 *     so a device re-asserting an unchanged level after a restore sends no
 *     SignalOut (which the original run would not have sent either);
 *   - bytes received over UART crossings that the device has not taken yet;
 *   - the root period of each Cortex-M CPU clock;
 *   - controlled-memory read watches, stalled vCPUs and completed store beats;
 *   - the selected boot map, its zero alias and read denial.
 *
 * Timers the core armed (ScheduleTimer) are not saved here: the core keeps
 * their deadlines and re-arms them on the restored engine before it resumes,
 * so a ScheduleTimer still on its way at the snapshot is not lost.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qapi/error.h"
#include "qemu/timer.h"
#include "hw/core/clock.h"
#include "hw/core/cpu.h"
#include "migration/vmstate.h"
#include "migration/qemu-file-types.h"
#include "dgl-node.h"

/* Format of the "bridge" field; bump on any change. */
#define DGL_SNAPSHOT_VERSION 8

/* Longest output key accepted on load ("path#gpio#line"). */
#define DGL_SNAPSHOT_MAX_KEY 4096

static void dgl_put_timer(QEMUFile *f, QEMUTimer *t)
{
    qemu_put_byte(f, t != NULL);
    qemu_put_sbe64(f, t ? timer_expire_time_ns(t) : -1);
}

static bool dgl_get_timer(QEMUFile *f, QEMUTimer *t, const char *what, Error **errp)
{
    bool present = qemu_get_byte(f);
    int64_t at = qemu_get_sbe64(f);

    if (present != (t != NULL)) {
        error_setg(errp, "dgl-node: the snapshot %s the %s timer, this node %s",
                   present ? "has" : "has no", what, t ? "has one" : "has none");
        return false;
    }
    if (!t) {
        return true;
    }
    if (at >= 0) {
        timer_mod(t, at);
    } else {
        timer_del(t);
    }
    return true;
}

static gint dgl_cmp_str(gconstpointer a, gconstpointer b, gpointer unused)
{
    return strcmp(a, b);
}

static void dgl_save_busy_memories(DglNodeMachineState *s, QEMUFile *f)
{
    g_autoptr(GList) keys = g_hash_table_get_keys(s->memories);
    uint32_t count = 0;

    for (GList *l = keys; l; l = l->next) {
        DglMemory *mem = g_hash_table_lookup(s->memories, l->data);
        count += mem->busy_until != 0;
    }
    qemu_put_be32(f, count);
    keys = g_list_sort_with_data(keys, dgl_cmp_str, NULL);
    for (GList *l = keys; l; l = l->next) {
        DglMemory *mem = g_hash_table_lookup(s->memories, l->data);
        CPUState *cpu;
        uint32_t waiting = 0;

        if (!mem->busy_until) {
            continue;
        }
        CPU_FOREACH(cpu) {
            if (qatomic_read(&cpu->memory_stall) == &mem->writes->mr) {
                assert(cpu->cpu_index < DGL_MAX_CPUS);
                waiting |= 1U << cpu->cpu_index;
            }
        }
        qemu_put_be64(f, mem->base);
        qemu_put_be64(f, mem->busy_until);
        qemu_put_be32(f, waiting);
    }
}

static uint32_t dgl_watch_count(DglNodeMachineState *s)
{
    GHashTableIter it;
    gpointer value;
    uint32_t count = 0;

    g_hash_table_iter_init(&it, s->memories);
    while (g_hash_table_iter_next(&it, NULL, &value)) {
        const DglMemory *mem = value;
        count += mem->watch_mask != 0;
    }
    return count;
}

static void dgl_save_watches(DglNodeMachineState *s, QEMUFile *f, uint32_t count)
{
    g_autoptr(GList) keys = g_hash_table_get_keys(s->memories);

    qemu_put_be32(f, count);
    keys = g_list_sort_with_data(keys, dgl_cmp_str, NULL);
    for (GList *l = keys; l; l = l->next) {
        const DglMemory *mem = g_hash_table_lookup(s->memories, l->data);

        if (mem->watch_mask) {
            qemu_put_be64(f, mem->base);
            qemu_put_be64(f, mem->watch_start);
            qemu_put_be32(f, mem->watch_mask);
            qemu_put_be32(f, mem->watch_shift);
        }
    }
}

static bool dgl_load_watches(DglNodeMachineState *s, QEMUFile *f, uint32_t count,
                             Error **errp)
{
    GHashTableIter it;
    gpointer value;

    if (count > g_hash_table_size(s->memories)) {
        error_setg(errp, "dgl-node: snapshot lists too many memory watches");
        return false;
    }

    g_hash_table_iter_init(&it, s->memories);
    while (g_hash_table_iter_next(&it, NULL, &value)) {
        DglMemory *mem = value;
        if (mem->watch_mask) {
            dgl_memory_set_watch(mem, 0, 0, 0);
        }
    }
    for (uint32_t i = 0; i < count; i++) {
        uint64_t base = qemu_get_be64(f);
        uint64_t start = qemu_get_be64(f);
        uint32_t mask = qemu_get_be32(f);
        uint32_t shift = qemu_get_be32(f);
        DglMemory *mem = dgl_managed_memory_at(s, base);

        if (!mem || mem->watch_mask || !mask ||
            !dgl_memory_set_watch(mem, start, mask, shift)) {
            error_setg(errp, "dgl-node: invalid memory watch in snapshot");
            return false;
        }
    }
    return true;
}

static bool dgl_load_busy_memories(DglNodeMachineState *s, QEMUFile *f,
                                   Error **errp)
{
    uint32_t count = qemu_get_be32(f);

    if (count > g_hash_table_size(s->memories)) {
        error_setg(errp, "dgl-node: snapshot lists too many busy memories");
        return false;
    }
    for (uint32_t i = 0; i < count; i++) {
        uint64_t base = qemu_get_be64(f);
        uint64_t deadline = qemu_get_be64(f);
        uint32_t waiting = qemu_get_be32(f);
        DglMemory *mem = dgl_managed_memory_at(s, base);
        CPUState *cpu;

        if (!mem || mem->busy_until || !deadline) {
            error_setg(errp, "dgl-node: invalid busy memory in snapshot");
            return false;
        }
        dgl_memory_set_busy(mem, deadline);
        CPU_FOREACH(cpu) {
            assert(cpu->cpu_index < DGL_MAX_CPUS);
            uint32_t bit = 1U << cpu->cpu_index;
            if ((waiting & bit) && !qatomic_read(&cpu->memory_stall)) {
                qatomic_set(&cpu->memory_stall, &mem->writes->mr);
                waiting &= ~bit;
            }
        }
        if (waiting) {
            error_setg(errp, "dgl-node: invalid stalled CPU in snapshot");
            return false;
        }
    }
    return true;
}

static uint32_t dgl_store_replay_count(void)
{
    CPUState *cpu;
    uint32_t count = 0;

    CPU_FOREACH(cpu) {
        count += cpu->rom_store_count != 0;
    }
    return count;
}

static const DglMemory *dgl_store_beat_owner(DglNodeMachineState *s,
                                            const ROMStoreBeat *beat)
{
    GHashTableIter it;
    gpointer value;

    g_hash_table_iter_init(&it, s->memories);
    while (g_hash_table_iter_next(&it, NULL, &value)) {
        const DglMemory *mem = value;
        if (mem->writes && &mem->writes->mr == beat->mr) {
            return mem;
        }
    }
    return NULL;
}

static bool dgl_save_store_replays(DglNodeMachineState *s, QEMUFile *f,
                                  uint32_t count, Error **errp)
{
    CPUState *cpu;

    qemu_put_be32(f, count);
    CPU_FOREACH(cpu) {
        if (!cpu->rom_store_count) {
            continue;
        }
        if (cpu->rom_store_cursor) {
            error_setg(errp, "dgl-node: CPU still running a controlled store");
            return false;
        }
        qemu_put_be32(f, cpu->cpu_index);
        qemu_put_be32(f, cpu->rom_store_count);
        qemu_put_be64(f, cpu->rom_store_pc);
        for (unsigned i = 0; i < cpu->rom_store_count; i++) {
            const ROMStoreBeat *beat = &cpu->rom_stores[i];
            const DglMemory *mem = dgl_store_beat_owner(s, beat);

            if (!mem) {
                error_setg(errp, "dgl-node: controlled store has unknown memory");
                return false;
            }
            qemu_put_be64(f, mem->base);
            qemu_put_be64(f, beat->offset - mem->writes->offset);
            qemu_put_be64(f, beat->value);
            qemu_put_byte(f, beat->size);
        }
    }
    return true;
}

static bool dgl_load_store_replays(DglNodeMachineState *s, QEMUFile *f,
                                  uint32_t count, Error **errp)
{
    CPUState *cpu;

    CPU_FOREACH(cpu) {
        cpu->rom_store_count = 0;
        cpu->rom_store_cursor = 0;
    }
    if (count > DGL_MAX_CPUS) {
        error_setg(errp, "dgl-node: snapshot lists too many controlled store replays");
        return false;
    }
    for (uint32_t j = 0; j < count; j++) {
        uint32_t cpu_idx = qemu_get_be32(f);
        uint32_t beats = qemu_get_be32(f);
        vaddr pc = qemu_get_be64(f);

        cpu = cpu_idx < DGL_MAX_CPUS ? qemu_get_cpu(cpu_idx) : NULL;
        if (!cpu || cpu->rom_store_count || !beats || beats > ROM_STORE_REPLAY_MAX) {
            error_setg(errp, "dgl-node: invalid controlled store replay");
            return false;
        }
        for (uint32_t i = 0; i < beats; i++) {
            uint64_t base = qemu_get_be64(f);
            uint64_t offset = qemu_get_be64(f);
            uint64_t value = qemu_get_be64(f);
            uint8_t size = qemu_get_byte(f);
            DglMemory *mem = dgl_managed_memory_at(s, base);

            if (!mem || (size != 1 && size != 2 && size != 4 && size != 8) ||
                offset >= mem->size || size > mem->size - offset) {
                error_setg(errp, "dgl-node: invalid controlled store beat");
                return false;
            }
            cpu->rom_stores[i] = (ROMStoreBeat) {
                .mr = &mem->writes->mr,
                .offset = mem->writes->offset + offset,
                .value = value,
                .size = size,
            };
        }
        cpu->rom_store_pc = pc;
        cpu->rom_store_count = beats;
    }
    return true;
}

static bool dgl_state_save(QEMUFile *f, void *pv, size_t size, const VMStateField *field,
                           JSONWriter *vmdesc, Error **errp)
{
    DglNodeMachineState *s = pv;
    /* Sorted, so the order does not depend on the hash table. */
    GList *keys = g_list_sort_with_data(g_hash_table_get_keys(s->outputs),
                                        dgl_cmp_str, NULL);

    uint32_t watches = dgl_watch_count(s);
    uint32_t overlays = s->ram_overlays ? s->ram_overlays->len : 0;
    uint32_t replays = dgl_store_replay_count();
    uint32_t version = replays ? 8 : watches ? 7 : s->ram_overlays ? 6 : 5;

    qemu_put_be32(f, version);
    qemu_put_byte(f, s->granted);
    qemu_put_byte(f, s->grant_pending);
    qemu_put_byte(f, s->run_held);
    dgl_put_timer(f, s->grant_timer);
    dgl_put_timer(f, s->start_timer);

    qemu_put_be32(f, g_list_length(keys));
    for (GList *l = keys; l; l = l->next) {
        const char *key = l->data;
        DglOutput *o = g_hash_table_lookup(s->outputs, key);

        qemu_put_be32(f, strlen(key));
        qemu_put_buffer(f, (const uint8_t *)key, strlen(key));
        qemu_put_be32(f, (uint32_t)o->level);
    }
    g_list_free(keys);

    dgl_uart_save(s, f);
    qemu_put_be32(f, s->num_armv7m);
    for (unsigned i = 0; i < s->num_armv7m; i++) {
        qemu_put_be64(f, clock_get(s->cpu_clocks[i]));
    }
    dgl_save_busy_memories(s, f);
    qemu_put_byte(f, s->boot_memory != NULL);
    if (s->boot_memory) {
        qemu_put_be64(f, s->boot_memory->base);
        qemu_put_byte(f, s->zero_alias != NULL);
        qemu_put_be64(f, s->read_blocked_memory ? s->read_blocked_memory->base :
                      UINT64_MAX);
    }
    if (version >= 6) {
        qemu_put_be32(f, overlays);
        for (unsigned i = 0; i < overlays; i++) {
            MemoryRegion *mr = g_ptr_array_index(s->ram_overlays, i);

            qemu_put_byte(f, mr->enabled);
        }
    }
    if (version >= 7) {
        dgl_save_watches(s, f, watches);
    }
    return version < 8 || dgl_save_store_replays(s, f, replays, errp);
}

static bool dgl_state_load(QEMUFile *f, void *pv, size_t size, const VMStateField *field,
                           Error **errp)
{
    DglNodeMachineState *s = pv;
    uint32_t version = qemu_get_be32(f);
    uint32_t n;

    if (version < 1 || version > DGL_SNAPSHOT_VERSION) {
        error_setg(errp, "dgl-node: snapshot bridge state version %u, this QEMU reads up to %d",
                   version, DGL_SNAPSHOT_VERSION);
        return false;
    }
    s->granted = qemu_get_byte(f);
    s->grant_pending = qemu_get_byte(f);
    s->run_held = version >= 2 && qemu_get_byte(f);
    if (!dgl_get_timer(f, s->grant_timer, "time-grant", errp) ||
        !dgl_get_timer(f, s->start_timer, "reset-release", errp)) {
        return false;
    }

    n = qemu_get_be32(f);
    if (n != g_hash_table_size(s->outputs)) {
        error_setg(errp, "dgl-node: the snapshot has %u bridged outputs, this node %u",
                   n, g_hash_table_size(s->outputs));
        return false;
    }
    for (uint32_t i = 0; i < n; i++) {
        uint32_t len = qemu_get_be32(f);
        g_autofree char *key = NULL;
        DglOutput *o;

        if (len > DGL_SNAPSHOT_MAX_KEY) {
            error_setg(errp, "dgl-node: bad output key length %u", len);
            return false;
        }
        key = g_malloc0(len + 1);
        qemu_get_buffer(f, (uint8_t *)key, len);
        o = g_hash_table_lookup(s->outputs, key);
        if (!o) {
            error_setg(errp, "dgl-node: the snapshot has output %s, this node does not", key);
            return false;
        }
        o->level = (int32_t)qemu_get_be32(f);
    }

    if (!dgl_uart_load(s, f, errp)) {
        return false;
    }
    if (version >= 3) {
        n = qemu_get_be32(f);
        if (n != s->num_armv7m) {
            error_setg(errp, "dgl-node: the snapshot has %u CPU clocks, this node %u",
                       n, s->num_armv7m);
            return false;
        }
        for (unsigned i = 0; i < n; i++) {
            uint64_t period = qemu_get_be64(f);

            if (period > UINT64_MAX / DGL_SYSTICK_REF_DIVISOR) {
                error_setg(errp, "dgl-node: invalid period for CPU %u clock", i);
                return false;
            }
            /* SysTick's leaf clock and timer state are migrated by the device. */
            clock_update(s->cpu_clocks[i], period);
        }
    }

    if (version >= 4 && !dgl_load_busy_memories(s, f, errp)) {
        return false;
    }
    if (version >= 5 && qemu_get_byte(f)) {
        uint64_t boot_base = qemu_get_be64(f);
        unsigned alias_zero = qemu_get_byte(f);
        uint64_t deny_base = qemu_get_be64(f);

        if (alias_zero > 1) {
            error_setg(errp, "dgl-node: invalid snapshot boot alias flag");
            return false;
        }
        if (!dgl_set_boot_map(s, boot_base, alias_zero, deny_base, errp)) {
            return false;
        }
    }
    unsigned overlays = version >= 6 ? qemu_get_be32(f) : 0;
    if (overlays != (s->ram_overlays ? s->ram_overlays->len : 0)) {
        error_setg(errp, "dgl-node: incompatible RAM overlay count");
        return false;
    }
    for (unsigned i = 0; i < overlays; i++) {
        unsigned enabled = qemu_get_byte(f);

        if (enabled > 1) {
            error_setg(errp, "dgl-node: invalid RAM enable level");
            return false;
        }
        memory_region_set_enabled(g_ptr_array_index(s->ram_overlays, i),
                                  enabled);
    }
    if (!dgl_load_watches(s, f, version >= 7 ? qemu_get_be32(f) : 0, errp)) {
        return false;
    }
    if (!dgl_load_store_replays(s, f, version >= 8 ? qemu_get_be32(f) : 0, errp)) {
        return false;
    }
    if (qemu_file_get_error(f)) {
        error_setg(errp, "dgl-node: cannot read the bridge state");
        return false;
    }
    return true;
}

static const VMStateInfo dgl_state_info = {
    .name = "dgl-bridge",
    .load = dgl_state_load,
    .save = dgl_state_save,
};

static const VMStateDescription dgl_vmstate = {
    .name = "dgl-node",
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        {
            .name = "bridge",
            .info = &dgl_state_info,
            .size = sizeof(bool),
            .flags = VMS_SINGLE,
            .offset = 0,
        },
        VMSTATE_END_OF_LIST()
    },
};

void dgl_snapshot_init(DglNodeMachineState *s)
{
    vmstate_register_any(NULL, &dgl_vmstate, s);
}
