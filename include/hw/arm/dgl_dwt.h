/*
 * EmbedRunner guest Cortex-M Data Watchpoint and Trace unit.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef HW_ARM_DGL_DWT_H
#define HW_ARM_DGL_DWT_H

#include "exec/hwaddr.h"
#include "qemu/typedefs.h"
#include "target/arm/cpu-qom.h"

#define DGL_DWT_SIZE 0x1000
#define DGL_DWT_MAX_COMPARATORS 4

typedef struct DglDwtState {
    ARMCPU *cpu;
    uint8_t num_comparators;
    bool has_cycle_counter;
    bool trace_enabled;
    bool cyccnt_enabled;
    bool cyccnt_disable_secure;
    uint32_t cyccnt;
    uint32_t cycle_fraction;
    int64_t updated_ns;
    uint64_t hclk_hz;

    uint32_t comp[DGL_DWT_MAX_COMPARATORS];
    uint8_t mask[DGL_DWT_MAX_COMPARATORS];
    uint8_t function[DGL_DWT_MAX_COMPARATORS];
    uint8_t matched;
} DglDwtState;

extern const VMStateDescription vmstate_dgl_dwt;

void dgl_dwt_init(DglDwtState *s, ARMCPU *cpu, unsigned num_comparators,
                  bool has_cycle_counter);
void dgl_dwt_reset(DglDwtState *s);
void dgl_dwt_set_hclk(DglDwtState *s, uint64_t hz);
void dgl_dwt_set_trace_enabled(DglDwtState *s, bool enabled);
void dgl_dwt_sync_security_transition(DglDwtState *s);
uint32_t dgl_dwt_read(DglDwtState *s, hwaddr offset);

/* Return true if a comparator configuration changed. */
bool dgl_dwt_write(DglDwtState *s, hwaddr offset, uint32_t value,
                   bool secure_access);

/* Return BP_MEM_READ and/or BP_MEM_WRITE for an armed data comparator. */
int dgl_dwt_watchpoint(const DglDwtState *s, unsigned index,
                       uint32_t *addr, uint64_t *len);
void dgl_dwt_mark_matched(DglDwtState *s, unsigned index);

#endif
