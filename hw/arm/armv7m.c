/*
 * ARMV7M System emulation.
 *
 * Copyright (c) 2006-2007 CodeSourcery.
 * Written by Paul Brook
 *
 * This code is licensed under the GPL.
 */

#include "qemu/osdep.h"
#include "exec/clocked-icount.h"
#include "hw/arm/armv7m.h"
#include "qapi/error.h"
#include "hw/core/sysbus.h"
#include "hw/core/irq.h"
#include "hw/arm/boot.h"
#include "hw/core/loader.h"
#include "hw/core/qdev-properties.h"
#include "hw/core/qdev-clock.h"
#include "elf.h"
#include "system/reset.h"
#include "system/runstate.h"
#include "qemu/error-report.h"
#include "qemu/module.h"
#include "qemu/log.h"
#include "qemu/main-loop.h"
#include "qemu/timer.h"
#include "target/arm/tcg/idau.h"
#include "target/arm/cpu.h"
#include "target/arm/cpu-features.h"
#include "target/arm/cpu-qom.h"
#include "migration/vmstate.h"

/* Bitbanded IO.  Each word corresponds to a single bit.  */

/* Get the byte address of the real memory for a bitband access.  */
static inline hwaddr bitband_addr(BitBandState *s, hwaddr offset)
{
    return s->base | (offset & 0x1ffffff) >> 5;
}

static MemTxResult bitband_read(void *opaque, hwaddr offset,
                                uint64_t *data, unsigned size, MemTxAttrs attrs)
{
    BitBandState *s = opaque;
    uint8_t buf[4];
    MemTxResult res;
    int bitpos, bit;
    hwaddr addr;

    assert(size <= 4);

    /* Find address in underlying memory and round down to multiple of size */
    addr = bitband_addr(s, offset) & (-size);
    res = address_space_read(&s->source_as, addr, attrs, buf, size);
    if (res) {
        return res;
    }
    /* Bit position in the N bytes read... */
    bitpos = (offset >> 2) & ((size * 8) - 1);
    /* ...converted to byte in buffer and bit in byte */
    bit = (buf[bitpos >> 3] >> (bitpos & 7)) & 1;
    *data = bit;
    return MEMTX_OK;
}

static MemTxResult bitband_write(void *opaque, hwaddr offset, uint64_t value,
                                 unsigned size, MemTxAttrs attrs)
{
    BitBandState *s = opaque;
    uint8_t buf[4];
    MemTxResult res;
    int bitpos, bit;
    hwaddr addr;

    assert(size <= 4);

    /* Find address in underlying memory and round down to multiple of size */
    addr = bitband_addr(s, offset) & (-size);
    res = address_space_read(&s->source_as, addr, attrs, buf, size);
    if (res) {
        return res;
    }
    /* Bit position in the N bytes read... */
    bitpos = (offset >> 2) & ((size * 8) - 1);
    /* ...converted to byte in buffer and bit in byte */
    bit = 1 << (bitpos & 7);
    if (value & 1) {
        buf[bitpos >> 3] |= bit;
    } else {
        buf[bitpos >> 3] &= ~bit;
    }
    return address_space_write(&s->source_as, addr, attrs, buf, size);
}

static const MemoryRegionOps bitband_ops = {
    .read_with_attrs = bitband_read,
    .write_with_attrs = bitband_write,
    .endianness = DEVICE_NATIVE_ENDIAN,
    .impl.min_access_size = 1,
    .impl.max_access_size = 4,
    .valid.min_access_size = 1,
    .valid.max_access_size = 4,
};

static void bitband_init(Object *obj)
{
    BitBandState *s = BITBAND(obj);
    SysBusDevice *dev = SYS_BUS_DEVICE(obj);

    memory_region_init_io(&s->iomem, obj, &bitband_ops, s,
                          "bitband", 0x02000000);
    sysbus_init_mmio(dev, &s->iomem);
}

static void bitband_realize(DeviceState *dev, Error **errp)
{
    BitBandState *s = BITBAND(dev);

    if (!s->source_memory) {
        error_setg(errp, "source-memory property not set");
        return;
    }

    address_space_init(&s->source_as, s->source_memory, "bitband-source");
}

/* Board init.  */

static const hwaddr bitband_input_addr[ARMV7M_NUM_BITBANDS] = {
    0x20000000, 0x40000000
};

static const hwaddr bitband_output_addr[ARMV7M_NUM_BITBANDS] = {
    0x22000000, 0x42000000
};

static MemTxResult v7m_sysreg_ns_write(void *opaque, hwaddr addr,
                                       uint64_t value, unsigned size,
                                       MemTxAttrs attrs)
{
    MemoryRegion *mr = opaque;

    if (attrs.secure) {
        /* S accesses to the alias act like NS accesses to the real region */
        attrs.secure = 0;
        return memory_region_dispatch_write(mr, addr, value,
                                            size_memop(size) | MO_LE, attrs);
    } else {
        /* NS attrs are RAZ/WI for privileged, and BusFault for user */
        if (attrs.user) {
            return MEMTX_ERROR;
        }
        return MEMTX_OK;
    }
}

static MemTxResult v7m_sysreg_ns_read(void *opaque, hwaddr addr,
                                      uint64_t *data, unsigned size,
                                      MemTxAttrs attrs)
{
    MemoryRegion *mr = opaque;

    if (attrs.secure) {
        /* S accesses to the alias act like NS accesses to the real region */
        attrs.secure = 0;
        return memory_region_dispatch_read(mr, addr, data,
                                           size_memop(size) | MO_LE, attrs);
    } else {
        /* NS attrs are RAZ/WI for privileged, and BusFault for user */
        if (attrs.user) {
            return MEMTX_ERROR;
        }
        *data = 0;
        return MEMTX_OK;
    }
}

static const MemoryRegionOps v7m_sysreg_ns_ops = {
    .read_with_attrs = v7m_sysreg_ns_read,
    .write_with_attrs = v7m_sysreg_ns_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
};

static MemTxResult v7m_systick_write(void *opaque, hwaddr addr,
                                     uint64_t value, unsigned size,
                                     MemTxAttrs attrs)
{
    ARMv7MState *s = opaque;
    MemoryRegion *mr;

    /* Direct the access to the correct systick */
    mr = sysbus_mmio_get_region(SYS_BUS_DEVICE(&s->systick[attrs.secure]), 0);
    return memory_region_dispatch_write(mr, addr, value,
                                        size_memop(size) | MO_LE, attrs);
}

static MemTxResult v7m_systick_read(void *opaque, hwaddr addr,
                                    uint64_t *data, unsigned size,
                                    MemTxAttrs attrs)
{
    ARMv7MState *s = opaque;
    MemoryRegion *mr;

    /* Direct the access to the correct systick */
    mr = sysbus_mmio_get_region(SYS_BUS_DEVICE(&s->systick[attrs.secure]), 0);
    return memory_region_dispatch_read(mr, addr, data,
                                       size_memop(size) | MO_LE, attrs);
}

static const MemoryRegionOps v7m_systick_ops = {
    .read_with_attrs = v7m_systick_read,
    .write_with_attrs = v7m_systick_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
};

/*
 * Unassigned portions of the PPB space are RAZ/WI for privileged
 * accesses, and fault for non-privileged accesses.
 */
