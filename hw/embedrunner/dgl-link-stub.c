/*
 * Fallback link layer used when QEMU is built without emrun-bridge-ffi.
 * Every call fails, so dgl-node only works without link=.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include <dgl_link.h>

DglLink *dgl_link_open(const char *name, const char *node_name, char *err, size_t err_len)
{
    if (err && err_len) {
        snprintf(err, err_len, "QEMU was built without emrun-bridge-ffi");
    }
    return NULL;
}

void dgl_link_close(DglLink *link) {}

uint32_t dgl_link_cpu_count(const DglLink *link) { return 0; }

int dgl_link_try_stable_read(DglLink *link, uint32_t cpu, uint32_t region,
                             uint64_t offset, uint64_t earliest_ns,
                             uint64_t latest_ns, uint64_t *value,
                             uint32_t attrs, uint32_t view)
{
    return 0;
}

int dgl_link_mmio(DglLink *link, uint32_t cpu, uint32_t region, uint64_t offset,
                  uint32_t size, int is_write, uint64_t time_ns, uint64_t pc, uint64_t *value,
                  DglApplyFn apply, void *opaque, uint32_t attrs, uint32_t view)
{
    return DGL_ERR_CLOSED;
}

int dgl_link_sync_events(const DglLink *link) { return 0; }

int dgl_link_wait_event(DglLink *link, DglEvent *ev, uint32_t timeout_ms)
{
    return DGL_ERR_CLOSED;
}

int dgl_link_signal_out(DglLink *link, uint32_t cpu, uint32_t line, uint32_t level,
                        uint64_t time_ns, DglApplyFn apply, void *opaque)
{
    return DGL_ERR_CLOSED;
}

int dgl_link_timer_fired(DglLink *link, uint32_t cpu, uint64_t token, uint64_t now_ns,
                         DglApplyFn apply, void *opaque)
{
    return DGL_ERR_CLOSED;
}

int dgl_link_run_state(DglLink *link, int running, uint64_t generation, uint64_t time_ns)
{
    return DGL_ERR_CLOSED;
}

int dgl_link_lockstep(const DglLink *link) { return 0; }

int dgl_link_uart_tx(DglLink *link, uint32_t cpu, uint32_t crossing, const uint8_t *data,
                     size_t len, uint64_t time_ns, DglApplyFn apply, void *opaque)
{
    return DGL_ERR_CLOSED;
}

int dgl_link_i2c(DglLink *link, uint32_t cpu, uint32_t crossing, uint32_t op, uint32_t data,
                 uint64_t time_ns, uint32_t *result, DglApplyFn apply, void *opaque)
{
    return DGL_ERR_CLOSED;
}

int dgl_link_quantum_done(DglLink *link, uint32_t cpu, uint64_t time_ns,
                          DglApplyFn apply, void *opaque)
{
    return DGL_ERR_CLOSED;
}

int dgl_link_invalidated(DglLink *link, uint64_t token, uint32_t status)
{
    return DGL_ERR_CLOSED;
}
