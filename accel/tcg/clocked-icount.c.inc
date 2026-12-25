/*
 * Clocked execution for a single TCG CPU. Included by icount-common.c so the
 * default clock, instruction accounting and idle warp have no mode checks.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
typedef struct CycleEpoch {
    uint64_t hz;
    int64_t origin;
    /* Remainder in billionths of a cycle. Negative while a timer splits
     * an instruction interval and part of that cycle has already elapsed. */
    int64_t phase;
    uint8_t refill;
    uint8_t lines;
    uint16_t wait;
} CycleEpoch;

static CycleEpoch epoch;
bool icount_clocked;
uint8_t icount_refill_pending;
bool icount_memory_timing;
uint8_t icount_memory_lines;

/* A transfer may straddle a timer deadline. Carry its unpaid cycles
 * into the next slice without delaying delivery of the timer. */
void icount_memory_wait(CPUState *cpu, unsigned cycles)
{
    unsigned pay = MIN(cycles, cpu->neg.icount_decr.u16.low);

    cpu->neg.icount_decr.u16.low -= pay;
    epoch.wait += cycles - pay;
}

/*
 * qemu_icount is a cycle count in this mode. Keep the existing idle warp
 * bias in ns. Rebase only at a rate change or a deadline within a cycle.
 * The quotient and remainder are exact even after long uninterrupted runs.
 */
static int64_t cycle_elapsed(int64_t raw, int64_t *phase)
{
    uint64_t hz = qatomic_read(&epoch.hz);
    uint64_t cycles = raw - qatomic_read(&epoch.origin);
    int64_t rem = qatomic_read(&epoch.phase);
    uint64_t hi, lo;

    if (!cycles) {
        *phase = rem;
        return 0;
    }
    mulu64(&lo, &hi, cycles, NANOSECONDS_PER_SECOND);
    if (rem < 0) {
        hi -= lo < -rem;
    }
    lo += rem;
    if (rem > 0) {
        hi += lo < rem;
    }
    if (likely(!hi)) {
        *phase = lo % hz;
        return lo / hz;
    }
    *phase = divu128(&lo, &hi, hz);
    return lo;
}

static int64_t clocked_get(void)
{
    int64_t now, phase;
    unsigned seq;

    do {
        seq = seqlock_read_begin(&timers_state.vm_clock_seqlock);
        int64_t count = icount_get_raw_locked();
        now = qatomic_read(&timers_state.qemu_icount_bias) +
              cycle_elapsed(count, &phase);
    } while (seqlock_read_retry(&timers_state.vm_clock_seqlock, seq));
    return now;
}

static void cycle_rebase(uint64_t hz, int64_t partial_ns)
{
    int64_t phase, ns, raw;

    seqlock_write_lock(&timers_state.vm_clock_seqlock,
                       &timers_state.vm_clock_lock);
    raw = icount_get_raw_locked();
    ns = cycle_elapsed(raw, &phase);
    qatomic_set(&timers_state.qemu_icount_bias,
                timers_state.qemu_icount_bias + ns + partial_ns);
    qatomic_set(&epoch.origin, raw);
    /* Positive remainder is sub-ns time. Negative remainder is progress
     * towards a cycle, and follows that cycle through a rate change. */
    if (phase > 0 && epoch.hz != hz) {
        phase = phase * hz / epoch.hz;
    }
    qatomic_set(&epoch.phase, phase - partial_ns * (int64_t)hz);
    qatomic_set(&epoch.hz, hz);
    seqlock_write_unlock(&timers_state.vm_clock_seqlock,
                         &timers_state.vm_clock_lock);
}

void icount_clocked_rate(uint64_t hz)
{
    /* Zero HCLK uses the core's existing clock-stop input. No cycles
     * retire while stopped. Preserve the last phase for the restart. */
    if (hz && hz != epoch.hz) {
        cycle_rebase(hz, 0);
        if (current_cpu && current_cpu->running) {
            cpu_exit(current_cpu);
        }
    }
}

/* Called with the vCPU stopped between execution slices. Do not fast
 * forward an active instruction beyond a peripheral deadline or grant.
 * Bound the slice to the 16-bit debit so a taken branch can never borrow
 * from the next slice without explicitly recording its refill. */
