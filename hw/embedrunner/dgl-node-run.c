/* Runtime, MMIO and event delivery. SPDX-License-Identifier: GPL-2.0-or-later */
#include "qemu/osdep.h"
#include "exec/clocked-icount.h"
#include "qapi/error.h"
#include "qemu/bswap.h"
#include "qemu/error-report.h"
#include "qemu/main-loop.h"
#include "qemu/host-utils.h"
#include "qemu/rcu.h"
#include "system/trace.h"
#include "system/tcg.h"
#include "exec/tb-flush.h"
#include "exec/cputlb.h"
#include "exec/page-protection.h"
#include "qemu/thread.h"
#include "qemu/timer.h"
#include "qemu/units.h"
#include "migration/misc.h"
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
#include "hw/core/loader.h"
#include "hw/core/sysbus.h"
#include "hw/arm/armv7m.h"
#include "hw/arm/boot.h"
#include "hw/arm/machines-qom.h"
#include "system/runstate.h"
#include "system/reset.h"
#include "system/cpus.h"
#include "system/system.h"
#include "target/arm/cpu.h"
#include "dgl-node.h"


#define DGL_EVENT_POLL_MS 100
#define DGL_BOOT_MAP_TIMEOUT_MS 5000

/* ---- MMIO proxy regions --------------------------------------------------- */

static uint32_t dgl_current_cpu(void)
{
    return current_cpu ? current_cpu->cpu_index : 0;
}

static bool dgl_apply_event(DglNodeMachineState *s, const DglEvent *ev);
static void *dgl_event_thread(void *opaque);

/*
 * DglApplyFn for frames that come with a reply (DGL-69). Called before the
 * link call returns, with the BQL held (MMIO dispatch, timer callbacks and
 * device IRQ updates all hold it).
 */
static void dgl_apply_sync(void *opaque, const DglEvent *ev)
{
    dgl_apply_event(opaque, ev);
}

/* The engine's virtual time as the core sees it (DGL-46). */
static uint64_t dgl_now_ns(void)
{
    return qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
}

/* Recover the instruction that issued an MMIO access from TCG's unwind data.
 * Reading CPUClass::get_pc alone can give the start of the translation block. */
static uint64_t dgl_access_pc(void)
{
#ifdef CONFIG_TCG
    uint64_t data[INSN_START_WORDS];
    CPUState *cpu = current_cpu;
    if (cpu && qemu_in_vcpu_thread() && cpu->mem_io_pc &&
        cpu_unwind_state_data(cpu, cpu->mem_io_pc, data)) {
        if (tcg_cflags_has(cpu, CF_PCREL)) {
            return (cpu->cc->get_pc(cpu) & TARGET_PAGE_MASK) | data[0];
        }
        return data[0];
    }
#endif
    return UINT64_MAX;
}

static uint32_t dgl_mmio_attrs(MemTxAttrs attrs)
{
    return (attrs.secure ? DGL_MMIO_ATTR_SECURE : 0) |
           (attrs.user ? DGL_MMIO_ATTR_UNPRIVILEGED : 0) |
           (attrs.instruction ? DGL_MMIO_ATTR_FETCH : 0) |
           ((attrs.debug || !qemu_in_vcpu_thread()) ? DGL_MMIO_ATTR_DEBUG : 0) |
           (!attrs.unspecified ? DGL_MMIO_ATTR_VALID : 0);
}

static MemTxResult dgl_proxy_beat(DglProxyRegion *r, hwaddr offset,
                                  uint64_t *value, unsigned size, bool write,
                                  MemTxAttrs attrs)
{
    if (!r->s->link) {
        return MEMTX_OK;
    }
    int rc = dgl_link_mmio(r->s->link, dgl_current_cpu(), r->id, offset, size,
                          write, dgl_now_ns(), dgl_access_pc(), value,
                          dgl_apply_sync, r->s, dgl_mmio_attrs(attrs), r->view);
    /*
     * Wider reads used to fail during address validation. Preserve that
     * fault if the addressed model cannot serve the full register pair.
     */
    if (unlikely(rc == DGL_ERR_RETRY)) {
        return MEMTX_RETRY;
    }
    if (unlikely(rc == DGL_ERR_DENIED)) {
        return MEMTX_ERROR;
    }
    if (size == 8 && rc == DGL_ERR_BUS) {
        return MEMTX_DECODE_ERROR;
    }
    if (rc == DGL_ERR_BUS && r->fault_on_error) {
        return MEMTX_ERROR;
    }
    if (rc != DGL_OK) {
        warn_report_once("dgl-node: MMIO %s at 0x%" HWADDR_PRIx " failed (%d)",
                         write ? "write" : "read", r->base + offset, rc);
        *value = 0;
    }
    return MEMTX_OK;
}

/*
 * TCG may combine LDRD/STRD into one aligned access. A modeled SRAM
 * controller sees two word transfers. Stop at the first failed beat.
 */
static MemTxResult dgl_proxy_access(DglProxyRegion *r, hwaddr offset,
                                    uint64_t *value, unsigned size, bool write,
                                    MemTxAttrs attrs)
{
    if (size != 8 || !r->split_word_pairs) {
        return dgl_proxy_beat(r, offset, value, size, write, attrs);
    }

    uint64_t lo = (uint32_t)*value;
    uint64_t hi = *value >> 32;
    MemTxResult ret = dgl_proxy_beat(r, offset, &lo, 4, write, attrs);

    if (ret != MEMTX_OK) {
        return ret;
    }
    ret = dgl_proxy_beat(r, offset + 4, &hi, 4, write, attrs);
    if (!write && ret == MEMTX_OK) {
        *value = (uint32_t)lo | (hi << 32);
    }
    return ret;
}

/*
 * Find the first watched byte of this load. QEMU offsets are within the
 * arena-backed ROM view, so canonical and alias addresses share wordlines.
 */
static bool dgl_watch_hit(DglProxyRegion *r, hwaddr offset, unsigned size,
                          uint64_t *trigger_offset)
{
    DglMemory *mem = r->memory;
    uint64_t addr = mem->base + (offset - r->offset);
    uint64_t first = MAX(addr, mem->watch_start);
    uint64_t last = addr + size - 1;

    if (!mem->watch_mask || last < first) {
        return false;
    }

    uint64_t first_block = (first - mem->watch_start) >> mem->watch_shift;
    uint64_t last_block = (last - mem->watch_start) >> mem->watch_shift;

    if (first_block >= 32) {
        return false;
    }

    uint32_t mask = mem->watch_mask & (~UINT32_C(0) << first_block);
    if (!mask || ctz32(mask) > last_block) {
        return false;
    }

    uint64_t block_start = mem->watch_start +
                           ((uint64_t)ctz32(mask) << mem->watch_shift);
    *trigger_offset = MAX(first, block_start) - mem->base;
    return true;
}

