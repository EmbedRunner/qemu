/*
 * EmbedRunner guest Armv7-M DebugMonitor and Flash Patch and Breakpoint.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef HW_ARM_DGL_CORESIGHT_H
#define HW_ARM_DGL_CORESIGHT_H

#include "hw/arm/dgl_dwt.h"
#include "hw/core/cpu.h"
#include "system/memory.h"
#include "target/arm/cpu-qom.h"

#define DGL_FPB_MAX_CODE 6
#define DGL_FPB_MAX_LITERAL 2
#define DGL_FPB_SIZE 0x1000

#define DGL_DEMCR_MON_EN (1u << 16)
#define DGL_DEMCR_MON_PEND (1u << 17)
#define DGL_DEMCR_TRCENA (1u << 24)

typedef struct DglCoreSightState {
    ARMCPU *cpu;
    DglDwtState dwt;
    bool dwt_cycle_counter;
    uint32_t dwt_comparators;
    uint32_t fpb_code_comparators;
    uint32_t fpb_literal_comparators;

    uint32_t demcr;
    uint32_t fpb_comp[DGL_FPB_MAX_CODE + DGL_FPB_MAX_LITERAL];
    bool fpb_enabled;
    bool debug_power;

    CPUBreakpoint *breakpoints[DGL_FPB_MAX_CODE][2];
    CPUWatchpoint *watchpoints[DGL_DWT_MAX_COMPARATORS];
} DglCoreSightState;

extern const MemoryRegionOps dgl_coresight_dwt_ops;
extern const MemoryRegionOps dgl_coresight_fpb_ops;
extern const VMStateDescription vmstate_dgl_coresight;

void dgl_coresight_reset(DglCoreSightState *s, uint32_t previous_dfsr);
void dgl_coresight_power_input(void *opaque, int n, int level);
void dgl_coresight_set_demcr(DglCoreSightState *s, uint32_t value);
bool dgl_coresight_watchpoint_matches(DglCoreSightState *s, CPUWatchpoint *wp);

#endif
