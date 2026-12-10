/*
 * EmbedRunner GDB stops (DGL-21): a gdbstub breakpoint, watchpoint or single
 * step stops the node at the exact instruction and virtual time on every run.
 *
 * QEMU's own path for a debug exception lets the icount warp race the stop:
 * the vCPU raises EXCP_DEBUG, asks the main loop for a debug stop and marks
 * itself stopped, so it counts as idle; the main loop's next iteration warps
 * QEMU_CLOCK_VIRTUAL (-icount sleep=off) to the next timer deadline and runs
 * that timer before it stops the VM. The node would then report a later time
 * than the breakpoint's, and a model timer could fire "at" the breakpoint.
 *
 * As for a Pause in a sync reply (dgl-node.c, dgl_hold_until_stopped), the
 * vCPU therefore stays busy until the VM is stopped: the CPU class's TCG
 * debug_excp_handler (called by the vCPU thread for every EXCP_DEBUG, before
 * QEMU marks the CPU stopped) is wrapped. When the target's handler returns
 * (it raises a guest exception and does not return for architectural debug
 * events), the stop is a gdbstub one: the wrapper requests the stop
 * (RUN_STATE_DEBUG, as cpu_handle_guest_debug would) and waits until the
 * main loop has left RUN_STATE_RUNNING, which disables the warp. QEMU's own
 * debug request that follows finds the VM stopped already. The gdbstub then
 * sends its stop reply (T05) and dgl-node reports Paused with the time of the
 * breakpoint and the generation of the last Pause / Resume the node applied
 * (protocol v9, dgl_vm_state_change): an engine-originated stop answers the
 * core's latest request. Nothing in QEMU's core is patched: only the CPU class's
 * TCGCPUOps pointer is replaced by a copy with the wrapper.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qemu/error-report.h"
#include "hw/core/cpu.h"
#include "system/runstate.h"
#include "system/tcg.h"
#include "dgl-node.h"

#ifdef CONFIG_TCG
#include "accel/tcg/cpu-ops.h"

/* Longest time a vCPU waits for the main loop to stop the VM (safety bound). */
#define DGL_DEBUG_HOLD_MAX_US (5 * G_USEC_PER_SEC)

/* The CPU class's ops with debug_excp_handler wrapped (one CPU type per node). */
static TCGCPUOps dgl_debug_ops;
static const TCGCPUOps *dgl_debug_orig;

/* vCPU thread, no BQL (tcg_cpu_exec runs without it). */
static void dgl_debug_excp(CPUState *cpu)
{
    int64_t deadline;

    if (dgl_debug_orig->debug_excp_handler) {
        /* Does not return for a guest-visible (architectural) debug event. */
        dgl_debug_orig->debug_excp_handler(cpu);
    }
    if (!runstate_is_running()) {
        return;
    }
    qemu_system_vmstop_request_prepare();
    qemu_system_vmstop_request(RUN_STATE_DEBUG);
    deadline = g_get_monotonic_time() + DGL_DEBUG_HOLD_MAX_US;
    while (runstate_is_running() && g_get_monotonic_time() < deadline) {
        g_usleep(50);
    }
}

void dgl_debug_install(void)
{
    CPUState *cpu;

    if (!tcg_enabled()) {
        return;
    }
    CPU_FOREACH(cpu) {
        CPUClass *cc = CPU_CLASS(object_get_class(OBJECT(cpu)));

        if (cc->tcg_ops == &dgl_debug_ops) {
            continue;
        }
        if (dgl_debug_orig) {
            warn_report_once("dgl-node: several CPU types; gdb stops of %s are not "
                             "held", object_class_get_name(OBJECT_CLASS(cc)));
            continue;
        }
        dgl_debug_orig = cc->tcg_ops;
        dgl_debug_ops = *cc->tcg_ops;
        dgl_debug_ops.debug_excp_handler = dgl_debug_excp;
        cc->tcg_ops = &dgl_debug_ops;
    }
}

#else

void dgl_debug_install(void)
{
}

#endif