static MemTxResult dgl_proxy_read(void *opaque, hwaddr offset, uint64_t *value,
                                  unsigned size, MemTxAttrs attrs)
{
    DglProxyRegion *r = opaque;

    if (r->memory) {
        uint64_t trigger_offset;
        const uint8_t *backing = memory_region_get_ram_ptr(&r->mr);

        if (r->mr.rom_device_read_denied && !attrs.debug &&
            qemu_in_vcpu_thread()) {
            /*
             * This also covers CPU accesses made by an architectural
             * helper outside the ordinary TCG load path.
             */
            *value = 0;
            return MEMTX_ERROR;
        }
        if (attrs.cpu_can_retry && !attrs.debug &&
            dgl_watch_hit(r, offset, size, &trigger_offset)) {
            uint64_t unused = 0;
            MemTxResult ret = dgl_proxy_access(r, trigger_offset, &unused,
                                               1, false, attrs);

            if (ret != MEMTX_OK) {
                *value = 0;
                return ret;
            }
            if (r->mr.rom_device_read_stalled) {
                *value = 0;
                return MEMTX_RETRY;
            }
        }
        *value = ldn_le_p(backing + offset, size);
        return MEMTX_OK;
    }
    *value = 0;
    if (r->external_ppb && attrs.user && !attrs.debug) {
        return MEMTX_ERROR;
    }
    return dgl_proxy_access(r, offset, value, size, false, attrs);
}

static MemTxResult dgl_proxy_write(void *opaque, hwaddr offset, uint64_t value,
                                   unsigned size, MemTxAttrs attrs)
{
    DglProxyRegion *r = opaque;

    if (r->external_ppb && attrs.user && !attrs.debug) {
        return MEMTX_ERROR;
    }
    MemTxResult ret = dgl_proxy_access(r, offset - r->offset, &value, size,
                                        true, attrs);
    return ret == MEMTX_RETRY && !attrs.cpu_can_retry ? MEMTX_ERROR : ret;
}

/*
 * TCG can issue one aligned 64-bit load for an M-profile LDRD. Preserve
 * that width through the existing link so a counter model can sample both
 * halves at the same instant and reject unsupported register pairs.
 * Only modeled memory apertures handle paired stores. Keep ROM views
 * and other profiles unchanged.
 */
static bool dgl_proxy_accepts(void *opaque, hwaddr offset, unsigned size,
                              bool is_write, MemTxAttrs attrs)
{
    DglProxyRegion *r = opaque;

    if (r->memory) {
        return offset >= r->offset && offset - r->offset < r->memory->size &&
               r->memory->size - (offset - r->offset) >= size &&
               (!is_write || size <= 4);
    }

    return size <= 4 ||
           (size == 8 && r->s->num_armv7m &&
            (!is_write || r->split_word_pairs) &&
            offset < memory_region_size(&r->mr) &&
            memory_region_size(&r->mr) - offset >= size);
}

/* Pure link lookup. Never touch a controlled memory view or an
 * external PPB, and leave all denied or observed accesses to dispatch. */
static bool dgl_proxy_stable(void *opaque, hwaddr offset, MemTxAttrs attrs,
                             uint64_t earliest, uint64_t latest, uint32_t *out)
{
    DglProxyRegion *r = opaque;
    uint64_t value;

    if (!r->s->stable_reads || r->memory || r->external_ppb ||
        trace_event_get_state_backends(TRACE_MEMORY_REGION_OPS_READ) ||
        trace_event_get_state_backends(TRACE_MEMORY_REGION_SUBPAGE_READ) ||
        attrs.debug || (offset & 3) || !r->s->link ||
        !dgl_link_try_stable_read(r->s->link, 0, r->id, offset,
                                  earliest, latest, &value,
                                  dgl_mmio_attrs(attrs), r->view)) {
        return false;
    }
    *out = value;
    return true;
}

const MemoryRegionOps dgl_proxy_ops = {
    .read_stable_le32 = dgl_proxy_stable,
    .read_with_attrs = dgl_proxy_read,
    .write_with_attrs = dgl_proxy_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid.min_access_size = 1,
    .valid.max_access_size = 8,
    .valid.accepts = dgl_proxy_accepts,
    .impl.min_access_size = 1,
    .impl.max_access_size = 8,
};

/* ---- QEMU outputs: fan-out to local inputs and SignalOut ------------------ */

void dgl_output_handler(void *opaque, int n, int level)
{
    DglOutput *o = opaque;

    /* Devices often re-assert an unchanged level; forward changes only. */
    level = level != 0;
    if (level == o->level) {
        return;
    }
    o->level = level;
    for (guint i = 0; i < o->sinks->len; i++) {
        qemu_set_irq(g_array_index(o->sinks, qemu_irq, i), level);
    }
    if (!o->s->link) {
        return;
    }
    for (guint i = 0; i < o->crossings->len; i++) {
        uint32_t id = g_array_index(o->crossings, uint32_t, i);
        int rc = dgl_link_signal_out(o->s->link, dgl_current_cpu(), id, level,
                                     dgl_now_ns(), dgl_apply_sync, o->s);
        if (rc != DGL_OK) {
            warn_report_once("dgl-node: SignalOut for crossing %u failed (%d)", id, rc);
        }
    }
}

/* ---- Timers the core arms on the virtual clock ----------------------------- */

/* One armed core timer; owned by s->timers (keyed by &token). */
typedef struct DglTimer {
    DglNodeMachineState *s;
    uint64_t token;
    QEMUTimer *timer;
} DglTimer;

void dgl_timer_free(gpointer p)
{
    DglTimer *t = p;

    timer_free(t->timer);
    g_free(t);
}

/*
 * BQL held: main loop, or under -icount the vCPU thread at the deadline. With
 * sync events this waits for the core and applies the frames the timer
 * caused (e.g. an IRQ) before the guest executes another instruction; the
 * slot of the current vCPU is free because MMIO also needs the BQL. The core
 * never waits for this engine's event thread, so this cannot deadlock; async,
 * it waits at most DGL_EVENT_SEND_TIMEOUT_MS for room in the ring (DGL-61).
 */
