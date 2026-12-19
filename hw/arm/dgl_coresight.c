/*
 * EmbedRunner guest Armv7-M DebugMonitor and Flash Patch and Breakpoint.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "exec/breakpoint.h"
#include "exec/cputlb.h"
#include "exec/target_page.h"
#include "exec/watchpoint.h"
#include "hw/arm/dgl_coresight.h"
#include "hw/intc/armv7m_nvic.h"
#include "migration/vmstate.h"
#include "target/arm/cpu.h"

#define FP_CTRL 0x00
#define FP_COMP_BASE 0x08
#define FP_CTRL_KEY (1u << 1)
#define FP_CTRL_ENABLE 1u
#define FP_COMP_ENABLE 1u
#define FP_COMP_ADDRESS 0x1ffffffcu
#define FP_COMP_REPLACE_SHIFT 30
#define FP_COMP_REPLACE (3u << FP_COMP_REPLACE_SHIFT)

static void dgl_fpb_update(DglCoreSightState *s)
{
    CPUState *cs = CPU(s->cpu);

    for (unsigned i = 0; i < s->fpb_code_comparators; ++i) {
        uint32_t comp = s->fpb_comp[i];
        unsigned halves = comp >> FP_COMP_REPLACE_SHIFT;

        for (unsigned half = 0; half < 2; ++half) {
            CPUBreakpoint **bp = &s->breakpoints[i][half];
            uint32_t addr = (comp & FP_COMP_ADDRESS) + 2 * half;

            if (*bp) {
                cpu_breakpoint_remove_by_ref(cs, *bp);
                *bp = NULL;
            }
            if (s->fpb_enabled && (s->demcr & DGL_DEMCR_MON_EN) &&
                (comp & FP_COMP_ENABLE) && (halves & (1u << half))) {
                cpu_breakpoint_insert(cs, addr, BP_CPU, bp);
            }
        }
    }

    /* Leave any chain entered before the comparator configuration changed. */
    cpu_exit(cs);
}

static void dgl_dwt_update(DglCoreSightState *s)
{
    CPUState *cs = CPU(s->cpu);

    for (unsigned i = 0; i < s->dwt_comparators; ++i) {
        CPUWatchpoint **wp = &s->watchpoints[i];
        uint32_t addr;
        uint64_t len;
        int flags = dgl_dwt_watchpoint(&s->dwt, i, &addr, &len);

        if (*wp) {
            bool spans_pages = (*wp)->len > -((*wp)->vaddr | TARGET_PAGE_MASK);

            if (cs->watchpoint_hit == *wp) {
                cs->watchpoint_hit = NULL;
                cpu_reset_interrupt(cs, CPU_INTERRUPT_DEBUG);
            }
            cpu_watchpoint_remove_by_ref(cs, *wp);
            if (spans_pages) {
                tlb_flush(cs);
            }
            *wp = NULL;
        }
        if (flags) {
            /* Stop after the instruction so the trapped access commits once. */
            cpu_watchpoint_insert(cs, addr, len, BP_CPU | flags, wp);
        }
    }
}

bool dgl_coresight_watchpoint_matches(DglCoreSightState *s, CPUWatchpoint *wp)
{
    vaddr addr = wp->access_addr;
    vaddr end = addr + wp->access_len - 1;
    int access = (wp->flags & BP_WATCHPOINT_HIT) >> BP_HIT_SHIFT;
    bool matched = false;

    /* Exclude PPB accesses, including writes to a comparator itself. */
    if (addr >= 0xe0000000 && addr < 0xe0100000) {
        return false;
    }

    /* A single access can set several MATCHED flags but takes one exception. */
    for (unsigned i = 0; i < s->dwt_comparators; ++i) {
        CPUWatchpoint *cmp = s->watchpoints[i];

        if (cmp && (cmp->flags & access) && cmp->vaddr <= end &&
            addr <= cmp->vaddr + cmp->len - 1) {
            dgl_dwt_mark_matched(&s->dwt, i);
            matched = true;
        }
    }
    return matched;
}

void dgl_coresight_set_demcr(DglCoreSightState *s, uint32_t value)
{
    uint32_t old = s->demcr;
    uint32_t mask = DGL_DEMCR_TRCENA;

    if (s->cpu->m_debug) {
        mask |= DGL_DEMCR_MON_EN;
    }
    s->demcr = value & mask;
    if ((old ^ s->demcr) & DGL_DEMCR_TRCENA) {
        dgl_dwt_set_trace_enabled(&s->dwt, s->demcr & DGL_DEMCR_TRCENA);
        if (s->dwt_comparators) {
            dgl_dwt_update(s);
        }
    }
    if ((old ^ s->demcr) & DGL_DEMCR_MON_EN) {
        dgl_fpb_update(s);
    }
}

static MemTxResult dgl_dwt_mmio_read(void *opaque, hwaddr offset,
                                     uint64_t *value, unsigned size,
                                     MemTxAttrs attrs)
{
    DglCoreSightState *s = opaque;

    if (attrs.user) {
        return MEMTX_ERROR;
    }
    *value = dgl_dwt_read(&s->dwt, offset);
    return MEMTX_OK;
}

static MemTxResult dgl_dwt_mmio_write(void *opaque, hwaddr offset,
                                      uint64_t value, unsigned size,
                                      MemTxAttrs attrs)
{
    DglCoreSightState *s = opaque;

    if (attrs.user) {
        return MEMTX_ERROR;
    }
    if (dgl_dwt_write(&s->dwt, offset, value,
                      attrs.secure || attrs.unspecified)) {
        dgl_dwt_update(s);
    }
    return MEMTX_OK;
}

