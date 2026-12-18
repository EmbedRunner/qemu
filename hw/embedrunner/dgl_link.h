/*
 * EmbedRunner link: C API used by the QEMU bridge module.
 *
 * Implemented in Rust by crates/emrun-bridge-ffi (MIT OR Apache-2.0) and linked
 * into QEMU as a static library. Spec: docs/link-protocol.md.
 *
 * SPDX-License-Identifier: MIT OR Apache-2.0
 */
#ifndef DGL_LINK_H
#define DGL_LINK_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define DGL_LINK_PROTOCOL_VERSION 17

typedef struct DglLink DglLink;

typedef enum DglEventKind {
    DGL_EV_NONE = 0,
    DGL_EV_SET_IRQ = 1,     /* line, level */
    DGL_EV_SHUTDOWN = 2,
    DGL_EV_PULSE_IRQ = 3,   /* line: set it to 1 and back to 0 in one step */
    DGL_EV_SCHEDULE_TIMER = 4, /* token, time_ns: arm a QEMU_CLOCK_VIRTUAL timer */
    DGL_EV_CANCEL_TIMER = 5,   /* token: disarm it if still armed */
    DGL_EV_PAUSE = 6,          /* token = generation: stop the vCPUs (v4); in a reply:
                                  before the next insn */
    DGL_EV_RESUME = 7,         /* token = generation: let the vCPUs run again (v4) */
    DGL_EV_UART_RX = 8,        /* line = crossing: deliver data[0..len] to its UART (v5) */
    DGL_EV_INVALIDATE_RANGE = 10, /* addr, range_len, token */
    DGL_EV_TIME_GRANT = 9,     /* time_ns: run until this virtual time (v5, lockstep) */
    DGL_EV_MEMORY_WATCH = 14,   /* addr = memory base, range_len = start, line = mask, level = shift */
    DGL_EV_BOOT_MAP = 13,       /* addr = vectors, level = alias, range_len = denied base or UINT64_MAX */
    DGL_EV_MEMORY_BUSY = 12,    /* addr = memory base, time_ns = deadline or 0 to release (v13) */
    DGL_EV_SET_CPU_CLOCK = 11,   /* line = CPU index, clock_hz (v12) */
    DGL_EV_MEMORY_PERMISSIONS = 15, /* addr, range_len, line = rights (v17) */
} DglEventKind;

/* MMIO attributes and reserved region for reporting a denied CPU memory access. */
#define DGL_MMIO_ATTR_SECURE 1u
#define DGL_MMIO_ATTR_UNPRIVILEGED 2u
#define DGL_MMIO_ATTR_FETCH 4u
#define DGL_MMIO_ATTR_DEBUG 8u
#define DGL_MMIO_ATTR_VALID 16u
#define DGL_MMIO_REGION_MEMORY_FAULT UINT32_MAX

/* DGL_EV_MEMORY_PERMISSIONS rights. */
#define DGL_MEMORY_NS_READ 1u
#define DGL_MEMORY_NS_WRITE 2u
#define DGL_MEMORY_NS_EXECUTE 4u
#define DGL_MEMORY_S_READ 8u
#define DGL_MEMORY_S_WRITE 16u
#define DGL_MEMORY_S_EXECUTE 32u

/* Bytes per UartTx frame (dgl_link_uart_tx splits longer writes) and per UartRx. */
#define DGL_UART_TX_MAX 40
#define DGL_UART_RX_MAX 48

typedef struct DglEvent {
    uint32_t kind;          /* DglEventKind */
    uint32_t line;          /* IRQ and UART events; SET_CPU_CLOCK: CPU index; MEMORY_PERMISSIONS: rights */
    uint32_t level;         /* SET_IRQ */
    uint32_t _reserved;
    uint64_t token;         /* SCHEDULE_TIMER, CANCEL_TIMER, INVALIDATE_RANGE; PAUSE,
                               RESUME: the request generation (v9) */
    uint64_t time_ns;       /* SCHEDULE_TIMER: deadline; TIME_GRANT: end of the grant */
    uint32_t len;           /* UART_RX: bytes in data */
    uint32_t _pad;
    uint8_t data[DGL_UART_RX_MAX]; /* UART_RX */
    uint64_t addr;           /* INVALIDATE_RANGE, MEMORY_PERMISSIONS: guest physical address */
    uint64_t range_len;      /* INVALIDATE_RANGE, MEMORY_PERMISSIONS: byte count */
    uint64_t clock_hz;       /* SET_CPU_CLOCK: frequency, zero if stopped */
} DglEvent;