static void dgl_timer_cb(void *opaque)
{
    DglTimer *t = opaque;
    DglNodeMachineState *s = t->s;
    uint64_t token = t->token;
    int rc = dgl_link_timer_fired(s->link, dgl_current_cpu(), token, dgl_now_ns(),
                                  dgl_apply_sync, s);

    if (rc != DGL_OK) {
        warn_report_once("dgl-node: TimerFired for token %" PRIu64 " failed (%d)", token, rc);
    }
    /*
     * Frees t and its QEMUTimer, which QEMU no longer touches after the
     * callback. t is not used after the call above: the frames it applied
     * carry fresh tokens, so they never re-arm or free this timer.
     */
    g_hash_table_remove(s->timers, &token);
}

/* (Re-)arms timer token for virtual time at_ns. Called with the BQL held. */
static void dgl_schedule_timer(DglNodeMachineState *s, uint64_t token, uint64_t at_ns)
{
    DglTimer *t = g_hash_table_lookup(s->timers, &token);

    if (!t) {
        t = g_new0(DglTimer, 1);
        t->s = s;
        t->token = token;
        t->timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, dgl_timer_cb, t);
        g_hash_table_insert(s->timers, &t->token, t);
    }
    /* A deadline in the past fires on the next timer run. */
    timer_mod(t->timer, MIN(at_ns, (uint64_t)INT64_MAX));
}

/* ---- Time grants (DGL-20) ------------------------------------------------- */

/*
 * The end of the grant (vCPU thread under -icount, BQL held): report it and
 * wait for the core, which answers once every node got here. The reply's
 * frames are applied before this returns (TimeGrant re-arms the timer).
 */
static void dgl_grant_cb(void *opaque)
{
    DglNodeMachineState *s = opaque;
    uint64_t now = dgl_now_ns();
    int rc;

    if (!runstate_is_running()) {
        /*
         * The VM is stopping (a Pause at this boundary, held below): ask again
         * once the vCPUs are restarted.
         */
        s->grant_pending = true;
        return;
    }
    dgl_ethernet_seal(s);
    s->granted = false;
    rc = dgl_link_quantum_done(s->link, dgl_current_cpu(), now, dgl_apply_sync, s);
    if (rc != DGL_OK) {
        /* The core is gone: run on without grants (the node ends soon anyway). */
        warn_report_once("dgl-node: QuantumDone failed (%d)", rc);
        return;
    }
    if (!s->granted) {
        /*
         * No grant: the reply paused the node at this boundary. Re-arming at
         * the same time here would fire again at once (the timer list runs
         * every expired timer), so ask again when the vCPUs are restarted.
         */
        s->grant_pending = true;
    } else {
        dgl_ethernet_advance(s, now);
    }
}

static void dgl_time_grant(DglNodeMachineState *s, uint64_t until_ns)
{
    if (!s->grant_timer) {
        warn_report_once("dgl-node: TimeGrant without lockstep ignored");
        return;
    }
    s->granted = true;
    s->grant_pending = false;
    timer_mod(s->grant_timer, MIN(until_ns, (uint64_t)INT64_MAX));
}

static bool dgl_cpu_start_held(DglNodeMachineState *s)
{
    return s->run_held || (s->start_timer && timer_pending(s->start_timer));
}

void dgl_run_input(void *opaque, int n, int level)
{
    DglNodeMachineState *s = opaque;
    bool held = level == 0;

    if (s->run_held == held) {
        return;
    }
    s->run_held = held;
    if (s->link && !s->event_thread_started) {
        /* The initial reset applies the final level after draining the link. */
        return;
    }
    if (held) {
        /* Finish processing the link reply before resetting the devices and CPUs. */
        qemu_system_reset_request(SHUTDOWN_CAUSE_SUBSYSTEM_RESET);
    } else {
        /* Wake the CPUs at this deadline, before icount can warp to another timer. */
        dgl_start_cb(s);
    }
}

void dgl_machine_reset(MachineState *machine, ResetType type)
{
    DglNodeMachineState *s = DGL_NODE_MACHINE(machine);
    bool held = dgl_cpu_start_held(s);

    if (s->run_held || s->start_delayed) {
        for (unsigned i = 0; i < s->num_armv7m; i++) {
            CPU(s->armv7m[i].cpu)->start_powered_off = held;
        }
    }
    if (s->clocked) {
        icount_clocked_reset();
    }
    qemu_devices_reset(type);

    if (s->link && !s->event_thread_started) {
        DglEvent ev;
        bool initial_held;

        bool require_boot_map = s->has_system_rom &&
                                !runstate_check(RUN_STATE_INMIGRATE);
        int64_t deadline = g_get_monotonic_time() +
                           DGL_BOOT_MAP_TIMEOUT_MS * G_TIME_SPAN_MILLISECOND;

        /*
         * On a cold selectable boot, BootMap follows the initial effects.
         * The producer may be refilling the ring while we drain it. Incoming
         * migration instead restores the map together with the CPU state.
         */
        for (;;) {
            uint32_t wait_ms = 0;

            if (require_boot_map && !s->boot_memory) {
                int64_t remaining = deadline - g_get_monotonic_time();
                if (remaining <= 0) {
                    break;
                }
                wait_ms = DIV_ROUND_UP(remaining, G_TIME_SPAN_MILLISECOND);
            }
            if (dgl_link_wait_event(s->link, &ev, wait_ms) != 1) {
                break;
            }
            if (!dgl_apply_event(s, &ev)) {
                return; /* The core requested shutdown during reset. */
            }
        }
        if (require_boot_map && !s->boot_memory) {
            dgl_desc_fail("the core did not supply the cold boot map");
        }
        initial_held = dgl_cpu_start_held(s);
        if (s->boot_memory || initial_held != held) {
            /*
             * The loader has seeded memory. Apply the initial RUN level
             * and boot vectors before execution.
             */
            for (unsigned i = 0; i < s->num_armv7m; i++) {
                CPUState *cs = CPU(s->armv7m[i].cpu);

                if (initial_held != held) {
                    cs->start_powered_off = initial_held;
                }
                cpu_reset(cs);
            }
        }
        s->event_thread_started = true;
        qemu_thread_create(&s->event_thread, "dgl-events", dgl_event_thread, s,
                           QEMU_THREAD_DETACHED);
    }
}

static void dgl_start_cpu(CPUState *cs, run_on_cpu_data data)
{
    DglNodeMachineState *s = data.host_ptr;

    /* RUN may have gone low again before this queued work ran. */
    if (!dgl_cpu_start_held(s) && ARM_CPU(cs)->power_state == PSCI_OFF &&
        qemu_reset_requested_get() != SHUTDOWN_CAUSE_SUBSYSTEM_RESET) {
        cpu_reset(cs);
    }
}