static MemTxResult ppb_default_read(void *opaque, hwaddr addr,
                                    uint64_t *data, unsigned size,
                                    MemTxAttrs attrs)
{
    qemu_log_mask(LOG_UNIMP, "Read of unassigned area of PPB: offset 0x%x\n",
                  (uint32_t)addr);
    if (attrs.user) {
        return MEMTX_ERROR;
    }
    *data = 0;
    return MEMTX_OK;
}

static MemTxResult ppb_default_write(void *opaque, hwaddr addr,
                                     uint64_t value, unsigned size,
                                     MemTxAttrs attrs)
{
    qemu_log_mask(LOG_UNIMP, "Write of unassigned area of PPB: offset 0x%x\n",
                  (uint32_t)addr);
    if (attrs.user) {
        return MEMTX_ERROR;
    }
    return MEMTX_OK;
}

static const MemoryRegionOps ppb_default_ops = {
    .read_with_attrs = ppb_default_read,
    .write_with_attrs = ppb_default_write,
    .endianness = DEVICE_NATIVE_ENDIAN,
    .valid.min_access_size = 1,
    .valid.max_access_size = 8,
};

static void armv7m_cpuclk_update(void *opaque, ClockEvent event)
{
    ARMv7MState *s = opaque;

    if (s->coresight.cpu && s->coresight.dwt_cycle_counter) {
        dgl_dwt_set_hclk(&s->coresight.dwt, clock_get_hz(s->cpuclk));
    }

    if (s->stop_on_no_cpu_clock && s->cpu) {
        CPUState *cs = CPU(s->cpu);
        bool stopped = !clock_is_enabled(s->cpuclk);

        if (qatomic_xchg(&cs->clock_stopped, stopped) != stopped) {
            cpu_exit(cs);
        }
    }
}

static void armv7m_instance_init(Object *obj)
{
    ARMv7MState *s = ARMV7M(obj);
    int i;

    /* Can't init the cpu here, we don't yet know which model to use */

    memory_region_init(&s->container, obj, "armv7m-container", UINT64_MAX);

    object_initialize_child(obj, "nvic", &s->nvic, TYPE_NVIC);
    object_property_add_alias(obj, "num-irq",
                              OBJECT(&s->nvic), "num-irq");
    object_property_add_alias(obj, "num-prio-bits",
                              OBJECT(&s->nvic), "num-prio-bits");

    object_initialize_child(obj, "systick-reg-ns", &s->systick[M_REG_NS],
                            TYPE_SYSTICK);
    /*
     * We can't initialize the secure systick here, as we don't know
     * yet if we need it.
     */

    for (i = 0; i < ARRAY_SIZE(s->bitband); i++) {
        object_initialize_child(obj, "bitband[*]", &s->bitband[i],
                                TYPE_BITBAND);
    }

    s->refclk = qdev_init_clock_in(DEVICE(obj), "refclk", NULL, NULL, 0);
    s->cpuclk = qdev_init_clock_in(DEVICE(obj), "cpuclk",
                                  armv7m_cpuclk_update, s, ClockUpdate);
}

static ARMHaltReason armv7m_wait_reason(ARMv7MState *s)
{
    ARMHaltReason reason = qatomic_read(&s->cpu->env.halt_reason);

    return (reason == HALT_WFI || reason == HALT_WFE) ? reason : NOT_HALTED;
}

static bool armv7m_sleep_level(ARMv7MState *s)
{
    return qatomic_read(&s->sleep_report_enabled) && s->sleeping &&
           armv7m_wait_reason(s) != NOT_HALTED;
}

static void armv7m_publish_sleep(void *opaque)
{
    ARMv7MState *s = opaque;
    bool level = armv7m_sleep_level(s);

    /* A wake may have arrived just before the CPU acquired the BQL. */
    if (level && !s->sleep_report_level && cpu_has_work(CPU(s->cpu))) {
        return;
    }
    if (s->sleep_report_level != level) {
        s->sleep_report_level = level;
        qemu_set_irq(s->sleeping, level);
    }
}

static void armv7m_finish_sleep_wake(void *opaque)
{
    ARMv7MState *s = opaque;

    qatomic_set(&s->sleep_wake_state, M_SLEEP_WAKE_READY);
    qemu_cpu_kick(CPU(s->cpu));
}

static bool armv7m_sleep_wake_requested(ARMv7MState *s, ARMHaltReason reason)
{
    return reason != NOT_HALTED &&
           (cpu_test_interrupt(CPU(s->cpu), CPU_INTERRUPT_HARD) ||
            (reason == HALT_WFE && qatomic_read(&s->cpu->env.event_register)));
}

static void armv7m_start_sleep_wake(void *opaque)
{
    ARMv7MState *s = opaque;
    uint32_t delay;
    int64_t now;

    BQL_LOCK_GUARD();
    if (s->sleep_wake_state != M_SLEEP_WAKE_IDLE ||
        s->sleep_held || s->sleep_released ||
        !armv7m_sleep_wake_requested(s, armv7m_wait_reason(s))) {
        return;
    }

    delay = s->sleep_wake_fast ? s->sleep_wake_fast_delay_ns :
                               s->sleep_wake_delay_ns;
    if (!delay) {
        armv7m_finish_sleep_wake(s);
        return;
    }
    now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    qatomic_set(&s->sleep_wake_state, M_SLEEP_WAKE_PENDING);
    timer_mod_ns(s->sleep_wake_timer, MIN(now, INT64_MAX - delay) + delay);
}

static void armv7m_sleep_wake_input(void *opaque, int n, int level)
{
    ARMv7MState *s = opaque;

    s->sleep_wake_fast = level != 0;
}

static void armv7m_notify_sleep(void *opaque, bool defer)
{
    ARMv7MState *s = opaque;
    ARMHaltReason reason = armv7m_wait_reason(s);

    if (s->fetch_deadline && reason == NOT_HALTED) {
        if (!defer && qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) < s->fetch_deadline) {
            /* Deterministic corruption: discard the first fetched halfword. */
            s->cpu->env.regs[15] += 2;
        }
        s->fetch_deadline = 0;
    }
    if (!defer && reason != NOT_HALTED &&
        !qatomic_read(&s->sleep_report_enabled) &&
        !armv7m_sleep_wake_requested(s, reason)) {
        /* An ordinary wait needs no BQL handoff before a wake arrives. */
        return;
    }
    BQL_LOCK_GUARD();
    if (s->sleep_wake_timer) {
        if (armv7m_wait_reason(s) == NOT_HALTED) {
            if (s->sleep_wake_state == M_SLEEP_WAKE_PENDING) {
                timer_del(s->sleep_wake_timer);
            }
            qatomic_set(&s->sleep_wake_state, M_SLEEP_WAKE_IDLE);
        } else {
            /* Check for a wake that arrived during wait entry. */
            armv7m_start_sleep_wake(s);
        }
    }
    if (defer) {
        /* Reset and input changes can run while applying a bridge reply. */
        if (armv7m_sleep_level(s) != s->sleep_report_level) {
            timer_mod_ns(s->sleep_report_timer,
                         qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL));
        }
    } else {
        armv7m_publish_sleep(s);
    }
}

