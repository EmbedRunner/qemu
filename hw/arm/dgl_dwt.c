/*
 * EmbedRunner guest Cortex-M Data Watchpoint and Trace unit.
 *
 * Implements data-address watchpoints and a cycle counter based on elapsed
 * virtual time at HCLK. See ARM DDI 0403E.b C1.8 and ARM DDI 0337G 11.5.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "exec/breakpoint.h"
#include "hw/arm/dgl_dwt.h"
#include "migration/vmstate.h"
#include "qemu/host-utils.h"
#include "qemu/timer.h"
#include "target/arm/cpu.h"

#define DWT_CTRL                    0x00
#define DWT_CTRL_NUMCOMP_SHIFT      28
#define DWT_CTRL_NOTRCPKT           (1u << 27)
#define DWT_CTRL_NOEXTTRIG          (1u << 26)
#define DWT_CTRL_NOCYCCNT           (1u << 25)
#define DWT_CTRL_NOPRFCNT           (1u << 24)
#define DWT_CTRL_CYCDISS            (1u << 23)
#define DWT_CTRL_CYCCNTENA          (1u << 0)
#define DWT_CYCCNT                  0x04
#define DWT_COMP_BASE               0x20
#define DWT_COMP_STRIDE             0x10
#define DWT_COMP                    0x00
#define DWT_MASK                    0x04
#define DWT_FUNCTION                0x08
#define DWT_MASK_BITS               0xf
#define DWT_FUNCTION_BITS           0xf
#define DWT_FUNCTION_MATCHED        (1u << 24)
#define DWT_FUNCTION_READ           5
#define DWT_FUNCTION_WRITE          6
#define DWT_FUNCTION_ACCESS         7

static void dgl_dwt_update_cycles(DglDwtState *s)
{
    int64_t now_ns = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    int64_t updated_ns = s->updated_ns;
    uint64_t lo, hi;

    s->updated_ns = now_ns;
    if (now_ns <= updated_ns || !s->trace_enabled ||
        !s->cyccnt_enabled || !s->hclk_hz ||
        (s->cyccnt_disable_secure && s->cpu->env.v7m.secure)) {
        return;
    }

    /* Carry sub-cycle progress across samples and HCLK changes. */
    mulu64(&lo, &hi, (uint64_t)now_ns - updated_ns, s->hclk_hz);
    lo += s->cycle_fraction;
    hi += lo < s->cycle_fraction;
    s->cycle_fraction = divu128(&lo, &hi, NANOSECONDS_PER_SECOND);
    s->cyccnt += (uint32_t)lo;
}

void dgl_dwt_init(DglDwtState *s, ARMCPU *cpu, unsigned num_comparators,
                  bool has_cycle_counter)
{
    assert(num_comparators <= DGL_DWT_MAX_COMPARATORS);
    *s = (DglDwtState) {
        .cpu = cpu,
        .num_comparators = num_comparators,
        .has_cycle_counter = has_cycle_counter,
    };
}

void dgl_dwt_reset(DglDwtState *s)
{
    *s = (DglDwtState) {
        .cpu = s->cpu,
        .num_comparators = s->num_comparators,
        .has_cycle_counter = s->has_cycle_counter,
        .hclk_hz = s->hclk_hz,
    };
}

void dgl_dwt_set_hclk(DglDwtState *s, uint64_t hz)
{
    if (s->has_cycle_counter && hz != s->hclk_hz) {
        dgl_dwt_update_cycles(s);
        s->hclk_hz = hz;
    }
}

void dgl_dwt_set_trace_enabled(DglDwtState *s, bool enabled)
{
    if (s->has_cycle_counter && enabled != s->trace_enabled) {
        dgl_dwt_update_cycles(s);
    }
    s->trace_enabled = enabled;
}

/* Charge the outgoing security state before the CPU switches banks. */
void dgl_dwt_sync_security_transition(DglDwtState *s)
{
    if (s->cyccnt_disable_secure && s->trace_enabled &&
        s->cyccnt_enabled && s->hclk_hz) {
        dgl_dwt_update_cycles(s);
    }
}

static int dgl_dwt_access_flags(uint8_t function)
{
    switch (function) {
    case DWT_FUNCTION_READ:
        return BP_MEM_READ;
    case DWT_FUNCTION_WRITE:
        return BP_MEM_WRITE;
    case DWT_FUNCTION_ACCESS:
        return BP_MEM_ACCESS;
    default:
        return 0;
    }
}

uint32_t dgl_dwt_read(DglDwtState *s, hwaddr offset)
{
    unsigned index;
    uint32_t value;

    /* Choose zero for reads of a disabled DWT. */
    if (!s->trace_enabled) {
        return 0;
    }

    switch (offset) {
    case DWT_CTRL:
        return ((uint32_t)s->num_comparators << DWT_CTRL_NUMCOMP_SHIFT) |
               DWT_CTRL_NOTRCPKT | DWT_CTRL_NOPRFCNT |
               (arm_feature(&s->cpu->env, ARM_FEATURE_V8) ?
                0 : DWT_CTRL_NOEXTTRIG) |
               (s->has_cycle_counter ? 0 : DWT_CTRL_NOCYCCNT) |
               (s->cyccnt_disable_secure ? DWT_CTRL_CYCDISS : 0) |
               (s->cyccnt_enabled ? DWT_CTRL_CYCCNTENA : 0);
    case DWT_CYCCNT:
        if (!s->has_cycle_counter) {
            return 0;
        }
        dgl_dwt_update_cycles(s);
        return s->cyccnt;
    }

    if (offset < DWT_COMP_BASE ||
        offset >= DWT_COMP_BASE + s->num_comparators * DWT_COMP_STRIDE) {
        return 0;
    }
    index = (offset - DWT_COMP_BASE) / DWT_COMP_STRIDE;
    switch (offset % DWT_COMP_STRIDE) {
    case DWT_COMP:
        return s->comp[index];
    case DWT_MASK:
        return s->mask[index];
    case DWT_FUNCTION:
        value = s->function[index];
        if (s->matched & (1u << index)) {
            value |= DWT_FUNCTION_MATCHED;
            s->matched &= ~(1u << index);
        }
        return value;
    default:
        return 0;
    }
}

