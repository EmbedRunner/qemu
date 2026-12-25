/* Optional single-CPU cycle budgeting. SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef EXEC_CLOCKED_ICOUNT_H
#define EXEC_CLOCKED_ICOUNT_H

/* Selected before the vCPU is created, immutable for its whole lifetime. */
extern bool icount_clocked;
extern uint8_t icount_refill_pending;
/* Optional single-core memory timing. Set before the first TB. */
extern bool icount_memory_timing;
extern uint8_t icount_memory_lines;
void icount_memory_wait(CPUState *cpu, unsigned cycles);
bool icount_clocked_init(uint64_t hz, Error **errp);
void icount_clocked_rate(uint64_t hz);
void icount_clocked_reset(void);
bool icount_clocked_prepare(CPUState *cpu);

#endif
