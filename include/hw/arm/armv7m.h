/*
 * ARMv7M CPU object
 *
 * Copyright (c) 2017 Linaro Ltd
 * Written by Peter Maydell <peter.maydell@linaro.org>
 *
 * This code is licensed under the GPL version 2 or later.
 */

#ifndef HW_ARM_ARMV7M_H
#define HW_ARM_ARMV7M_H

#include "hw/arm/dgl_coresight.h"
#include "hw/core/sysbus.h"
#include "hw/intc/armv7m_nvic.h"
#include "hw/misc/armv7m_ras.h"
#include "target/arm/tcg/idau.h"
#include "qom/object.h"
#include "hw/core/clock.h"

#define TYPE_BITBAND "ARM-bitband-memory"
OBJECT_DECLARE_SIMPLE_TYPE(BitBandState, BITBAND)

struct BitBandState {
    /*< private >*/
    SysBusDevice parent_obj;
    /*< public >*/

    AddressSpace source_as;
    MemoryRegion iomem;
    uint32_t base;
    MemoryRegion *source_memory;
};

#define TYPE_ARMV7M "armv7m"
OBJECT_DECLARE_SIMPLE_TYPE(ARMv7MState, ARMV7M)

#define ARMV7M_NUM_BITBANDS 2

/* ARMv7M container object.
 * + Unnamed GPIO input lines: external IRQ lines for the NVIC
 * + Named GPIO output SYSRESETREQ: signalled for guest AIRCR.SYSRESETREQ.
 *   If this GPIO is not wired up then the NVIC will default to performing
 *   a qemu_system_reset_request(SHUTDOWN_CAUSE_GUEST_RESET).
 * + Named GPIO output lockup: pulse after entering architectural Lockup.
 * + Named GPIO input NMI: assert a pending NMI.
 * + Named GPIO input level-nmi: pend an NMI and keep re-pending it on
 *   exception return while the input is high.
 * + Named GPIO input debug-power: retain powered debug resources across local
 *   reset when high, or clear them on a falling edge. Defaults low.
 * + Named GPIO input sleep-report-enable: enable the sleeping output.
 *   Defaults low and retains its input level across CPU resets.
 * + Named GPIO input sleep-wake-fast: select the alternate wake delay.
 *   Defaults low and retains its input level across CPU resets.
 * + Named GPIO output sleeping: high while reporting is enabled and a guest
 *   WFI, WFE or SLEEPONEXIT wait is active.
 * + Property "cpu-type": CPU type to instantiate
 * + Property "num-irq": number of external IRQ lines
 * + Property "num-prio-bits": number of priority bits in the NVIC
 * + Property "memory": MemoryRegion defining the physical address space
 *   that CPU accesses see. (The NVIC, bitbanding and other CPU-internal
 *   devices will be automatically layered on top of this view.)
 * + Property "idau": IDAU interface (forwarded to CPU object)
 * + Property "sau-regions": number of fitted SAU regions (default 8)
 * + Property "init-svtor": secure VTOR reset value (forwarded to CPU object)
 * + Property "init-nsvtor": non-secure VTOR reset value (forwarded to CPU object)
 * + Property "vfp": enable VFP (forwarded to CPU object)
 * + Property "dsp": enable DSP (forwarded to CPU object)
 * + Property "enable-bitband": expose bitbanded IO
 * + Property "mpu-ns-regions": number of Non-Secure MPU regions (forwarded
 *   to CPU object pmsav7-dregion property; default is whatever the default
 *   for the CPU is)
 * + Property "mpu-s-regions": number of Secure MPU regions (default is
 *   whatever the default for the CPU is; must currently be set to the same
 *   value as mpu-ns-regions if the CPU implements the Security Extension)
 * + Property "cpuid-revision": CPUID variant and revision nibbles (default
 *   is the CPU model value)
 * + Property "systick-calib": fixed SysTick CALIB value for each bank
 *   (default is calculated from refclk)
 * + Property "erratum-563915": omit the Cortex-M3 exception entry and return
 *   contributions to the event register. Defaults false.
 * + Property "erratum-740455": pend an instruction BusFault with SVC if
 *   its return address is unmapped. Defaults false.
 * + Property "erratum-463764": allow a nested return-only Cortex-M3 handler
 *   to stall the interrupted handler when SLEEPONEXIT is set. Defaults false.
 * + Property "enable-sleep-signals": enable GPIO sleep-controller handoff.
 *   Outputs "deep-wfi" and "deep-wfe" request deep sleep by pulsing high.
 *   The CPU remains held until input "sleep-hold" goes low or a pulse on
 *   "sleep-cancel" vetoes the request.
 *   Input "event" delivers an event without interrupting the CPU.
 *   The "wake-irq" inputs act as NVIC inputs that can additionally qualify
 *   wakeup and pulse the "wake-irq-qualified" output, as can "event".
 * + Property "dwt-cycle-counter" enables the guest DWT cycle counter
 * + Properties "dwt-comparators", "fpb-code-comparators" and
 *   "fpb-literal-comparators": optional guest debug resources (default 0).
 * + Properties "sleep-wake-delay-ns" and "sleep-wake-fast-delay-ns": delay
 *   leaving an architectural wait after a wake interrupt or event, expressed
 *   in virtual nanoseconds. Both default to zero.
 * + Property "stop-on-no-cpu-clock": freeze execution while cpuclk is zero
 *   (default false). Nonzero clock rates do not set the instruction rate.
 * + Clock input "refclk" is the external reference clock for the systick timers
 * + Clock input "cpuclk" is the main CPU clock
 */