bool dgl_dwt_write(DglDwtState *s, hwaddr offset, uint32_t value,
                   bool secure_access)
{
    unsigned index;

    if (!s->trace_enabled) {
        return false;
    }

    switch (offset) {
    case DWT_CTRL:
        if (s->has_cycle_counter) {
            dgl_dwt_update_cycles(s);
            s->cyccnt_enabled = value & DWT_CTRL_CYCCNTENA;
            if (secure_access &&
                arm_feature(&s->cpu->env, ARM_FEATURE_M_SECURITY)) {
                s->cyccnt_disable_secure = value & DWT_CTRL_CYCDISS;
            }
        }
        return false;
    case DWT_CYCCNT:
        if (s->has_cycle_counter) {
            dgl_dwt_update_cycles(s);
            s->cyccnt = value;
        }
        return false;
    }

    if (offset < DWT_COMP_BASE ||
        offset >= DWT_COMP_BASE + s->num_comparators * DWT_COMP_STRIDE) {
        return false;
    }
    index = (offset - DWT_COMP_BASE) / DWT_COMP_STRIDE;
    switch (offset % DWT_COMP_STRIDE) {
    case DWT_COMP:
        if (s->comp[index] != value) {
            s->comp[index] = value;
            return true;
        }
        break;
    case DWT_MASK:
        value &= DWT_MASK_BITS;
        if (s->mask[index] != value) {
            s->mask[index] = value;
            return true;
        }
        break;
    case DWT_FUNCTION:
        value &= DWT_FUNCTION_BITS;
        if (!dgl_dwt_access_flags(value)) {
            value = 0;
        }
        if (s->function[index] != value) {
            s->function[index] = value;
            return true;
        }
        break;
    }
    return false;
}

int dgl_dwt_watchpoint(const DglDwtState *s, unsigned index,
                       uint32_t *addr, uint64_t *len)
{
    uint64_t size;
    int flags;

    if (index >= s->num_comparators || !s->trace_enabled) {
        return 0;
    }

    flags = dgl_dwt_access_flags(s->function[index]);
    size = 1u << (s->mask[index] & DWT_MASK_BITS);
    /* The architecture requires COMP to be aligned to its watched range. */
    if (!flags || (s->comp[index] & (size - 1))) {
        return 0;
    }

    *addr = s->comp[index];
    *len = size;
    return flags;
}

void dgl_dwt_mark_matched(DglDwtState *s, unsigned index)
{
    if (index < s->num_comparators && s->trace_enabled) {
        s->matched |= 1u << index;
    }
}

static int dgl_dwt_pre_load(void *opaque)
{
    DglDwtState *s = opaque;

    s->cyccnt_disable_secure = false;
    return 0;
}

static bool dgl_dwt_secure_gate_needed(void *opaque)
{
    return ((DglDwtState *)opaque)->cyccnt_disable_secure;
}

static const VMStateDescription vmstate_dgl_dwt_secure_gate = {
    .name = "armv7m/dwt/secure-gate",
    .version_id = 1,
    .minimum_version_id = 1,
    .needed = dgl_dwt_secure_gate_needed,
    .fields = (const VMStateField[]) {
        VMSTATE_BOOL(cyccnt_disable_secure, DglDwtState),
        VMSTATE_END_OF_LIST()
    },
};

const VMStateDescription vmstate_dgl_dwt = {
    .name = "armv7m/dwt",
    .version_id = 1,
    .minimum_version_id = 1,
    .pre_load = dgl_dwt_pre_load,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT8_EQUAL(num_comparators, DglDwtState),
        VMSTATE_BOOL(trace_enabled, DglDwtState),
        VMSTATE_BOOL(cyccnt_enabled, DglDwtState),
        VMSTATE_UINT32(cyccnt, DglDwtState),
        VMSTATE_UINT32(cycle_fraction, DglDwtState),
        VMSTATE_INT64(updated_ns, DglDwtState),
        VMSTATE_UINT64(hclk_hz, DglDwtState),
        VMSTATE_UINT32_ARRAY(comp, DglDwtState, DGL_DWT_MAX_COMPARATORS),
        VMSTATE_UINT8_ARRAY(mask, DglDwtState, DGL_DWT_MAX_COMPARATORS),
        VMSTATE_UINT8_ARRAY(function, DglDwtState, DGL_DWT_MAX_COMPARATORS),
        VMSTATE_UINT8(matched, DglDwtState),
        VMSTATE_END_OF_LIST()
    },
    .subsections = (const VMStateDescription * const []) {
        &vmstate_dgl_dwt_secure_gate,
        NULL
    },
};