static void armv7m_sleep_report_input(void *opaque, int n, int level)
{
    ARMv7MState *s = opaque;

    qatomic_set(&s->sleep_report_enabled, level != 0);
    qatomic_set(&s->cpu->m_sleep_notify,
                (s->sleep_report_enabled || s->sleep_wake_timer ||
                 s->enable_sleep_signals) ?
                armv7m_notify_sleep : NULL);
    armv7m_notify_sleep(s, true);
}

/* SoC requests are qualified by the flash, clock and debug models. */
static void armv7m_memory_line(void *opaque, int n, int level)
{
#ifdef CONFIG_TCG
    ARMv7MState *s = opaque;

    if (s->memory_timing && icount_clocked) {
        icount_memory_lines = deposit32(icount_memory_lines, n, 1, !!level);
    }
#endif
}

static void armv7m_short_fetch(void *opaque, int n, int level)
{
    ARMv7MState *s = opaque;
    s->short_fetch = level;
}

static void armv7m_skip_wfe(void *opaque, int n, int level)
{
    ARMv7MState *s = opaque;
    s->skip_wfe = level;
}

static void armv7m_tick_wake(void *opaque, int n, int level)
{
    ARMv7MState *s = opaque;
    s->tick_wake = level;
}

static bool armv7m_sleep_prepare(void *opaque, bool wfe)
{
    ARMv7MState *s = opaque;
    CPUARMState *env = &s->cpu->env;
    qemu_irq request = wfe ? s->deep_wfe : s->deep_wfi;
    bool deep = request && (env->v7m.scr[M_REG_NS] & R_V7M_SCR_SLEEPDEEP_MASK);
    bool already_awake;

    s->fetch_deadline = 0;
    if (!deep) {
        if (s->short_fetch && env->regs[15] < 0x20000000) {
            s->fetch_deadline = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) +
                                clock_ticks_to_ns(s->cpuclk, 2);
        }
        return !s->sleep_wake_timer ||
               (!(wfe && qatomic_xchg(&env->event_register, false)) &&
                !cpu_has_work(CPU(s->cpu)));
    }

    BQL_LOCK_GUARD();

    /* Recheck for a wake that arrived before acquiring the BQL. */
    already_awake = wfe ? qatomic_xchg(&env->event_register, false) :
                         cpu_has_work(CPU(s->cpu));
    if (already_awake) {
        return false;
    }

    qatomic_set(&s->sleep_released, false);
    qatomic_set(&s->sleep_held, true);
    s->sleep_wait = wfe ? HALT_WFE : HALT_WFI;
    s->wake_reported = false;
    qemu_irq_pulse(request);
    if (wfe && s->skip_wfe && !s->sleep_released) {
        env->regs[15] += 2;
    }

    /* A synchronous veto skips the halt. A later release wakes the CPU. */
    return !qatomic_xchg(&s->sleep_released, false);
}

static void armv7m_report_wake(void *opaque)
{
    ARMv7MState *s = opaque;

    if (s->sleep_held && !s->wake_reported) {
        s->wake_reported = true;
        qemu_irq_pulse(s->wake_qualified);
    }
}

static void armv7m_queue_wake(ARMv7MState *s)
{
    if (!s->wake_reported && !timer_pending(s->wake_timer)) {
        /*
         * A wake input may arrive among a synchronous bridge reply's effects.
         * Send the wake report after that reply is applied, at the same virtual
         * time. An idle CPU remains held until the controller releases it.
         */
        timer_mod_ns(s->wake_timer, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL));
    }
}

static void armv7m_systick_irq(void *opaque, int n, int level)
{
    ARMv7MState *s = opaque;

    qemu_set_irq(qdev_get_gpio_in_named(DEVICE(&s->nvic),
                                        "systick-trigger", M_REG_NS), level);
    if (level && s->tick_wake && s->sleep_wait != NOT_HALTED) {
        armv7m_queue_wake(s);
    }
}

static void armv7m_event_input(void *opaque, int n, int level)
{
    ARMv7MState *s = opaque;

    if (!level) {
        return;
    }

    qatomic_set(&s->cpu->env.event_register, true);
    arm_m_sleep_wake(s->cpu);
    qemu_cpu_kick(CPU(s->cpu));
    if (s->sleep_wait == HALT_WFE) {
        armv7m_queue_wake(s);
    }
}

static void armv7m_wake_irq(void *opaque, int n, int level)
{
    ARMv7MState *s = opaque;
    VecInfo *vec = &s->nvic.vectors[n + NVIC_INTERNAL_VECTORS];
    bool was_pending = vec->pending;

    qemu_set_irq(qdev_get_gpio_in(DEVICE(s), n), level);
    if (level && vec->pending &&
        ((s->sleep_wait == HALT_WFI && vec->enabled) ||
         (s->sleep_wait == HALT_WFE && !was_pending &&
          (s->cpu->env.v7m.scr[M_REG_NS] & R_V7M_SCR_SEVONPEND_MASK)))) {
        armv7m_queue_wake(s);
    }
}

static void armv7m_sleep_hold(void *opaque, int n, int level)
{
    ARMv7MState *s = opaque;

    if (level) {
        qatomic_set(&s->sleep_held, true);
        return;
    }

    if (qemu_reset_requested_get() == SHUTDOWN_CAUSE_SUBSYSTEM_RESET) {
        /* Let reset clear the hold before the CPU can run again. */
        return;
    }

    if (s->sleep_wait != NOT_HALTED) {
        /* A qualified wake can complete after the original signal clears. */
        qatomic_set(&s->sleep_released, true);
        s->sleep_wait = NOT_HALTED;
    }
    qatomic_set(&s->sleep_held, false);
    timer_del(s->wake_timer);
    qemu_cpu_kick(CPU(s->cpu));
}

static void armv7m_sleep_cancel(void *opaque, int n, int level)
{
    ARMv7MState *s = opaque;

    if (level && s->sleep_wait != NOT_HALTED) {
        armv7m_sleep_hold(s, n, 0);
    }
}

static void armv7m_sleep_reset(DeviceState *dev)
{
    ARMv7MState *s = ARMV7M(dev);

    s->fetch_deadline = 0;
    if (s->wake_timer) {
        qatomic_set(&s->sleep_held, false);
        s->sleep_wait = NOT_HALTED;
        s->sleep_halt_reason = NOT_HALTED;
        qatomic_set(&s->sleep_released, false);
        s->wake_reported = false;
        timer_del(s->wake_timer);
    }
}

static void armv7m_register_lock(void *opaque, int n, int level)
{
    bool *locked = opaque;

    *locked = level != 0;
}

static void armv7m_fp_exception_mask(void *opaque, int n, int level)
{
    ARMv7MState *s = opaque;
    uint32_t mask = arm_m_fp_output_flags[n];
    uint32_t blocked = qatomic_read(&s->nvic.fp_exception_blocked);

    qatomic_set(&s->nvic.fp_exception_blocked,
                level ? blocked | mask : blocked & ~mask);
}