struct ARMv7MState {
    /*< private >*/
    SysBusDevice parent_obj;
    /*< public >*/
    NVICState nvic;
    BitBandState bitband[ARMV7M_NUM_BITBANDS];
    ARMCPU *cpu;
    ARMv7MRAS ras;
    SysTickState systick[M_REG_NUM_BANKS];

    /* MemoryRegion we pass to the CPU, with our devices layered on
     * top of the ones the board provides in board_memory.
     */
    MemoryRegion container;
    /*
     * MemoryRegion which passes the transaction to either the S or the
     * NS systick device depending on the transaction attributes
     */
    MemoryRegion systickmem;
    /*
     * MemoryRegion which enforces the S/NS handling of the systick
     * device NS alias region and passes the transaction to the
     * NS systick device if appropriate.
     */
    MemoryRegion systick_ns_mem;
    /* Ditto, for the sysregs region provided by the NVIC */
    MemoryRegion sysreg_ns_mem;
    /* MR providing default PPB behaviour */
    MemoryRegion defaultmem;

    Clock *refclk;
    Clock *cpuclk;

    DglCoreSightState coresight;
    MemoryRegion dwtmem;
    MemoryRegion fpbmem;

    /* Demand-driven indication of architectural sleep. */
    qemu_irq sleeping;
    QEMUTimer *sleep_report_timer;
    uint8_t sleep_report_halt_reason;
    bool sleep_report_enabled;
    bool sleep_report_level;

    /* Local wake delay for waits handled without a deep-sleep controller. */
    QEMUTimer *sleep_wake_timer;
    uint8_t sleep_wake_state;
    uint8_t sleep_wake_halt_reason;
    bool sleep_wake_fast;

    /* Optional sleep-controller handoff. */
    qemu_irq deep_wfi;
    qemu_irq deep_wfe;
    qemu_irq wake_qualified;
    QEMUTimer *wake_timer;
    uint8_t sleep_wait;
    uint8_t sleep_halt_reason;
    uint8_t lockup_halt_reason;
    bool sleep_held;
    bool short_fetch;
    bool skip_wfe;
    bool tick_wake;
    int64_t fetch_deadline;
    bool sleep_released;
    bool wake_reported;

    /* Properties */
    char *cpu_type;
    /* MemoryRegion the board provides to us (with its devices, RAM, etc) */
    MemoryRegion *board_memory;
    Object *idau;
    uint32_t sau_regions;
    uint32_t init_svtor;
    uint32_t init_nsvtor;
    uint32_t mpu_ns_regions;
    uint32_t mpu_s_regions;
    uint32_t cpuid_revision;
    uint32_t systick_calib;
    uint32_t sleep_wake_delay_ns;
    uint32_t sleep_wake_fast_delay_ns;
    bool enable_bitband;
    bool enable_sleep_signals;
    bool erratum_563915;
    bool erratum_463763;
    bool erratum_752419;
    bool memory_timing;
    bool erratum_602117;
    bool erratum_740455;
    bool erratum_463764;
    bool stop_on_no_cpu_clock;
    bool start_powered_off;
    bool vfp;
    bool dsp;
};

#endif