/* RUN released or boot.start_ns reached. */
void dgl_start_cb(void *opaque)
{
    DglNodeMachineState *s = opaque;

    if (dgl_cpu_start_held(s)) {
        return;
    }
    for (unsigned i = 0; i < s->num_armv7m; i++) {
        ARMCPU *cpu = s->armv7m[i].cpu;
        CPUState *cs = CPU(cpu);

        /* A pending subsystem reset also needs the released start state. */
        cs->start_powered_off = false;
        if (cpu->power_state == PSCI_OFF) {
            async_run_on_cpu(cs, dgl_start_cpu, RUN_ON_CPU_HOST_PTR(s));
        }
    }
}

/* ---- Run control (DGL-16) ------------------------------------------------- */

/* What the core asked for last. */
enum DglWantRun {
    DGL_WANT_NONE = 0,    /* nothing yet: QEMU's own start-up decides */
    DGL_WANT_PAUSED = 1,
    DGL_WANT_RUNNING = 2,
};

/*
 * Report a run state to the core (Paused / Resumed, BQL held) with the
 * generation of the last Pause / Resume applied (v9; 0 before any, e.g. a
 * debugger stop of a node started with -S), unless that was reported last.
 * Sent again when only the generation changed: a request that finds the VM in
 * the state it asks for is acknowledged too, so the core never waits for it.
 */
static void dgl_report_run_state(DglNodeMachineState *s, bool running)
{
    if (s->reported_running == running && s->reported_gen == s->run_gen) {
        return;
    }
    s->reported_running = running;
    s->reported_gen = s->run_gen;
    int rc = dgl_link_run_state(s->link, running, s->run_gen, dgl_now_ns());
    if (rc != DGL_OK) {
        warn_report_once("dgl-node: run state report failed (%d)", rc);
    }
}

/* Stopped in a state the core may have asked for (see dgl_run_state_bh). */
static bool dgl_vm_stopped(void)
{
    return runstate_check(RUN_STATE_PAUSED) || runstate_check(RUN_STATE_DEBUG) ||
           runstate_check(RUN_STATE_PRELAUNCH) || runstate_check(RUN_STATE_POSTMIGRATE);
}

/*
 * Main loop, BQL held: bring the run state in line with the core's latest
 * Pause / Resume. Idempotent, so the order in which requests were scheduled
 * does not matter, only the last one. A request that finds the VM in the
 * state it asks for is acknowledged with its generation at once.
 */
static void dgl_run_state_bh(void *opaque)
{
    DglNodeMachineState *s = opaque;

    if (!phase_check(PHASE_MACHINE_READY)) {
        return; /* dgl_machine_ready reschedules this */
    }
    int want = qatomic_read(&s->want_run);

    if (want == DGL_WANT_PAUSED) {
        if (runstate_is_running()) {
            vm_stop(RUN_STATE_PAUSED);
        } else if (dgl_vm_stopped()) {
            dgl_report_run_state(s, false);
        }
    } else if (want == DGL_WANT_RUNNING) {
        if (dgl_vm_stopped()) {
            /*
             * PRELAUNCH: started with -S (the core's start_paused); POSTMIGRATE:
             * a snapshot was saved while paused (dgl-snapshot.c); DEBUG: a gdb
             * stop the core resumes after the debugger detached (DGL-21).
             */
            /* The migration engine may have inactivated the writable
             * backends on either side of a checkpoint. */
            if (migration_block_activate(&error_fatal)) {
                vm_start();
            }
        } else if (runstate_is_running()) {
            dgl_report_run_state(s, true);
        }
    }
}

static void dgl_machine_ready(Notifier *n, void *data)
{
    DglNodeMachineState *s = container_of(n, DglNodeMachineState, machine_ready);

    dgl_debug_install();
    dgl_ethernet_ready(s);
    qemu_bh_schedule(s->run_state_bh);
}

/* Longest time a vCPU waits for the main loop to stop the VM (safety bound). */
#define DGL_PAUSE_HOLD_MAX_US (5 * G_USEC_PER_SEC)

/*
 * Runs on the vCPU that applied a Pause, before it can go idle: keeps it busy
 * until the main loop has set the run state to paused. An idle vCPU would let
 * the main loop's icount warp (sleep=off) jump virtual time to the next timer
 * deadline and fire that timer before the stop; with the run state no longer
 * RUNNING the warp is off, so the node stops at the exact instruction and time
 * on every run. pause_all_vcpus() then stops this vCPU as usual.
 */
static void dgl_hold_until_stopped(CPUState *cpu, run_on_cpu_data data)
{
    DglNodeMachineState *s = data.host_ptr;
    int64_t deadline = g_get_monotonic_time() + DGL_PAUSE_HOLD_MAX_US;

    if (s->grant_pending && runstate_is_running()) {
        /*
         * Paused at a time-grant boundary while the guest sleeps (WFI): a
         * halted vCPU counts as idle even while it runs this item, and the
         * warp would move virtual time on to the guest's next timer. A grant
         * timer due now keeps the warp at zero (it fires, and is deferred,
         * once the VM stopped; see dgl_grant_cb).
         */
        timer_mod(s->grant_timer, dgl_now_ns());
    }

    while (runstate_is_running() && g_get_monotonic_time() < deadline) {
        bql_unlock();
        g_usleep(50);
        bql_lock();
    }
}

/*
 * Take the generation of a Pause / Resume (v9, BQL held); false for a request
 * older than the last one applied, which is then ignored: a Pause that came
 * with a reply can reach the engine after a newer async Resume.
 */
static bool dgl_take_generation(DglNodeMachineState *s, uint64_t generation)
{
    if (generation < s->run_gen) {
        return false;
    }
    s->run_gen = generation;
    return true;
}

/*
 * Pause. In a vCPU thread (a Pause that came with an MMIO reply or a sync
 * TimerFired / SignalOut) this requests the stop from the main loop (as
 * vm_stop() does from a vCPU) and leaves the CPU loop at once: the vCPU does
 * not execute another instruction (under -icount an I/O access ends its
 * translation block). Elsewhere (event thread, main loop) a bottom half stops
 * the VM, or acknowledges the request if it is stopped already.
 */