static void armv7m_init_v8m_control(ARMv7MState *s)
{
    DeviceState *dev = DEVICE(s);
    static const char * const locks[NVIC_LOCK_COUNT] = {
        [NVIC_LOCK_S_VTOR_AIRCR] = "lock-secure-vtor-aircr",
        [NVIC_LOCK_NS_VTOR] = "lock-nonsecure-vtor",
        [NVIC_LOCK_S_MPU] = "lock-secure-mpu",
        [NVIC_LOCK_NS_MPU] = "lock-nonsecure-mpu",
        [NVIC_LOCK_SAU] = "lock-sau",
    };
    static const char * const exceptions[] = {
        "fp-invalid", "fp-divbyzero", "fp-overflow", "fp-underflow",
        "fp-inexact", "fp-input-denormal",
    };

    for (size_t i = 0; i < ARRAY_SIZE(locks); i++) {
        qdev_init_gpio_in_named_with_opaque(dev, armv7m_register_lock,
                                          &s->nvic.register_locks[i],
                                          locks[i], 1);
    }
    QEMU_BUILD_BUG_ON(ARRAY_SIZE(exceptions) != ARM_M_NUM_FP_EXCEPTIONS);
    qdev_init_gpio_in_named(dev, armv7m_fp_exception_mask,
                           "fp-exception-mask", ARM_M_NUM_FP_EXCEPTIONS);
    for (size_t i = 0; i < ARRAY_SIZE(exceptions); i++) {
        qdev_init_gpio_out_named(dev, &s->cpu->m_fp_exceptions[i],
                                exceptions[i], 1);
    }
}