bool icount_clocked_prepare(CPUState *cpu)
{
    int64_t deadline, phase, limit;
    bool active;

    replay_mutex_lock();
    bql_lock();
    active = (!cpu->halted || cpu_has_work(cpu)) &&
             !qatomic_read(&cpu->clock_stopped) &&
             !qatomic_read(&cpu->memory_stall);
    assert(!cpu->neg.icount_decr.u16.low && !cpu->icount_extra);
    deadline = qemu_clock_deadline_ns_all(QEMU_CLOCK_VIRTUAL,
                                         QEMU_TIMER_ATTR_ALL);
    if (deadline < 0 || deadline > INT32_MAX) {
        deadline = INT32_MAX;
    }
    cycle_elapsed(timers_state.qemu_icount, &phase);
    limit = ((deadline + 1) * (int64_t)epoch.hz - 1 - phase) /
            NANOSECONDS_PER_SECOND;
    if (limit == 0 && deadline > 0 && active) {
        cycle_rebase(epoch.hz, deadline);
    }
    cpu->icount_budget = MIN(limit, UINT16_MAX);
    cpu->neg.icount_decr.u16.low = cpu->icount_budget;
    if (epoch.wait && active) {
        unsigned pay = MIN(epoch.wait, cpu->icount_budget);
        cpu->neg.icount_decr.u16.low -= pay;
        epoch.wait -= pay;
    }
    if (icount_refill_pending && cpu->neg.icount_decr.u16.low && active) {
        cpu->neg.icount_decr.u16.low--;
        icount_refill_pending = 0;
    }
    bql_unlock();
    /* Dispatch due timers before entering the CPU exception path. */
    return cpu->neg.icount_decr.u16.low != 0;
}

void icount_clocked_reset(void)
{
    /* A reset discards the old pipeline, never elapsed virtual time. */
    cycle_rebase(epoch.hz, 0);
    if (epoch.phase < 0) {
        qatomic_set(&epoch.phase, 0);
    }
    icount_refill_pending = 0;
    epoch.wait = 0;
}

static int clocked_pre_save(void *opaque)
{
    epoch.lines = icount_memory_lines;
    epoch.refill = icount_refill_pending;
    return 0;
}

static int clocked_post_load(void *opaque, int version_id)
{
    icount_memory_lines = version_id >= 2 ? epoch.lines : 0;
    if (version_id < 2) {
        epoch.wait = 0;
    }
    icount_refill_pending = epoch.refill;
    return epoch.hz && epoch.hz <= NANOSECONDS_PER_SECOND &&
           epoch.phase > -NANOSECONDS_PER_SECOND &&
           epoch.phase < (int64_t)epoch.hz && epoch.origin >= 0 &&
           icount_refill_pending <= 1 ? 0 : -EINVAL;
}

static const VMStateDescription clocked_vmstate = {
    .name = "tcg/clocked-icount",
    .version_id = 2,
    .minimum_version_id = 1,
    .pre_save = clocked_pre_save,
    .post_load = clocked_post_load,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT64(hz, CycleEpoch),
        VMSTATE_INT64(origin, CycleEpoch),
        VMSTATE_INT64(phase, CycleEpoch),
        VMSTATE_UINT8(refill, CycleEpoch),
        VMSTATE_UINT8_V(lines, CycleEpoch, 2),
        VMSTATE_UINT16_V(wait, CycleEpoch, 2),
        VMSTATE_END_OF_LIST()
    },
};

bool icount_clocked_init(uint64_t hz, Error **errp)
{
    AccelOpsClass *ops = ACCEL_GET_CLASS(current_accel())->ops;

    if (icount_enabled() != ICOUNT_PRECISE || icount_sleep ||
        replay_mode != REPLAY_MODE_NONE || icount_align_option ||
        !hz || hz > NANOSECONDS_PER_SECOND || icount_clocked) {
        error_setg(errp, "clocked CPU requires one core and fixed icount "
                   "with sleep=off, no align and no QEMU record/replay");
        return false;
    }
    epoch.hz = hz;
    icount_clocked = true;
    ops->get_virtual_clock = clocked_get;
    ops->get_elapsed_ticks = clocked_get;
    vmstate_register_any(NULL, &clocked_vmstate, &epoch);
    return true;
}