static void dgl_pause(DglNodeMachineState *s, uint64_t generation)
{
    if (!dgl_take_generation(s, generation)) {
        return;
    }
    qatomic_set(&s->want_run, DGL_WANT_PAUSED);
    if (qemu_in_vcpu_thread() && current_cpu) {
        qemu_system_vmstop_request_prepare();
        qemu_system_vmstop_request(RUN_STATE_PAUSED);
        async_run_on_cpu(current_cpu, dgl_hold_until_stopped, RUN_ON_CPU_HOST_PTR(s));
        cpu_exit(current_cpu);
    } else {
        qemu_bh_schedule(s->run_state_bh);
    }
}

static void dgl_resume(DglNodeMachineState *s, uint64_t generation)
{
    if (!dgl_take_generation(s, generation)) {
        return;
    }
    qatomic_set(&s->want_run, DGL_WANT_RUNNING);
    qemu_bh_schedule(s->run_state_bh);
}

/*
 * Report stops and restarts to the core (Paused / Resumed, BQL held), with the
 * generation of the last Pause / Resume applied. A gdbstub stop (dgl-debug.c)
 * or restart comes here too and reports that generation: the core matches it
 * against its latest request.
 */
static void dgl_vm_state_change(void *opaque, bool running, RunState state)
{
    DglNodeMachineState *s = opaque;

    if (running && s->grant_pending) {
        /* Before the vCPUs restart: they stop at once at the same boundary. */
        s->grant_pending = false;
        timer_mod(s->grant_timer, dgl_now_ns());
    }
    if (!running && state != RUN_STATE_PAUSED && state != RUN_STATE_DEBUG) {
        return; /* shutdown, migration, ...: not a debugger-visible pause */
    }
    if (!running && state == RUN_STATE_PAUSED &&
        qatomic_read(&s->want_run) == DGL_WANT_RUNNING) {
        /*
         * A Resume overtook the stop it was meant to end: restart. The stop
         * answers no current request, so it is not reported (it would carry
         * the Resume's generation).
         */
        qemu_bh_schedule(s->run_state_bh);
        return;
    }
    dgl_report_run_state(s, running);
}

/* ---- Async events from the core ------------------------------------------ */

/*
 * A native write (for example through a single active byte lane) can
 * modify backing RAM even while the CPU sees the proxy. Translate through
 * the declared view for invalidations only, without enabling CPU access.
 */
static MemoryRegion *dgl_invalidation_target(DglNodeMachineState *s,
                                             hwaddr addr, hwaddr *offset,
                                             hwaddr *len)
{
    if (s->ram_overlays) {
        for (unsigned i = 0; i < s->ram_overlays->len; i++) {
            MemoryRegion *mr = g_ptr_array_index(s->ram_overlays, i);
            hwaddr size = memory_region_size(mr);
            hwaddr delta = addr - mr->addr;

            if (addr >= mr->addr && delta < size) {
                *offset = mr->alias_offset + delta;
                *len = MIN(*len, size - delta);
                return mr->alias;
            }
        }
    }
    return address_space_translate(&address_space_memory, addr, offset, len,
                                   false, MEMTXATTRS_UNSPECIFIED);
}

/* A stopped VM is a serial context for a conservative whole-TB flush.
 * Validate the requested guest-physical range, including aliases, against this
 * machine's shared RAM before acknowledging it. */
static bool dgl_valid_invalidation(DglNodeMachineState *s, uint64_t addr, uint64_t len)
{
    if (!len || addr > UINT64_MAX - len || !tcg_enabled()) {
        return false;
    }
    rcu_read_lock();
    while (len) {
        hwaddr translated, chunk = len;
        MemoryRegion *mr = dgl_invalidation_target(s, addr, &translated,
                                                   &chunk);
        MemoryRegion *ram = MACHINE(s)->ram;
        bool managed = ram && memory_region_is_rom_device_view(mr) &&
                       memory_region_get_ram_addr(mr) ==
                       memory_region_get_ram_addr(ram);
        if (!chunk || (mr != ram && !managed)) {
            rcu_read_unlock();
            return false;
        }
        addr += chunk;
        len -= chunk;
    }
    rcu_read_unlock();
    return true;
}

/* Invalidate by QEMU RAM-block offset, not by guest physical address. Aliases
 * translate to the same backing block. Call with BQL held after validation. */
static void dgl_invalidate_live(DglNodeMachineState *s, uint64_t addr,
                                uint64_t len)
{
#ifdef CONFIG_TCG
    rcu_read_lock();
    while (len) {
        hwaddr translated, chunk = len;
        MemoryRegion *mr = dgl_invalidation_target(s, addr, &translated,
                                                   &chunk);
        ram_addr_t start = memory_region_get_ram_addr(mr) + translated;
        tb_invalidate_phys_range(NULL, start, start + chunk - 1);
        addr += chunk;
        len -= chunk;
    }
    rcu_read_unlock();
#endif
}

static DglMemory *dgl_memory_at(DglNodeMachineState *s, uint64_t base)
{
    GHashTableIter it;
    gpointer value;

    g_hash_table_iter_init(&it, s->memories);
    while (g_hash_table_iter_next(&it, NULL, &value)) {
        DglMemory *mem = value;
        if (mem->base == base) {
            return mem;
        }
    }
    return NULL;
}

DglMemory *dgl_managed_memory_at(DglNodeMachineState *s, uint64_t base)
{
    DglMemory *mem = dgl_memory_at(s, base);
    return mem && mem->writes ? mem : NULL;
}

static void dgl_update_memory_reads(DglMemory *mem)
{
    MemoryRegion *mr = &mem->writes->mr;
#ifdef CONFIG_TCG
    bool was_direct = memory_region_is_romd(mr);
#endif

    memory_region_rom_device_set_read_control(mr, mem->busy_until != 0,
                                              mem->deny_reads);
#ifdef CONFIG_TCG
    if (was_direct && !memory_region_is_romd(mr)) {
        /*
         * Break existing TB chains to this memory. Both physical and alias
         * fetches use the same RAM block and offset.
         */
        ram_addr_t first = memory_region_get_ram_addr(&mem->writes->mr) +
                           mem->writes->offset;
        tb_invalidate_phys_range(NULL, first, first + mem->size - 1);
    }
#endif
}

void dgl_memory_set_busy(DglMemory *mem, uint64_t deadline)
{
    mem->busy_until = deadline;
    dgl_update_memory_reads(mem);
}