/*
 * Applies one frame the core sent with a reply (DGL_EV_SET_IRQ, DGL_EV_PULSE_IRQ,
 * DGL_EV_SCHEDULE_TIMER, DGL_EV_CANCEL_TIMER, DGL_EV_PAUSE, DGL_EV_UART_RX,
 * DGL_EV_TIME_GRANT, DGL_EV_SET_CPU_CLOCK, DGL_EV_MEMORY_BUSY, DGL_EV_BOOT_MAP,
 * DGL_EV_MEMORY_WATCH, DGL_EV_MEMORY_PERMISSIONS), in the calling thread,
 * before the call that received it returns
 * (protocol v3). The bridge calls these with the BQL held.
 */
typedef void (*DglApplyFn)(void *opaque, const DglEvent *ev);

/* Return codes. */
#define DGL_OK 0
#define DGL_ERR_CLOSED -1   /* peer closed the link */
#define DGL_ERR_INVALID -2  /* bad argument */
#define DGL_ERR_BUS 1       /* MMIO: the core answered with a bus error */
#define DGL_ERR_RETRY 2     /* Controlled store: retry on release */
#define DGL_ERR_DENIED 3    /* MMIO: the access policy denied the operation */
#define DGL_ERR_PROTOCOL -4 /* incompatible or malformed link frame */
#define DGL_ERR_TIMEOUT -3  /* signal_out / timer_fired: ring full, event dropped */

/*
 * Longest wait of dgl_link_signal_out and dgl_link_timer_fired for room in
 * the engine-to-core ring (they run with the BQL held and must never wait
 * for the core indefinitely).
 */
#define DGL_EVENT_SEND_TIMEOUT_MS 1000

/*
 * Open a link created by the core and send Hello. Blocks until HelloAck
 * arrives or the core reports an error. On failure returns NULL and writes a
 * message into err (if err is not NULL).
 */
DglLink *dgl_link_open(const char *name, const char *node_name, char *err, size_t err_len);

/* Send Goodbye, mark the link closed and unmap it. Safe to call with NULL. */
void dgl_link_close(DglLink *link);

/* Number of vCPU sync slots the core created. */
uint32_t dgl_link_cpu_count(const DglLink *link);

/*
 * Return 1 and store a stable aligned 32-bit MMIO value in *value if it is
 * valid throughout the closed guest-time interval [earliest_ns, latest_ns].
 * The window must match attrs and view exactly. Debug accesses always miss.
 * Return 0 on a miss, leaving *value untouched. This call does not dispatch MMIO.
 */
int dgl_link_try_stable_read(DglLink *link, uint32_t cpu, uint32_t region,
                             uint64_t offset, uint64_t earliest_ns,
                             uint64_t latest_ns, uint64_t *value,
                             uint32_t attrs, uint32_t view);

/*
 * Forward one MMIO access, made at virtual time time_ns (QEMU_CLOCK_VIRTUAL,
 * ns), to the core and block until the reply.
 * pc is the guest instruction address, or UINT64_MAX if unavailable.
 * For writes *value is the data; for reads *value receives the data.
 * attrs combines DGL_MMIO_ATTR_* flags. view is 0 for the canonical window
 * and 1 through UINT16_MAX for aliases. To report a denied CPU memory access,
 * use DGL_MMIO_REGION_MEMORY_FAULT and supply the physical address as offset.
 * The frames the access caused for this engine (IRQ changes, timers) are passed
 * to apply(opaque, ev) in order before this returns, so they take effect before
 * the vCPU resumes; with apply == NULL they are queued for dgl_link_wait_event.
 * Returns DGL_OK, DGL_ERR_BUS, DGL_ERR_RETRY, DGL_ERR_DENIED or a negative error.
 */
int dgl_link_mmio(DglLink *link, uint32_t cpu, uint32_t region, uint64_t offset,
                  uint32_t size, int is_write, uint64_t time_ns, uint64_t pc, uint64_t *value,
                  DglApplyFn apply, void *opaque, uint32_t attrs, uint32_t view);

/*
 * 1 if the core asked for sync events: dgl_link_signal_out and
 * dgl_link_timer_fired then wait for the core and apply the frames it sends
 * back; 0 if they only queue the event.
 */
int dgl_link_sync_events(const DglLink *link);

/*
 * Wait up to timeout_ms for an async event from the core.
 * Returns 1 if *ev was filled, 0 on timeout, negative on error.
 * Intended for a single dedicated bridge thread.
 */
int dgl_link_wait_event(DglLink *link, DglEvent *ev, uint32_t timeout_ms);

/*
 * Report a QEMU-side output signal change at virtual time time_ns to the core.
 * With sync events (dgl_link_sync_events), this is a request in the sync slot
 * of vCPU cpu: it waits for the core and passes the frames the change caused to
 * apply like dgl_link_mmio. The caller must own that slot: hold the BQL (no
 * MMIO of that vCPU can be in flight). If the slot is in use anyway, the event
 * is sent async. Without sync events it only pushes to the engine-to-core ring
 * (waiting at most DGL_EVENT_SEND_TIMEOUT_MS while it is full, then dropping
 * the event with DGL_ERR_TIMEOUT); cpu and apply are unused.
 */