static void armv7m_realize(DeviceState *dev, Error **errp)
{
    ARMv7MState *s = ARMV7M(dev);
    SysBusDevice *sbd;
    Error *err = NULL;
    int i;

    if (!s->board_memory) {
        error_setg(errp, "memory property was not set");
        return;
    }

    /* cpuclk must be connected; refclk is optional */
    if (!clock_has_source(s->cpuclk)) {
        error_setg(errp, "armv7m: cpuclk must be connected");
        return;
    }

    if (s->cpuid_revision != UINT_MAX && s->cpuid_revision > UINT8_MAX) {
        error_setg(errp, "armv7m: cpuid-revision must be an 8-bit value");
        return;
    }
    if (s->systick_calib != UINT_MAX &&
        (s->systick_calib & ~SYSTICK_CALIB_MASK)) {
        error_setg(errp, "armv7m: systick-calib sets reserved CALIB bits");
        return;
    }

    if (s->coresight.dwt_comparators > DGL_DWT_MAX_COMPARATORS ||
        s->coresight.fpb_code_comparators > DGL_FPB_MAX_CODE ||
        s->coresight.fpb_literal_comparators > DGL_FPB_MAX_LITERAL) {
        error_setg(errp, "armv7m: guest debug comparator count out of range");
        return;
    }

    memory_region_add_subregion_overlap(&s->container, 0, s->board_memory, -1);

    s->cpu = ARM_CPU(object_new_with_props(s->cpu_type, OBJECT(s), "cpu",
                                           &err, NULL));
    if (err != NULL) {
        error_propagate(errp, err);
        return;
    }

    object_property_set_link(OBJECT(s->cpu), "memory", OBJECT(&s->container),
                             &error_abort);
    if (object_property_find(OBJECT(s->cpu), "idau")) {
        object_property_set_link(OBJECT(s->cpu), "idau", s->idau,
                                 &error_abort);
    }
    if (object_property_find(OBJECT(s->cpu), "sau-regions") &&
        !object_property_set_uint(OBJECT(s->cpu), "sau-regions",
                                  s->sau_regions, errp)) {
        return;
    }
    if (object_property_find(OBJECT(s->cpu), "init-svtor")) {
        if (!object_property_set_uint(OBJECT(s->cpu), "init-svtor",
                                      s->init_svtor, errp)) {
            return;
        }
    }
    if (object_property_find(OBJECT(s->cpu), "init-nsvtor")) {
        if (!object_property_set_uint(OBJECT(s->cpu), "init-nsvtor",
                                      s->init_nsvtor, errp)) {
            return;
        }
    }
    if (object_property_find(OBJECT(s->cpu), "vfp")) {
        if (!object_property_set_bool(OBJECT(s->cpu), "vfp", s->vfp, errp)) {
            return;
        }
    }
    if (object_property_find(OBJECT(s->cpu), "dsp")) {
        if (!object_property_set_bool(OBJECT(s->cpu), "dsp", s->dsp, errp)) {
            return;
        }
    }
    object_property_set_bool(OBJECT(s->cpu), "start-powered-off",
                             s->start_powered_off, &error_abort);

    /*
     * Real M-profile hardware can be configured with a different number of
     * MPU regions for Secure vs NonSecure. QEMU's CPU implementation doesn't
     * support that yet, so catch attempts to select that.
     */
    if (arm_feature(&s->cpu->env, ARM_FEATURE_M_SECURITY) &&
        s->mpu_ns_regions != s->mpu_s_regions) {
        error_setg(errp,
                   "mpu-ns-regions and mpu-s-regions properties must have the same value");
        return;
    }
    if (s->mpu_ns_regions != UINT_MAX &&
        object_property_find(OBJECT(s->cpu), "pmsav7-dregion")) {
        if (!object_property_set_uint(OBJECT(s->cpu), "pmsav7-dregion",
                                      s->mpu_ns_regions, errp)) {
            return;
        }
    }

    if (s->cpuid_revision != UINT_MAX) {
        uint64_t midr = s->cpu->midr;

        midr = FIELD_DP64(midr, MIDR_EL1, VARIANT, s->cpuid_revision >> 4);
        s->cpu->midr = FIELD_DP64(midr, MIDR_EL1, REVISION,
                                  s->cpuid_revision & 0xf);
    }

    /*
     * Tell the CPU where the NVIC is; it will fail realize if it doesn't
     * have one. Similarly, tell the NVIC where its CPU is.
     */
    s->cpu->env.nvic = &s->nvic;
    s->nvic.cpu = s->cpu;
    s->cpu->m_erratum_563915 = s->erratum_563915;
    s->cpu->m_erratum_463763 = s->erratum_463763;
    s->cpu->m_erratum_752419 = s->erratum_752419;
    s->cpu->m_erratum_602117 = s->erratum_602117;
    if ((s->erratum_463764 || s->erratum_740455 || s->erratum_563915 ||
         s->erratum_602117 || s->erratum_752419 || s->erratum_463763) &&
        (!arm_feature(&s->cpu->env, ARM_FEATURE_V7) ||
         arm_feature(&s->cpu->env, ARM_FEATURE_V8))) {
        error_setg(errp, "armv7m: Cortex-M3 errata require Armv7-M");
        return;
    }
    s->cpu->m_erratum_740455 = s->erratum_740455;
    s->cpu->m_erratum_463764 = s->erratum_463764;
    s->cpu->m_sleep_opaque = s;
    if (s->enable_sleep_signals) {
        if (!arm_feature(&s->cpu->env, ARM_FEATURE_V7) ||
            arm_feature(&s->cpu->env, ARM_FEATURE_M_SECURITY)) {
            error_setg(errp, "armv7m: sleep signals require an Armv7-M core "
                       "without the Security Extension");
            return;
        }
        s->cpu->m_sleep_prepare = armv7m_sleep_prepare;
        s->cpu->m_sleep_held = &s->sleep_held;
        s->cpu->m_sleep_notify = armv7m_notify_sleep;
        s->cpu->m_sleep_released = &s->sleep_released;
    }
    if (s->sleep_wake_delay_ns || s->sleep_wake_fast_delay_ns) {
        s->sleep_wake_timer = timer_new_full(NULL, QEMU_CLOCK_VIRTUAL, SCALE_NS,
                                            QEMU_TIMER_ATTR_CPU_WAKE,
                                            armv7m_finish_sleep_wake, s);
        s->cpu->m_sleep_prepare = armv7m_sleep_prepare;
        s->cpu->m_sleep_notify = armv7m_notify_sleep;
        s->cpu->m_sleep_wake = armv7m_start_sleep_wake;
        s->cpu->m_sleep_wake_state = &s->sleep_wake_state;
    }

    if (s->coresight.dwt_comparators || s->coresight.fpb_code_comparators ||
        s->coresight.fpb_literal_comparators) {
        if (!arm_feature(&s->cpu->env, ARM_FEATURE_V7) ||
            arm_feature(&s->cpu->env, ARM_FEATURE_V8)) {
            error_setg(errp, "armv7m: guest debug resources require Armv7-M");
            return;
        }
        s->cpu->m_debug = &s->coresight;
    }
    if (s->coresight.dwt_cycle_counter &&
        !arm_feature(&s->cpu->env, ARM_FEATURE_M_MAIN)) {
        error_setg(errp, "armv7m: DWT cycle counter requires the Main Extension");
        return;
    }
    if (s->cpu->m_debug || s->coresight.dwt_cycle_counter) {
        s->cpu->m_coresight = &s->coresight;
        s->coresight.cpu = s->cpu;
        dgl_dwt_init(&s->coresight.dwt, s->cpu, s->coresight.dwt_comparators,
                     s->coresight.dwt_cycle_counter);
    }

    if (!qdev_realize(DEVICE(s->cpu), NULL, errp)) {
        return;
    }

    /* Connecting the initial clock does not deliver a ClockUpdate. */
    armv7m_cpuclk_update(s, ClockUpdate);

    /* Note that we must realize the NVIC after the CPU */
    if (!sysbus_realize(SYS_BUS_DEVICE(&s->nvic), errp)) {
        return;
    }

    /* Alias the NVIC's input and output GPIOs as our own so the board
     * code can wire them up. (We do this in realize because the
     * NVIC doesn't create the input GPIO array until realize.)
     */
    qdev_pass_gpios(DEVICE(&s->nvic), dev, NULL);
    qdev_pass_gpios(DEVICE(&s->nvic), dev, "SYSRESETREQ");
    qdev_pass_gpios(DEVICE(&s->nvic), dev, "lockup");
    qdev_pass_gpios(DEVICE(&s->nvic), dev, "NMI");
    qdev_pass_gpios(DEVICE(&s->nvic), dev, "level-nmi");
    if (arm_feature(&s->cpu->env, ARM_FEATURE_M_SECURITY)) {
        armv7m_init_v8m_control(s);
    }
    qdev_init_gpio_out_named(dev, &s->cpu->m_txev, "txev", 1);
    qdev_init_gpio_out_named(dev, &s->sleeping, "sleeping", 1);
    qdev_init_gpio_in_named(dev, armv7m_sleep_report_input,
                           "sleep-report-enable", 1);
    qdev_init_gpio_in_named(dev, armv7m_sleep_wake_input, "sleep-wake-fast", 1);
    s->sleep_report_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL,
                                         armv7m_publish_sleep, s);
    qdev_init_gpio_in_named_with_opaque(dev, dgl_coresight_power_input,
                                       &s->coresight, "debug-power", 1);


    if (s->enable_sleep_signals) {
        qdev_init_gpio_out_named(dev, &s->deep_wfi, "deep-wfi", 1);
        qdev_init_gpio_out_named(dev, &s->deep_wfe, "deep-wfe", 1);
        qdev_init_gpio_out_named(dev, &s->wake_qualified,
                                 "wake-irq-qualified", 1);
        qdev_init_gpio_in_named(dev, armv7m_sleep_hold, "sleep-hold", 1);
#ifdef CONFIG_TCG
        if (s->memory_timing && icount_clocked) {
            icount_memory_timing = true;
        }
#endif
        qdev_init_gpio_in_named(dev, armv7m_memory_line, "memory-line", 5);
        qdev_init_gpio_in_named(dev, armv7m_short_fetch, "short-fetch", 1);
        qdev_init_gpio_in_named(dev, armv7m_skip_wfe, "skip-wfe", 1);
        qdev_init_gpio_in_named(dev, armv7m_tick_wake, "tick-wake", 1);
        qdev_init_gpio_in_named(dev, armv7m_sleep_cancel, "sleep-cancel", 1);
        qdev_init_gpio_in_named(dev, armv7m_event_input, "event", 1);
        qdev_init_gpio_in_named(dev, armv7m_wake_irq, "wake-irq",
                               s->nvic.num_irq - NVIC_INTERNAL_VECTORS);
        s->wake_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, armv7m_report_wake, s);
    }

    /*
     * We map various devices into the container MR at their architected
     * addresses. In particular, we map everything corresponding to the
     * "System PPB" space. This is the range from 0xe0000000 to 0xe00fffff
     * and includes the NVIC, the System Control Space (system registers),
     * the systick timer, and for CPUs with the Security extension an NS
     * banked version of all of these.
     *
     * The default behaviour for unimplemented registers/ranges
     * (for instance the Data Watchpoint and Trace unit at 0xe0001000)
     * is to RAZ/WI for privileged access and BusFault for non-privileged
     * access.
     *
     * The NVIC and System Control Space (SCS) starts at 0xe000e000
     * and looks like this:
     *  0x004 - ICTR
     *  0x010 - 0xff - systick
     *  0x100..0x7ec - NVIC
     *  0x7f0..0xcff - Reserved
     *  0xd00..0xd3c - SCS registers
     *  0xd40..0xeff - Reserved or Not implemented
     *  0xf00 - STIR
     *
     * Some registers within this space are banked between security states.
     * In v8M there is a second range 0xe002e000..0xe002efff which is the
     * NonSecure alias SCS; secure accesses to this behave like NS accesses
     * to the main SCS range, and non-secure accesses (including when
     * the security extension is not implemented) are RAZ/WI.
     * Note that both the main SCS range and the alias range are defined
     * to be exempt from memory attribution (R_BLJT) and so the memory
     * transaction attribute always matches the current CPU security
     * state (attrs.secure == env->v7m.secure). In the v7m_sysreg_ns_ops
     * wrappers we change attrs.secure to indicate the NS access; so
     * generally code determining which banked register to use should
     * use attrs.secure; code determining actual behaviour of the system
     * should use env->v7m.secure.
     *
     * Within the PPB space, some MRs overlap, and the priority
     * of overlapping regions is:
     *  - default region (for RAZ/WI and BusFault) : -1
     *  - system register regions (provided by the NVIC) : 0
     *  - systick : 1
     * This is because the systick device is a small block of registers
     * in the middle of the other system control registers.
     */

    memory_region_init_io(&s->defaultmem, OBJECT(s), &ppb_default_ops, s,
                          "nvic-default", 0x100000);
    memory_region_add_subregion_overlap(&s->container, 0xe0000000,
                                        &s->defaultmem, -1);

    if (s->coresight.dwt_comparators || s->coresight.dwt_cycle_counter) {
        memory_region_init_io(&s->dwtmem, OBJECT(s), &dgl_coresight_dwt_ops,
                              &s->coresight, "dwt", DGL_DWT_SIZE);
        memory_region_add_subregion_overlap(&s->container, 0xe0001000,
                                            &s->dwtmem, 0);
    }
    if (s->coresight.fpb_code_comparators ||
        s->coresight.fpb_literal_comparators) {
        memory_region_init_io(&s->fpbmem, OBJECT(s), &dgl_coresight_fpb_ops,
                              &s->coresight, "fpb", DGL_FPB_SIZE);
        memory_region_add_subregion_overlap(&s->container, 0xe0002000,
                                            &s->fpbmem, 0);
    }

    /* Wire the NVIC up to the CPU */
    sbd = SYS_BUS_DEVICE(&s->nvic);
    sysbus_connect_irq(sbd, 0,
                       qdev_get_gpio_in(DEVICE(s->cpu), ARM_CPU_IRQ));

    memory_region_add_subregion(&s->container, 0xe000e000,
                                sysbus_mmio_get_region(sbd, 0));
    if (arm_feature(&s->cpu->env, ARM_FEATURE_V8)) {
        /* Create the NS alias region for the NVIC sysregs */
        memory_region_init_io(&s->sysreg_ns_mem, OBJECT(s),
                              &v7m_sysreg_ns_ops,
                              sysbus_mmio_get_region(sbd, 0),
                              "nvic_sysregs_ns", 0x1000);
        /*
         * This MR calls memory_region_dispatch_read/write to access the
         * real region for the NVIC sysregs (which is also owned by this
         * device), so reentrancy through here is expected and safe.
         */
        s->sysreg_ns_mem.disable_reentrancy_guard = true;
        memory_region_add_subregion(&s->container, 0xe002e000,
                                    &s->sysreg_ns_mem);
    }

    /*
     * Create and map the systick devices. Note that we only connect
     * refclk if it has been connected to us; otherwise the systick
     * device gets the wrong answer for clock_has_source(refclk), because
     * it has an immediate source (the ARMv7M's clock object) but not
     * an ultimate source, and then it won't correctly auto-select the
     * CPU clock as its only possible clock source.
     */
    if (clock_has_source(s->refclk)) {
        qdev_connect_clock_in(DEVICE(&s->systick[M_REG_NS]), "refclk",
                              s->refclk);
    }
    qdev_connect_clock_in(DEVICE(&s->systick[M_REG_NS]), "cpuclk", s->cpuclk);
    s->systick[M_REG_NS].calib = s->systick_calib;
    if (!sysbus_realize(SYS_BUS_DEVICE(&s->systick[M_REG_NS]), errp)) {
        return;
    }
    sysbus_connect_irq(SYS_BUS_DEVICE(&s->systick[M_REG_NS]), 0,
                       qemu_allocate_irq(armv7m_systick_irq, s, 0));

    if (arm_feature(&s->cpu->env, ARM_FEATURE_M_SECURITY)) {
        /*
         * We couldn't init the secure systick device in instance_init
         * as we didn't know then if the CPU had the security extensions;
         * so we have to do it here.
         */
        object_initialize_child(OBJECT(dev), "systick-reg-s",
                                &s->systick[M_REG_S], TYPE_SYSTICK);
        if (clock_has_source(s->refclk)) {
            qdev_connect_clock_in(DEVICE(&s->systick[M_REG_S]), "refclk",
                                  s->refclk);
        }
        qdev_connect_clock_in(DEVICE(&s->systick[M_REG_S]), "cpuclk",
                              s->cpuclk);

        s->systick[M_REG_S].calib = s->systick_calib;
        if (!sysbus_realize(SYS_BUS_DEVICE(&s->systick[M_REG_S]), errp)) {
            return;
        }
        sysbus_connect_irq(SYS_BUS_DEVICE(&s->systick[M_REG_S]), 0,
                           qdev_get_gpio_in_named(DEVICE(&s->nvic),
                                                  "systick-trigger", M_REG_S));
    }

    memory_region_init_io(&s->systickmem, OBJECT(s),
                          &v7m_systick_ops, s,
                          "v7m_systick", 0xe0);

    memory_region_add_subregion_overlap(&s->container, 0xe000e010,
                                        &s->systickmem, 1);
    if (arm_feature(&s->cpu->env, ARM_FEATURE_V8)) {
        memory_region_init_io(&s->systick_ns_mem, OBJECT(s),
                              &v7m_sysreg_ns_ops, &s->systickmem,
                              "v7m_systick_ns", 0xe0);
        /*
         * This MR calls memory_region_dispatch_read/write to access the
         * real region for the systick regs (which is also owned by this
         * device), so reentrancy through here is expected and safe.
         */
        s->systick_ns_mem.disable_reentrancy_guard = true;
        memory_region_add_subregion_overlap(&s->container, 0xe002e010,
                                            &s->systick_ns_mem, 1);
    }

    /* If the CPU has RAS support, create the RAS register block */
    if (cpu_isar_feature(aa32_ras, s->cpu)) {
        object_initialize_child(OBJECT(dev), "armv7m-ras",
                                &s->ras, TYPE_ARMV7M_RAS);
        sbd = SYS_BUS_DEVICE(&s->ras);
        if (!sysbus_realize(sbd, errp)) {
            return;
        }
        memory_region_add_subregion_overlap(&s->container, 0xe0005000,
                                            sysbus_mmio_get_region(sbd, 0), 1);
    }

    for (i = 0; i < ARRAY_SIZE(s->bitband); i++) {
        if (s->enable_bitband) {
            Object *obj = OBJECT(&s->bitband[i]);
            sbd = SYS_BUS_DEVICE(&s->bitband[i]);

            if (!object_property_set_int(obj, "base",
                                         bitband_input_addr[i], errp)) {
                return;
            }
            object_property_set_link(obj, "source-memory",
                                     OBJECT(s->board_memory), &error_abort);
            if (!sysbus_realize(SYS_BUS_DEVICE(obj), errp)) {
                return;
            }

            memory_region_add_subregion(&s->container, bitband_output_addr[i],
                                        sysbus_mmio_get_region(sbd, 0));
        } else {
            object_unparent(OBJECT(&s->bitband[i]));
        }
    }
}