bool dgl_memory_set_watch(DglMemory *mem, uint64_t start, uint32_t mask,
                          uint32_t shift)
{
#ifndef CONFIG_TCG
    return false;
#else
    MemoryRegion *mr = &mem->writes->mr;
    hwaddr first = 0, size = 0;

    if (mask) {
        uint64_t block;
        uint64_t end;

        if (shift > 4 || start < mem->base || (start & ((1U << shift) - 1))) {
            return false;
        }
        block = start - mem->base;
        end = (uint64_t)(32 - clz32(mask)) << shift;
        if (block >= mem->size || end > mem->size - block) {
            return false;
        }

        /* Keep the same slow pages as bits within the window change. */
        hwaddr page_size = qemu_target_page_size();
        hwaddr offset = mem->writes->offset + block;
        hwaddr watch_end = offset + MIN(mem->size - block, UINT64_C(32) << shift);

        first = QEMU_ALIGN_DOWN(offset, page_size);
        size = QEMU_ALIGN_UP(watch_end, page_size) - first;
    }

    mem->watch_start = mask ? start : 0;
    mem->watch_mask = mask;
    mem->watch_shift = mask ? shift : 0;
    if (memory_region_rom_device_set_read_watch(mr, first, size) && size) {
        ram_addr_t first_ram = memory_region_get_ram_addr(mr) + first;

        /* Cached or chained TBs on the watched pages can bypass TLB fill. */
        tb_invalidate_phys_range(NULL, first_ram, first_ram + size - 1);
    }
    return true;
#endif
}

bool dgl_set_boot_map(DglNodeMachineState *s, uint64_t vector_base,
                      bool alias_zero, uint64_t deny_base, Error **errp)
{
    DglMemory *boot = dgl_memory_at(s, vector_base);
    DglMemory *deny = deny_base == UINT64_MAX ? NULL :
                      dgl_managed_memory_at(s, deny_base);
    MemoryRegion *next_alias = NULL;

    if (!s->num_armv7m || !boot || !boot->physical || boot->size < 8 ||
        vector_base > UINT32_MAX - 7 || (vector_base & 3) ||
        dgl_memory_at(s, 0) ||
        (deny_base != UINT64_MAX && (!deny || !tcg_enabled()))) {
        error_setg(errp, "dgl-node: invalid boot map for vector base 0x%" PRIx64
                   " and read-denied base 0x%" PRIx64, vector_base, deny_base);
        return false;
    }

    if (!s->boot_memory) {
        ARMCPU *cpu = s->armv7m[0].cpu;
        CPUState *cs = CPU(cpu);
        int asidx = arm_feature(&cpu->env, ARM_FEATURE_EL3) ?
                    ARMASIdx_S : ARMASIdx_NS;
        AddressSpace *kernel_as = cpu_get_address_space(cs, asidx);

        /*
         * Retained ELF/RAM blobs would reload into the new view on reset.
         * The first core selection comes after the initial seed.
         */
        rom_discard_data_for_as(kernel_as);
        if (cs->as != kernel_as) {
            rom_discard_data_for_as(cs->as);
        }
    }
    for (unsigned i = 0; i < s->num_armv7m; i++) {
        ARMCPU *cpu = s->armv7m[i].cpu;
        cpu->m_reset_vector_address = vector_base;
        cpu->m_reset_vector_address_set = true;
    }

    memory_region_transaction_begin();
    if (alias_zero) {
        if (!boot->boot_alias) {
            g_autofree char *name = g_strdup_printf("dgl.boot@%" PRIx64,
                                                    vector_base);
            boot->boot_alias = g_new0(MemoryRegion, 1);
            memory_region_init_alias(boot->boot_alias, OBJECT(s), name,
                                     boot->physical, 0, boot->size);
            memory_region_set_enabled(boot->boot_alias, false);
            memory_region_add_subregion(get_system_memory(), 0,
                                        boot->boot_alias);
        }
        next_alias = boot->boot_alias;
    }
    if (s->zero_alias != next_alias) {
        if (s->zero_alias) {
            memory_region_set_enabled(s->zero_alias, false);
        }
        if (next_alias) {
            memory_region_set_enabled(next_alias, true);
        }
        s->zero_alias = next_alias;
    }
    if (s->read_blocked_memory != deny) {
        if (s->read_blocked_memory) {
            s->read_blocked_memory->deny_reads = false;
            dgl_update_memory_reads(s->read_blocked_memory);
        }
        if (deny) {
            deny->deny_reads = true;
            dgl_update_memory_reads(deny);
        }
        s->read_blocked_memory = deny;
    }
    s->boot_memory = boot;
    memory_region_transaction_commit();
    return true;
}

/* Off-thread rate changes must first commit the old cycle debit on the
 * vCPU. A synchronous work item also preserves the order of link events. */
static void dgl_clocked_update(CPUState *cs, run_on_cpu_data data)
{
    uint64_t hz = data.host_ulong;
    DglNodeMachineState *s = DGL_NODE_MACHINE(qdev_get_machine());

    icount_clocked_rate(hz);
    clock_update(s->cpu_clocks[0], CLOCK_PERIOD_FROM_HZ(hz));
}

static void dgl_set_cpu_clock(DglNodeMachineState *s, uint32_t cpu, uint64_t hz)
{
    uint64_t period = CLOCK_PERIOD_FROM_HZ(hz);

    if (cpu >= s->num_armv7m) {
        warn_report("dgl-node: SetCpuClock for unsupported CPU %u", cpu);
        return;
    }
    if ((hz && !period) || period > UINT64_MAX / DGL_SYSTICK_REF_DIVISOR) {
        warn_report("dgl-node: CPU %u clock %" PRIu64 " Hz is out of range", cpu, hz);
        return;
    }

    if (s->clocked) {
        if (hz > NANOSECONDS_PER_SECOND) {
            dgl_desc_fail("clocked Cortex-M rate exceeds 1 GHz");
        }
        if (s->event_thread_started && !qemu_cpu_is_self(first_cpu)) {
            run_on_cpu(first_cpu, dgl_clocked_update, RUN_ON_CPU_HOST_ULONG(hz));
            return;
        }
        icount_clocked_rate(hz);
    }
    clock_update(s->cpu_clocks[cpu], period);
}

typedef struct DglPermissionRange {
    hwaddr base;
    hwaddr end;
    uint32_t rights;
} DglPermissionRange;

#define DGL_MEMORY_ALL (DGL_MEMORY_NS_READ | DGL_MEMORY_NS_WRITE | \
                        DGL_MEMORY_NS_EXECUTE | DGL_MEMORY_S_READ | \
                        DGL_MEMORY_S_WRITE | DGL_MEMORY_S_EXECUTE)