const MemoryRegionOps dgl_coresight_dwt_ops = {
    .read_with_attrs = dgl_dwt_mmio_read,
    .write_with_attrs = dgl_dwt_mmio_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid.min_access_size = 4,
    .valid.max_access_size = 4,
};

static unsigned fpb_comparators(DglCoreSightState *s)
{
    return s->fpb_code_comparators + s->fpb_literal_comparators;
}

static MemTxResult dgl_fpb_mmio_read(void *opaque, hwaddr offset,
                                     uint64_t *value, unsigned size,
                                     MemTxAttrs attrs)
{
    DglCoreSightState *s = opaque;

    if (attrs.user) {
        return MEMTX_ERROR;
    }

    *value = 0;
    if (offset == FP_CTRL) {
        /* REV = 0 (FPBv1); the KEY is write-only. */
        *value = (s->fpb_literal_comparators << 8) |
                 (s->fpb_code_comparators << 4) |
                 (s->fpb_enabled ? FP_CTRL_ENABLE : 0);
    } else if (offset >= FP_COMP_BASE) {
        unsigned i = (offset - FP_COMP_BASE) / 4;

        if (i < fpb_comparators(s)) {
            *value = s->fpb_comp[i];
        }
    }
    return MEMTX_OK;
}

static MemTxResult dgl_fpb_mmio_write(void *opaque, hwaddr offset,
                                      uint64_t value, unsigned size,
                                      MemTxAttrs attrs)
{
    DglCoreSightState *s = opaque;

    if (attrs.user) {
        return MEMTX_ERROR;
    }

    if (offset == FP_CTRL) {
        bool enabled = value & FP_CTRL_ENABLE;

        if ((value & FP_CTRL_KEY) && s->fpb_enabled != enabled) {
            s->fpb_enabled = enabled;
            dgl_fpb_update(s);
        }
    } else if (offset >= FP_COMP_BASE) {
        unsigned i = (offset - FP_COMP_BASE) / 4;
        uint32_t mask = FP_COMP_ADDRESS | FP_COMP_ENABLE;

        if (i < s->fpb_code_comparators) {
            mask |= FP_COMP_REPLACE;
        }
        if (i < fpb_comparators(s) && s->fpb_comp[i] != (value & mask)) {
            s->fpb_comp[i] = value & mask;
            if (i < s->fpb_code_comparators) {
                dgl_fpb_update(s);
            }
        }
    }
    /* FP_REMAP is RAZ/WI. Literal comparator storage is visible only. */
    return MEMTX_OK;
}

const MemoryRegionOps dgl_coresight_fpb_ops = {
    .read_with_attrs = dgl_fpb_mmio_read,
    .write_with_attrs = dgl_fpb_mmio_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid.min_access_size = 4,
    .valid.max_access_size = 4,
};

void dgl_coresight_reset(DglCoreSightState *s, uint32_t previous_dfsr)
{
    if (s->debug_power) {
        /*
         * Local reset clears monitor control. The NVIC resets pending and
         * active state separately, while sticky debug status is retained.
         */
        s->demcr &= DGL_DEMCR_TRCENA;
        s->cpu->env.v7m.dfsr = previous_dfsr;
    } else {
        s->demcr = 0;
        s->cpu->env.v7m.dfsr = 0;
        s->fpb_enabled = false;
        memset(s->fpb_comp, 0, sizeof(s->fpb_comp));
        dgl_dwt_reset(&s->dwt);
    }
    if (s->cpu->m_debug) {
        dgl_fpb_update(s);
        dgl_dwt_update(s);
    }
}

void dgl_coresight_power_input(void *opaque, int n, int level)
{
    DglCoreSightState *s = opaque;
    bool powered = level != 0;
    bool lost = s->debug_power && !powered;

    if (!s->cpu) {
        return;
    }
    s->debug_power = powered;
    if (lost) {
        dgl_coresight_reset(s, 0);
        if (s->cpu->m_debug) {
            armv7m_nvic_clear_debug_pending(s->cpu->env.nvic);
        }
    }
}

static int dgl_coresight_post_load(void *opaque, int version_id)
{
    DglCoreSightState *s = opaque;
    uint32_t mask = DGL_DEMCR_TRCENA;

    if (s->cpu->m_debug) {
        mask |= DGL_DEMCR_MON_EN;
    }
    if (s->demcr & ~mask) {
        return -EINVAL;
    }
    if (s->cpu->m_debug) {
        dgl_fpb_update(s);
        dgl_dwt_update(s);
    }
    return 0;
}

const VMStateDescription vmstate_dgl_coresight = {
    .name = "armv7m/coresight/state",
    .version_id = 1,
    .minimum_version_id = 1,
    .post_load = dgl_coresight_post_load,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32_EQUAL(dwt_comparators, DglCoreSightState),
        VMSTATE_UINT32_EQUAL(fpb_code_comparators, DglCoreSightState),
        VMSTATE_UINT32_EQUAL(fpb_literal_comparators, DglCoreSightState),
        VMSTATE_UINT32(demcr, DglCoreSightState),
        VMSTATE_BOOL(fpb_enabled, DglCoreSightState),
        VMSTATE_BOOL(debug_power, DglCoreSightState),
        VMSTATE_UINT32_ARRAY(fpb_comp, DglCoreSightState,
                             DGL_FPB_MAX_CODE + DGL_FPB_MAX_LITERAL),
        VMSTATE_STRUCT(dwt, DglCoreSightState, 1, vmstate_dgl_dwt, DglDwtState),
        VMSTATE_END_OF_LIST()
    },
};