static const Property armv7m_properties[] = {
    DEFINE_PROP_STRING("cpu-type", ARMv7MState, cpu_type),
    DEFINE_PROP_LINK("memory", ARMv7MState, board_memory, TYPE_MEMORY_REGION,
                     MemoryRegion *),
    DEFINE_PROP_LINK("idau", ARMv7MState, idau, TYPE_IDAU_INTERFACE, Object *),
    DEFINE_PROP_UINT32("sau-regions", ARMv7MState, sau_regions, 8),
    DEFINE_PROP_UINT32("init-svtor", ARMv7MState, init_svtor, 0),
    DEFINE_PROP_UINT32("init-nsvtor", ARMv7MState, init_nsvtor, 0),
    DEFINE_PROP_BOOL("enable-bitband", ARMv7MState, enable_bitband, false),
    DEFINE_PROP_BOOL("enable-sleep-signals", ARMv7MState, enable_sleep_signals,
                     false),
    DEFINE_PROP_BOOL("erratum-563915", ARMv7MState, erratum_563915, false),
    DEFINE_PROP_BOOL("erratum-463763", ARMv7MState, erratum_463763, false),
    DEFINE_PROP_BOOL("erratum-752419", ARMv7MState, erratum_752419, false),
    DEFINE_PROP_BOOL("memory-timing", ARMv7MState, memory_timing, false),
    DEFINE_PROP_BOOL("erratum-602117", ARMv7MState, erratum_602117, false),
    DEFINE_PROP_BOOL("erratum-740455", ARMv7MState, erratum_740455, false),
    DEFINE_PROP_BOOL("erratum-463764", ARMv7MState, erratum_463764, false),
    DEFINE_PROP_UINT32("sleep-wake-delay-ns", ARMv7MState,
                       sleep_wake_delay_ns, 0),
    DEFINE_PROP_UINT32("sleep-wake-fast-delay-ns", ARMv7MState,
                       sleep_wake_fast_delay_ns, 0),
    DEFINE_PROP_BOOL("stop-on-no-cpu-clock", ARMv7MState, stop_on_no_cpu_clock,
                     false),
    DEFINE_PROP_BOOL("start-powered-off", ARMv7MState, start_powered_off,
                     false),
    DEFINE_PROP_BOOL("vfp", ARMv7MState, vfp, true),
    DEFINE_PROP_BOOL("dsp", ARMv7MState, dsp, true),
    DEFINE_PROP_UINT32("mpu-ns-regions", ARMv7MState, mpu_ns_regions, UINT_MAX),
    DEFINE_PROP_UINT32("mpu-s-regions", ARMv7MState, mpu_s_regions, UINT_MAX),
    DEFINE_PROP_UINT32("cpuid-revision", ARMv7MState, cpuid_revision, UINT_MAX),
    DEFINE_PROP_UINT32("systick-calib", ARMv7MState, systick_calib, UINT_MAX),
    DEFINE_PROP_BOOL("dwt-cycle-counter", ARMv7MState,
                     coresight.dwt_cycle_counter, false),
    DEFINE_PROP_UINT32("dwt-comparators", ARMv7MState,
                       coresight.dwt_comparators, 0),
    DEFINE_PROP_UINT32("fpb-code-comparators", ARMv7MState,
                       coresight.fpb_code_comparators, 0),
    DEFINE_PROP_UINT32("fpb-literal-comparators", ARMv7MState,
                       coresight.fpb_literal_comparators, 0),
};