static void dgl_append_permissions(GArray *ranges, DglPermissionRange range)
{
    if (range.rights == DGL_MEMORY_ALL) {
        return;
    }
    if (ranges->len) {
        DglPermissionRange *prev = &g_array_index(ranges, DglPermissionRange,
                                                  ranges->len - 1);

        if (prev->end == range.base && prev->rights == range.rights) {
            prev->end = range.end;
            return;
        }
    }
    g_array_append_val(ranges, range);
}

#ifdef CONFIG_TCG
static void dgl_flush_cpu_permissions(CPUState *cpu, run_on_cpu_data data)
{
    tlb_flush(cpu);
}
#endif

bool dgl_set_memory_permissions(DglNodeMachineState *s, hwaddr base, hwaddr size,
                                uint32_t rights)
{
    hwaddr end;
    GArray *next;

    if (base > UINT32_MAX || !size || size > (UINT64_C(1) << 32) - base ||
        (rights & ~DGL_MEMORY_ALL)) {
        return false;
    }
    end = base + size;
    next = g_array_new(false, false, sizeof(DglPermissionRange));
    if (!s->memory_permissions) {
        qemu_mutex_init(&s->memory_permissions_lock);
        s->memory_permissions = g_array_new(false, false,
                                             sizeof(DglPermissionRange));
    }
    {
        QEMU_LOCK_GUARD(&s->memory_permissions_lock);
        GArray *prev = s->memory_permissions;
        bool inserted = false;

        for (unsigned i = 0; i < prev->len; i++) {
            DglPermissionRange r = g_array_index(prev, DglPermissionRange, i);

            if (r.base < base) {
                DglPermissionRange prefix = {r.base, MIN(base, r.end), r.rights};

                dgl_append_permissions(next, prefix);
            }
            if (r.end > base && !inserted) {
                dgl_append_permissions(next, (DglPermissionRange){base, end, rights});
                inserted = true;
            }
            if (r.end > end) {
                DglPermissionRange suffix = {MAX(end, r.base), r.end, r.rights};

                dgl_append_permissions(next, suffix);
            }
        }
        if (!inserted) {
            dgl_append_permissions(next, (DglPermissionRange){base, end, rights});
        }
        s->memory_permissions = next;
        g_array_unref(prev);
    }

#ifdef CONFIG_TCG
    if (s->num_armv7m) {
        if (dgl_valid_invalidation(s, base, size)) {
            dgl_invalidate_live(s, base, size);
        } else {
            queue_tb_flush(CPU(s->armv7m[0].cpu));
        }
        for (unsigned i = 0; i < s->num_armv7m; i++) {
            CPUState *cpu = CPU(s->armv7m[i].cpu);

            async_run_on_cpu(cpu, dgl_flush_cpu_permissions, RUN_ON_CPU_NULL);
            cpu_exit(cpu);
        }
    }
#endif
    return true;
}

int dgl_bus_permissions(void *opaque, hwaddr addr, unsigned size, MemTxAttrs attrs,
                        bool *split_page)
{
    DglNodeMachineState *s = opaque;
    uint32_t rights = DGL_MEMORY_ALL;
#ifdef CONFIG_TCG
    hwaddr page = addr & TARGET_PAGE_MASK;
    hwaddr page_end = page + TARGET_PAGE_SIZE;
#endif

    *split_page = false;
    QEMU_LOCK_GUARD(&s->memory_permissions_lock);
    for (unsigned i = 0; i < s->memory_permissions->len; i++) {
        DglPermissionRange r = g_array_index(s->memory_permissions,
                                              DglPermissionRange, i);
        if (r.base < addr + size && r.end > addr) {
            rights &= r.rights;
        }
#ifdef CONFIG_TCG
        if ((r.base > page && r.base < page_end) ||
            (r.end > page && r.end < page_end)) {
            *split_page = true;
        }
        if (r.base >= page_end && r.base >= addr + size) {
            break;
        }
#endif
    }

    return (attrs.secure ? rights >> 3 : rights) & (PAGE_READ | PAGE_WRITE | PAGE_EXEC);
}

void dgl_bus_fault(void *opaque, hwaddr addr, unsigned size, MemTxAttrs attrs,
                   bool write, uint64_t pc)
{
    DglNodeMachineState *s = opaque;
    uint64_t value = 0;

    /* A page fragment of a compound access can have a non-bus width. */
    if (size > 8 || !is_power_of_2(size)) {
        size = 1;
    }
    BQL_LOCK_GUARD();
    if (s->link) {
        dgl_link_mmio(s->link, dgl_current_cpu(), DGL_MMIO_REGION_MEMORY_FAULT,
                      addr, size, write, dgl_now_ns(), pc, &value, dgl_apply_sync,
                      s, dgl_mmio_attrs(attrs), 0);
    }
}