int dgl_link_signal_out(DglLink *link, uint32_t cpu, uint32_t line, uint32_t level,
                        uint64_t time_ns, DglApplyFn apply, void *opaque);

/*
 * Report that timer token (DGL_EV_SCHEDULE_TIMER) expired at virtual time
 * now_ns; sync or async like dgl_link_signal_out. Safe from a timer callback
 * with the BQL held: the core never waits for this engine's async thread.
 */
int dgl_link_timer_fired(DglLink *link, uint32_t cpu, uint64_t token, uint64_t now_ns,
                         DglApplyFn apply, void *opaque);

/*
 * 1 if the core is the node's time master (lockstep, protocol v5): the engine
 * must not run past the end of its latest time grant. It calls
 * dgl_link_quantum_done at virtual time 0 and at the end of every grant.
 */
int dgl_link_lockstep(const DglLink *link);

/*
 * Report len bytes a UART sent on crossing at virtual time time_ns (v5), split
 * into frames of at most DGL_UART_TX_MAX bytes; sync or async like
 * dgl_link_signal_out (same slot ownership rules: hold the BQL).
 */
int dgl_link_uart_tx(DglLink *link, uint32_t cpu, uint32_t crossing, const uint8_t *data,
                     size_t len, uint64_t time_ns, DglApplyFn apply, void *opaque);

/* I2C bus operations of dgl_link_i2c (v10). */
#define DGL_I2C_START_WRITE 1  /* data = 7-bit address; *result = 0 ACK, 1 NACK */
#define DGL_I2C_START_READ  2  /* data = 7-bit address; *result = 0 ACK, 1 NACK */
#define DGL_I2C_WRITE       3  /* data = byte; *result = 0 ACK, 1 NACK */
#define DGL_I2C_READ        4  /* *result = the byte; the next READ ACKs it, NACK NACKs it */
#define DGL_I2C_NACK        5  /* the controller NACKs the byte it read last */
#define DGL_I2C_STOP        6
#define DGL_I2C_DISCONNECT  7  /* lost physical route, abort without STOP */

/*
 * Forward one bus operation of a QEMU I2C controller on crossing (any I2C crossing of
 * that controller) at virtual time time_ns to the core (v10), from the sync slot of
 * vCPU cpu, and block until the reply. *result receives the reply value (see the
 * DGL_I2C_* operations). The frames the operation caused are passed to apply(opaque, ev)
 * before this returns; apply must not be NULL. Returns DGL_OK, DGL_ERR_BUS (the core
 * refused the operation; *result is NACK, or 0xff for a read) or a negative error. The
 * caller must own the slot: hold the BQL.
 */
int dgl_link_i2c(DglLink *link, uint32_t cpu, uint32_t crossing, uint32_t op, uint32_t data,
                 uint64_t time_ns, uint32_t *result, DglApplyFn apply, void *opaque);

/*
 * The node reached the end of its time grant (or virtual time 0) at time_ns
 * (v5, lockstep). A sync request in the slot of vCPU cpu: blocks until the core
 * lets the node go on (all nodes reached the boundary), then passes the reply's
 * frames to apply: DGL_EV_TIME_GRANT with the next boundary, UART bytes that
 * crossed from other nodes, a Pause. A reply without DGL_EV_TIME_GRANT means:
 * stay at time_ns and call again when the vCPUs run. DGL_ERR_INVALID without
 * lockstep or if the slot is in use.
 */
int dgl_link_quantum_done(DglLink *link, uint32_t cpu, uint64_t time_ns,
                          DglApplyFn apply, void *opaque);

/*
 * Report a run-state change of the node's vCPUs at virtual time time_ns
 * (protocol v4): running == 0 sends Paused (after DGL_EV_PAUSE, or any other
 * stop such as a debugger), running != 0 sends Resumed. generation is the token
 * of the last DGL_EV_PAUSE / DGL_EV_RESUME the engine applied, 0 before any
 * (v9): the core ignores a report older than its latest request. Report again
 * when a request leaves the state unchanged (e.g. a Pause of a stopped VM).
 * Always async; waits at most DGL_EVENT_SEND_TIMEOUT_MS for room in the ring
 * (then DGL_ERR_TIMEOUT).
 */
int dgl_link_run_state(DglLink *link, int running, uint64_t generation, uint64_t time_ns);

/* InvalidateRange token zero denotes live DMA: success has no reply; failure
 * reports status and stops the engine. Nonzero tokens always receive a reply. */
int dgl_link_invalidated(DglLink *link, uint64_t token, uint32_t status);

#ifdef __cplusplus
}
#endif

#endif /* DGL_LINK_H */