static bool armv7m_sleep_needed(void *opaque)
{
    return ARMV7M(opaque)->enable_sleep_signals;
}

static int armv7m_sleep_pre_save(void *opaque)
{
    ARMv7MState *s = opaque;

    s->sleep_halt_reason = armv7m_wait_reason(s);
    return 0;
}

static int armv7m_sleep_post_load(void *opaque, int version_id)
{
    ARMv7MState *s = opaque;

    if (!s->enable_sleep_signals ||
        (s->sleep_wait != NOT_HALTED && s->sleep_wait != HALT_WFI &&
         s->sleep_wait != HALT_WFE) ||
        (s->sleep_halt_reason != NOT_HALTED &&
         s->sleep_halt_reason != HALT_WFI &&
         s->sleep_halt_reason != HALT_WFE)) {
        return -EINVAL;
    }
    if (s->sleep_halt_reason != NOT_HALTED) {
        s->cpu->env.halt_reason = s->sleep_halt_reason;
    }
    return 0;
}

static const VMStateDescription vmstate_armv7m_sleep = {
    .name = "armv7m/sleep",
    .version_id = 2,
    .minimum_version_id = 1,
    .needed = armv7m_sleep_needed,
    .pre_save = armv7m_sleep_pre_save,
    .post_load = armv7m_sleep_post_load,
    .fields = (const VMStateField[]) {
        VMSTATE_BOOL(sleep_held, ARMv7MState),
        VMSTATE_BOOL(sleep_released, ARMv7MState),
        VMSTATE_UINT8(sleep_wait, ARMv7MState),
        VMSTATE_UINT8(sleep_halt_reason, ARMv7MState),
        VMSTATE_BOOL(wake_reported, ARMv7MState),
        VMSTATE_TIMER_PTR(wake_timer, ARMv7MState),
        VMSTATE_BOOL_V(skip_wfe, ARMv7MState, 2),
        VMSTATE_BOOL_V(tick_wake, ARMv7MState, 2),
        VMSTATE_BOOL_V(short_fetch, ARMv7MState, 2),
        VMSTATE_INT64_V(fetch_deadline, ARMv7MState, 2),
        VMSTATE_END_OF_LIST()
    }
};

static bool armv7m_sleep_report_needed(void *opaque)
{
    ARMv7MState *s = opaque;

    return s->sleep_report_enabled || s->sleeping;
}

static int armv7m_sleep_report_pre_save(void *opaque)
{
    ARMv7MState *s = opaque;

    s->sleep_report_halt_reason = armv7m_wait_reason(s);
    return 0;
}

static int armv7m_sleep_report_post_load(void *opaque, int version_id)
{
    ARMv7MState *s = opaque;
    ARMHaltReason reason = s->sleep_report_halt_reason;

    if (reason != NOT_HALTED && reason != HALT_WFI && reason != HALT_WFE) {
        return -EINVAL;
    }
    if (reason != NOT_HALTED) {
        qatomic_set(&s->cpu->env.halt_reason, reason);
    }
    /* The board restores the receiving device and the last output level. */
    qatomic_set(&s->cpu->m_sleep_notify,
                (s->sleep_report_enabled || s->sleep_wake_timer ||
                 s->enable_sleep_signals) ?
                armv7m_notify_sleep : NULL);
    return 0;
}

static const VMStateDescription vmstate_armv7m_sleep_report = {
    .name = "armv7m/sleep-report",
    .version_id = 1,
    .minimum_version_id = 1,
    .needed = armv7m_sleep_report_needed,
    .pre_save = armv7m_sleep_report_pre_save,
    .post_load = armv7m_sleep_report_post_load,
    .fields = (const VMStateField[]) {
        VMSTATE_BOOL(sleep_report_enabled, ARMv7MState),
        VMSTATE_BOOL(sleep_report_level, ARMv7MState),
        VMSTATE_UINT8(sleep_report_halt_reason, ARMv7MState),
        VMSTATE_TIMER_PTR(sleep_report_timer, ARMv7MState),
        VMSTATE_END_OF_LIST()
    }
};

static bool armv7m_sleep_wake_needed(void *opaque)
{
    return ARMV7M(opaque)->sleep_wake_timer != NULL;
}

static int armv7m_sleep_wake_pre_save(void *opaque)
{
    ARMv7MState *s = opaque;

    s->sleep_wake_halt_reason = armv7m_wait_reason(s);
    return 0;
}

static int armv7m_sleep_wake_pre_load(void *opaque)
{
    return armv7m_sleep_wake_needed(opaque) ? 0 : -EINVAL;
}