static bool dgl_apply_event(DglNodeMachineState *s, const DglEvent *ev)
{
    qemu_irq irq;

    if (s->coherency_failed && ev->kind != DGL_EV_SHUTDOWN) {
        return false;
    }
    switch (ev->kind) {
    case DGL_EV_SET_IRQ:
        /* line is a crossing id (D-43), mapped through the crossing table. */
        irq = g_hash_table_lookup(s->crossing_in, GUINT_TO_POINTER(ev->line));
        if (!irq) {
            warn_report("dgl-node: SetIrq for unknown crossing %u", ev->line);
            break;
        }
        qemu_set_irq(irq, ev->level);
        break;
    case DGL_EV_PULSE_IRQ:
        /*
         * A model's pulse (DGL-63): both edges inside the caller's BQL
         * section, so the vCPU never runs while the line is high and the
         * NVIC latches exactly one pending interrupt.
         */
        irq = g_hash_table_lookup(s->crossing_in, GUINT_TO_POINTER(ev->line));
        if (!irq) {
            warn_report("dgl-node: PulseIrq for unknown crossing %u", ev->line);
            break;
        }
        qemu_irq_pulse(irq);
        break;
    case DGL_EV_BOOT_MAP: {
        Error *err = NULL;

        if (ev->level > 1) {
            error_setg(&err, "dgl-node: invalid boot alias flag %u", ev->level);
        } else if (dgl_set_boot_map(s, ev->addr, ev->level, ev->range_len,
                                    &err)) {
            break;
        }
        error_report_err(err);
        qemu_system_shutdown_request_with_code(SHUTDOWN_CAUSE_HOST_ERROR,
                                               EXIT_FAILURE);
        return false;
    }
    case DGL_EV_MEMORY_WATCH: {
        DglMemory *mem = dgl_managed_memory_at(s, ev->addr);
        if (!mem || !tcg_enabled() ||
            !dgl_memory_set_watch(mem, ev->range_len, ev->line, ev->level)) {
            error_report("dgl-node: invalid read watch for 0x%" PRIx64, ev->addr);
            qemu_system_shutdown_request_with_code(SHUTDOWN_CAUSE_HOST_ERROR,
                                                   EXIT_FAILURE);
            return false;
        }
        break;
    }
    case DGL_EV_MEMORY_PERMISSIONS:
        if (!s->memory_permissions ||
            !dgl_set_memory_permissions(s, ev->addr, ev->range_len, ev->line)) {
            error_report("dgl-node: invalid memory permissions for 0x%" PRIx64,
                         ev->addr);
            qemu_system_shutdown_request_with_code(SHUTDOWN_CAUSE_HOST_ERROR,
                                                   EXIT_FAILURE);
            return false;
        }
        break;
    case DGL_EV_MEMORY_BUSY: {
        DglMemory *mem = dgl_managed_memory_at(s, ev->addr);
        if (!mem || !tcg_enabled()) {
            error_report("dgl-node: invalid managed memory busy event for 0x%"
                         PRIx64, ev->addr);
            qemu_system_shutdown_request_with_code(SHUTDOWN_CAUSE_HOST_ERROR,
                                                   EXIT_FAILURE);
            return false;
        }
        dgl_memory_set_busy(mem, ev->time_ns);
        break;
    }
    case DGL_EV_SET_CPU_CLOCK:
        dgl_set_cpu_clock(s, ev->line, ev->clock_hz);
        break;
    case DGL_EV_SCHEDULE_TIMER:
        dgl_schedule_timer(s, ev->token, ev->time_ns);
        break;
    case DGL_EV_CANCEL_TIMER:
        /* Unknown tokens have fired already; the core ignores that TimerFired. */
        g_hash_table_remove(s->timers, &ev->token);
        break;
    case DGL_EV_PAUSE:
        dgl_pause(s, ev->token); /* token: the request generation (v9) */
        break;
    case DGL_EV_RESUME:
        dgl_resume(s, ev->token);
        break;
    case DGL_EV_UART_RX:
        dgl_uart_rx(s, ev->line, ev->data, MIN(ev->len, (uint32_t)DGL_UART_RX_MAX));
        break;
    case DGL_EV_TIME_GRANT:
        dgl_time_grant(s, ev->time_ns);
        break;
    case DGL_EV_INVALIDATE_RANGE: {
        bool valid = dgl_valid_invalidation(s, ev->addr, ev->range_len);
        if (ev->token != 0 && runstate_is_running()) {
            valid = false; /* host writes require the stopped, acknowledged path */
        }
        if (valid) {
#ifdef CONFIG_TCG
            if (runstate_is_running()) {
                dgl_invalidate_live(s, ev->addr, ev->range_len);
            } else {
                tb_flush__exclusive_or_serial();
            }
#endif
        }
        if (ev->token != 0 || !valid) {
            if (dgl_link_invalidated(s->link, ev->token, valid ? 0 : 1) != DGL_OK) {
                warn_report_once("dgl-node: failed to acknowledge code invalidation");
            }
        }
        if (!valid && ev->token == 0) {
            s->coherency_failed = true;
            qemu_system_shutdown_request(SHUTDOWN_CAUSE_HOST_QMP_QUIT);
            return false;
        }
        break;
    }
    case DGL_EV_SHUTDOWN:
        qemu_system_shutdown_request(SHUTDOWN_CAUSE_HOST_QMP_QUIT);
        return false;
    default:
        warn_report("dgl-node: unknown event kind %u", ev->kind);
        break;
    }
    return true;
}

void dgl_node_apply(DglNodeMachineState *s, const DglEvent *ev)
{
    dgl_apply_event(s, ev);
}

static void *dgl_event_thread(void *opaque)
{
    DglNodeMachineState *s = opaque;
    DglEvent ev;
    bool running = true;

    while (running && !qatomic_read(&s->stopping)) {
        int rc = dgl_link_wait_event(s->link, &ev, DGL_EVENT_POLL_MS);
        if (rc == 0) {
            continue;
        }
        if (rc < 0) {
            /*
             * The core closed the link or its process is gone (the link's
             * liveness check). Nothing else may notice: a paused VM
             * makes no link calls, so without this request an engine whose
             * core was killed would run forever. The request only sets a flag
             * and wakes the main loop, so it needs no BQL.
             */
            if (!qatomic_read(&s->stopping)) {
                error_report("dgl-node: link to the core closed; shutting down");
                qemu_system_shutdown_request_with_code(SHUTDOWN_CAUSE_HOST_ERROR,
                                                       EXIT_FAILURE);
            }
            break;
        }
        /*
         * Apply everything already queued in one BQL section, so the guest
         * sees a batch of line changes at once (DGL-59). A pulse is a single
         * PulseIrq event (DGL-63): sent as SetIrq 1 then 0, the event thread
         * could wake between the two frames, and the vCPU would take the IRQ
         * while the line is still high and the NVIC re-pend it.
         */
        bql_lock();
        running = dgl_apply_event(s, &ev);
        while (running && dgl_link_wait_event(s->link, &ev, 0) == 1) {
            running = dgl_apply_event(s, &ev);
        }
        bql_unlock();
    }
    return NULL;
}

void dgl_node_open_link(DglNodeMachineState *s)
{
    char err[256] = "";

    /* Stable-read bounds use a fixed ns shift. Clocked CPUs need exact
     * I/O timestamps until a cycle-aware bound is available. */
    s->stable_reads = !s->clocked && !getenv("DGL_MMIO_TRACE");
    s->link = dgl_link_open(s->link_name, s->node_name, err, sizeof(err));
    if (!s->link) {
        error_report("dgl-node: cannot open link '%s': %s", s->link_name, err);
        exit(1);
    }
    s->reported_running = -1;
    s->run_gen = 0;
    s->reported_gen = 0;
    s->run_state_bh = qemu_bh_new(dgl_run_state_bh, s);
    s->vm_state = qemu_add_vm_change_state_handler(dgl_vm_state_change, s);
    s->machine_ready.notify = dgl_machine_ready;
    qemu_add_machine_init_done_notifier(&s->machine_ready);
    if (dgl_link_lockstep(s->link)) {
        /* The first boundary is virtual time 0: no instruction runs before a grant. */
        s->grant_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, dgl_grant_cb, s);
        timer_mod(s->grant_timer, dgl_now_ns());
    }
    if (s->ethernet && !s->grant_timer) {
        dgl_desc_fail("the Ethernet prototype requires the lockstep barrier");
    }
}