static int armv7m_sleep_wake_post_load(void *opaque, int version_id)
{
    ARMv7MState *s = opaque;
    ARMHaltReason reason = s->sleep_wake_halt_reason;

    if (!s->sleep_wake_timer ||
        (reason != NOT_HALTED && reason != HALT_WFI && reason != HALT_WFE) ||
        s->sleep_wake_state > M_SLEEP_WAKE_READY ||
        (reason == NOT_HALTED && s->sleep_wake_state != M_SLEEP_WAKE_IDLE) ||
        (timer_pending(s->sleep_wake_timer) !=
         (s->sleep_wake_state == M_SLEEP_WAKE_PENDING))) {
        return -EINVAL;
    }
    if (reason != NOT_HALTED) {
        qatomic_set(&s->cpu->env.halt_reason, reason);
    }
    return 0;
}

static const VMStateDescription vmstate_armv7m_sleep_wake = {
    .name = "armv7m/sleep-wake",
    .version_id = 1,
    .minimum_version_id = 1,
    .needed = armv7m_sleep_wake_needed,
    .pre_save = armv7m_sleep_wake_pre_save,
    .pre_load = armv7m_sleep_wake_pre_load,
    .post_load = armv7m_sleep_wake_post_load,
    .fields = (const VMStateField[]) {
        VMSTATE_BOOL(sleep_wake_fast, ARMv7MState),
        VMSTATE_UINT8(sleep_wake_state, ARMv7MState),
        VMSTATE_UINT8(sleep_wake_halt_reason, ARMv7MState),
        VMSTATE_TIMER_PTR(sleep_wake_timer, ARMv7MState),
        VMSTATE_END_OF_LIST()
    }
};

static bool armv7m_lockup_supported(CPUARMState *env)
{
    return arm_feature(env, ARM_FEATURE_V7) && !arm_feature(env, ARM_FEATURE_V8);
}

static bool armv7m_lockup_needed(void *opaque)
{
    ARMv7MState *s = opaque;
    CPUARMState *env = &s->cpu->env;

    return armv7m_lockup_supported(env) && arm_v7m_is_locked_up(env);
}

static int armv7m_lockup_pre_save(void *opaque)
{
    ARMv7MState *s = opaque;

    s->lockup_halt_reason = s->cpu->env.halt_reason;
    return 0;
}

static int armv7m_lockup_post_load(void *opaque, int version_id)
{
    ARMv7MState *s = opaque;
    CPUARMState *env = &s->cpu->env;

    if (!armv7m_lockup_supported(env) ||
        (s->lockup_halt_reason != HALT_LOCKUP &&
         s->lockup_halt_reason != HALT_LOCKUP_NMI)) {
        return -EINVAL;
    }
    env->halt_reason = s->lockup_halt_reason;
    return 0;
}

static const VMStateDescription vmstate_armv7m_lockup = {
    .name = "armv7m/lockup",
    .version_id = 1,
    .minimum_version_id = 1,
    .needed = armv7m_lockup_needed,
    .pre_save = armv7m_lockup_pre_save,
    .post_load = armv7m_lockup_post_load,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT8(lockup_halt_reason, ARMv7MState),
        VMSTATE_END_OF_LIST()
    }
};

static bool armv7m_coresight_needed(void *opaque)
{
    ARMv7MState *s = opaque;

    return s->cpu->m_coresight != NULL;
}

static const VMStateDescription vmstate_armv7m_coresight = {
    .name = "armv7m/coresight",
    .version_id = 1,
    .minimum_version_id = 1,
    .needed = armv7m_coresight_needed,
    .fields = (const VMStateField[]) {
        VMSTATE_STRUCT(coresight, ARMv7MState, 1, vmstate_dgl_coresight,
                       DglCoreSightState),
        VMSTATE_END_OF_LIST()
    },
};

static int armv7m_post_load(void *opaque, int version_id)
{
    /* Clock VMState restores the period without notifying callbacks. */
    armv7m_cpuclk_update(opaque, ClockUpdate);
    return 0;
}

static const VMStateDescription vmstate_armv7m = {
    .name = "armv7m",
    .version_id = 1,
    .minimum_version_id = 1,
    .post_load = armv7m_post_load,
    .fields = (const VMStateField[]) {
        VMSTATE_CLOCK(refclk, ARMv7MState),
        VMSTATE_CLOCK(cpuclk, ARMv7MState),
        VMSTATE_END_OF_LIST()
    },
    .subsections = (const VMStateDescription * const []) {
        &vmstate_armv7m_sleep,
        &vmstate_armv7m_sleep_report,
        &vmstate_armv7m_sleep_wake,
        &vmstate_armv7m_lockup,
        &vmstate_armv7m_coresight,
        NULL
    }
};

static void armv7m_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);

    dc->realize = armv7m_realize;
    device_class_set_legacy_reset(dc, armv7m_sleep_reset);
    dc->vmsd = &vmstate_armv7m;
    device_class_set_props(dc, armv7m_properties);
}

static const TypeInfo armv7m_info = {
    .name = TYPE_ARMV7M,
    .parent = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(ARMv7MState),
    .instance_init = armv7m_instance_init,
    .class_init = armv7m_class_init,
};

static void armv7m_reset(void *opaque)
{
    ARMCPU *cpu = opaque;

    cpu_reset(CPU(cpu));
}

void armv7m_load_kernel(ARMCPU *cpu, const char *kernel_filename,
                        hwaddr mem_base, int mem_size)
{
    ssize_t image_size;
    uint64_t entry;
    AddressSpace *as;
    int asidx;
    CPUState *cs = CPU(cpu);

    if (arm_feature(&cpu->env, ARM_FEATURE_EL3)) {
        asidx = ARMASIdx_S;
    } else {
        asidx = ARMASIdx_NS;
    }
    as = cpu_get_address_space(cs, asidx);

    if (kernel_filename) {
        image_size = load_elf_as(kernel_filename, NULL, NULL, NULL,
                                 &entry, NULL, NULL,
                                 NULL, ELFDATA2LSB, EM_ARM, 1, 0, as);
        if (image_size < 0) {
            image_size = load_image_targphys_as(kernel_filename, mem_base,
                                                mem_size, as, NULL);
        }
        if (image_size < 0) {
            error_report("Could not load kernel '%s'", kernel_filename);
            exit(1);
        }
    }

    /* CPU objects (unlike devices) are not automatically reset on system
     * reset, so we must always register a handler to do so. Unlike
     * A-profile CPUs, we don't need to do anything special in the
     * handler to arrange that it starts correctly.
     * This is arguably the wrong place to do this, but it matches the
     * way A-profile does it. Note that this means that every M profile
     * board must call this function!
     */
    qemu_register_reset(armv7m_reset, cpu);
}

static const Property bitband_properties[] = {
    DEFINE_PROP_UINT32("base", BitBandState, base, 0),
    DEFINE_PROP_LINK("source-memory", BitBandState, source_memory,
                     TYPE_MEMORY_REGION, MemoryRegion *),
};

static void bitband_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);

    dc->realize = bitband_realize;
    device_class_set_props(dc, bitband_properties);
}

static const TypeInfo bitband_info = {
    .name          = TYPE_BITBAND,
    .parent        = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(BitBandState),
    .instance_init = bitband_init,
    .class_init    = bitband_class_init,
};

static void armv7m_register_types(void)
{
    type_register_static(&bitband_info);
    type_register_static(&armv7m_info);
}

type_init(armv7m_register_types)
