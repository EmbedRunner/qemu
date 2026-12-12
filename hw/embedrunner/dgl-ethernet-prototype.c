/*
 * Two-node shared-memory Ethernet experiment.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "dgl-node.h"
#include "net/net.h"
#include "hw/net/imx_fec.h"

#ifdef CONFIG_POSIX
#include <sys/mman.h>
#include "migration/blocker.h"
#include "qapi/error.h"
#include "qemu/atomic.h"

#define CABLE_PATH "DGL_ETHERNET_PROTO_FILE"
#define CABLE_MAGIC "DGLETH05"
#define FRAME_BYTES 1514
#define BANK_SLOTS 64
#define RX_SLOTS_MAX 64
#define TRACE_CAPACITY 4096
#define ETHERNET_HEADER_BYTES 14

/* Matches the capture ring in emrun-core/src/sim/ethernet_capture.rs. */
typedef enum CableTraceOutcome {
    CABLE_TRACE_TX = 0,
    CABLE_TRACE_RX,
    CABLE_TRACE_TX_FULL,
    CABLE_TRACE_RX_FULL,
    CABLE_TRACE_EXPIRED,
    CABLE_TRACE_FEC_UNAVAILABLE,
    CABLE_TRACE_INVALID_TX,
} CableTraceOutcome;

typedef struct CableTraceEvent {
    uint64_t time_ns;
    uint32_t frame_id;
    uint16_t len;
    uint8_t outcome;
    uint8_t header_len;
    uint8_t header[ETHERNET_HEADER_BYTES];
    uint8_t reserved[2];
} CableTraceEvent;

typedef struct CableCapture {
    char magic[8];
    uint64_t cookie;
    uint32_t side, ready_pid, peer_down, reserved;
    uint32_t enabled, written, consumed, missed;
    CableTraceEvent events[TRACE_CAPACITY];
} CableCapture;

QEMU_BUILD_BUG_ON(sizeof(CableTraceEvent) != 32);
QEMU_BUILD_BUG_ON(sizeof(CableCapture) != 48 + 32 * TRACE_CAPACITY);


typedef struct CableStats {
    uint64_t tx, tx_bytes, full, invalid;
    uint64_t rx, rx_bytes, busy;
    uint64_t latency_sum, latency_min, latency_max, clock_skew;
    uint64_t missing, peak;
    uint64_t rx_full, rx_queued, rx_peak, rx_pending;
    uint64_t mtu_samples, mtu_latency_sum, mtu_latency_max, mtu_queued;
    uint64_t rx_expired, mtu_expired;
} CableStats;

typedef struct CableFrame {
    uint64_t sent_ns;
    uint16_t len;
    uint8_t bytes[FRAME_BYTES];
    /* Reuse the trailing padding to preserve the cable ABI. */
    uint32_t trace_id;
} CableFrame;

typedef struct CableBank {
    uint64_t generation;
    uint32_t count;
    uint32_t head; /* FIFO only */
    CableFrame frames[BANK_SLOTS];
} CableBank;

typedef struct CableMemory {
    char magic[8];
    uint32_t slots;
    uint32_t rx_slots;
    uint64_t rx_max_age_ns;
    uint64_t cookie;
    CableStats stats[2];
    CableBank banks[2][2];
    CableBank pending[2];
} CableMemory;

/* Keep the layout in sync with scripts/ethernet-prototype/benchmark.py. */
QEMU_BUILD_BUG_ON(sizeof(CableFrame) != 1528);
QEMU_BUILD_BUG_ON(sizeof(CableBank) != 97808);
QEMU_BUILD_BUG_ON(sizeof(CableMemory) != 587248);

typedef struct DglEthernetCable {
    NetClientState nc;
    DglNodeMachineState *machine;
    CableMemory *memory;
    CableCapture *capture;
    Error *migration_blocker;
    uint64_t epoch;
    uint32_t count;
    uint32_t slots;
    CableBank *rx_queue;
    uint64_t rx_max_age_ns;
    uint32_t rx_slots;
    unsigned side;
    bool disconnected;
    bool opened;
    bool sealed;
} DglEthernetCable;

static void cable_trace(DglEthernetCable *cable, CableTraceOutcome outcome,
                        uint64_t time_ns, uint32_t frame_id,
                        const uint8_t *bytes, size_t len)
{
    CableCapture *capture = cable->capture;
    CableTraceEvent *event;
    uint32_t written;

    if (!capture || !qatomic_load_acquire(&capture->enabled)) {
        return;
    }
    written = qatomic_read(&capture->written);
    if (written - qatomic_load_acquire(&capture->consumed) == TRACE_CAPACITY) {
        qatomic_inc(&capture->missed);
        return;
    }
    event = &capture->events[written % TRACE_CAPACITY];
    event->time_ns = time_ns;
    event->frame_id = frame_id;
    event->len = MIN(len, UINT16_MAX);
    event->outcome = outcome;
    event->header_len = (len >= ETHERNET_HEADER_BYTES) ?
                        ETHERNET_HEADER_BYTES : 0;
    if (event->header_len) {
        memcpy(event->header, bytes, ETHERNET_HEADER_BYTES);
    }
    qatomic_store_release(&capture->written, written + 1);
}

static void cable_trace_rx(DglEthernetCable *cable, CableTraceOutcome outcome,
                           const CableFrame *frame, uint64_t now)
{
    cable_trace(cable, outcome, now, frame->trace_id, frame->bytes, frame->len);
}

static ssize_t cable_transmit(NetClientState *nc, const uint8_t *buf,
                              size_t len)
{
    DglEthernetCable *cable = (DglEthernetCable *)nc;
    CableStats *stats = &cable->memory->stats[cable->side];
    CableFrame *frame;
    uint64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);

    stats->tx++;
    stats->tx_bytes += len;
    if (len < 14 || len > FRAME_BYTES || !cable->opened || cable->sealed) {
        stats->invalid++;
        cable_trace(cable, CABLE_TRACE_INVALID_TX, now, stats->tx, buf, len);
        /* Returning zero would disable further receives on this queue. */
        return len ? (ssize_t)len : -EINVAL;
    }
    if (cable->count == cable->slots) {
        stats->full++;
        cable_trace(cable, CABLE_TRACE_TX_FULL, now, stats->tx, buf, len);
        return len;
    }

    frame = &cable->memory->banks[cable->side][cable->epoch % 2]
                                  .frames[cable->count++];
    frame->sent_ns = now;
    frame->trace_id = stats->tx;
    frame->len = len;
    memcpy(frame->bytes, buf, len);
    /* Keep unsealed work visible for a clean exit between grants. */
    cable->memory->banks[cable->side][cable->epoch % 2].count = cable->count;
    stats->peak = MAX(stats->peak, cable->count);
    cable_trace(cable, CABLE_TRACE_TX, now, frame->trace_id, buf, len);
    return len;
}

void dgl_ethernet_seal(DglNodeMachineState *s)
{
    DglEthernetCable *cable = s->ethernet;
    CableBank *bank;

    if (!cable || !cable->opened || cable->sealed || cable->disconnected) {
        return;
    }
    bank = &cable->memory->banks[cable->side][cable->epoch % 2];
    qatomic_store_release(&bank->generation, cable->epoch + 1);
    cable->sealed = true;
}

/* Return false only if the FEC can be retried at a later grant. */
static bool cable_deliver(DglEthernetCable *cable, const CableFrame *frame,
                          uint64_t now)
{
    CableStats *stats = &cable->memory->stats[cable->side];
    uint64_t latency;
    NetClientState *peer = cable->nc.peer;
    IMXFecRx result;

    if (!peer || cable->nc.link_down || peer->link_down) {
        stats->busy++;
        cable_trace_rx(cable, CABLE_TRACE_FEC_UNAVAILABLE, frame, now);
        return true;
    }
    if (now < frame->sent_ns) {
        /* Use only the bounded FIFO when the sender ran past its grant. */
        return false;
    }
    result = imx_fec_receive_checked(peer, frame->bytes, frame->len);
    if (result == IMX_FEC_RX_RETRY) {
        return false;
    }
    if (result == IMX_FEC_RX_DISCARD) {
        stats->busy++;
        cable_trace_rx(cable, CABLE_TRACE_FEC_UNAVAILABLE, frame, now);
        return true;
    }
    cable_trace_rx(cable, CABLE_TRACE_RX, frame, now);
    stats->rx++;
    stats->rx_bytes += frame->len;
    latency = now - frame->sent_ns;
    stats->latency_sum += latency;
    if (stats->rx == 1 || latency < stats->latency_min) {
        stats->latency_min = latency;
    }
    stats->latency_max = MAX(stats->latency_max, latency);
    if (frame->len == FRAME_BYTES) {
        stats->mtu_samples++;
        stats->mtu_latency_sum += latency;
        stats->mtu_latency_max = MAX(stats->mtu_latency_max, latency);
    }
    return true;
}

static bool cable_expire(DglEthernetCable *cable, const CableFrame *frame,
                         uint64_t now)
{
    CableStats *stats = &cable->memory->stats[cable->side];

    /* The budget starts at FEC egress, including time in the shared bank. */
    if (!cable->rx_max_age_ns || now < frame->sent_ns ||
        now - frame->sent_ns <= cable->rx_max_age_ns) {
        return false;
    }
    stats->rx_expired++;
    cable_trace_rx(cable, CABLE_TRACE_EXPIRED, frame, now);
    if (frame->len == FRAME_BYTES) {
        stats->mtu_expired++;
    }
    return true;
}

static bool cable_drain_rx(DglEthernetCable *cable, uint64_t now)
{
    CableStats *stats = &cable->memory->stats[cable->side];

    CableBank *queue = cable->rx_queue;

    while (queue->count) {
        const CableFrame *frame = &queue->frames[queue->head];

        if (!cable_expire(cable, frame, now) &&
            !cable_deliver(cable, frame, now)) {
            return false;
        }
        queue->head = (queue->head + 1) % cable->rx_slots;
        stats->rx_pending = --queue->count;
    }
    return true;
}

static void cable_enqueue_rx(DglEthernetCable *cable, const CableFrame *frame,
                             uint64_t now)
{
    CableStats *stats = &cable->memory->stats[cable->side];
    CableBank *queue = cable->rx_queue;
    uint32_t tail;

    if (queue->count == cable->rx_slots) {
        stats->rx_full++;
        cable_trace_rx(cable, CABLE_TRACE_RX_FULL, frame, now);
        return;
    }
    tail = (queue->head + queue->count) % cable->rx_slots;
    /* The peer may overwrite this shared bank after the next grant. */
    queue->frames[tail] = *frame;
    stats->rx_queued++;
    if (frame->len == FRAME_BYTES) {
        stats->mtu_queued++;
    }
    stats->rx_pending = ++queue->count;
    stats->rx_peak = MAX(stats->rx_peak, queue->count);
}

void dgl_ethernet_advance(DglNodeMachineState *s, uint64_t now)
{
    DglEthernetCable *cable = s->ethernet;
    CableStats *stats;
    CableBank *bank;
    uint64_t completed;
    uint32_t count;
    bool ready;

    if (!cable || cable->disconnected) {
        return;
    }
    if (cable->capture && qatomic_load_acquire(&cable->capture->peer_down)) {
        /* The core retired both directions before releasing this grant. */
        cable->disconnected = true;
        cable->nc.link_down = true;
        imx_fec_disconnect(cable->nc.peer);
        return;
    }
    if (!cable->opened) {
        cable->opened = true;
        return;
    }

    /* A second bank lets a fast node run while its peer drains this bank. */
    completed = cable->epoch++;
    cable->count = 0;
    cable->sealed = false;
    stats = &cable->memory->stats[cable->side];

    /* Retry older frames before reading the new batch, even if it is empty. */
    ready = cable_drain_rx(cable, now);
    bank = &cable->memory->banks[1 - cable->side][completed % 2];
    if (qatomic_load_acquire(&bank->generation) != completed + 1) {
        stats->missing++;
        if (cable->capture) {
            dgl_desc_fail("Ethernet grant has no matching peer bank");
        }
        return;
    }
    count = MIN(bank->count, cable->slots);
    for (uint32_t i = 0; i < count; i++) {
        const CableFrame *frame = &bank->frames[i];

        if (frame->len < 14 || frame->len > FRAME_BYTES) {
            stats->busy++;
            cable_trace_rx(cable, CABLE_TRACE_FEC_UNAVAILABLE, frame, now);
            continue;
        }
        if (cable_expire(cable, frame, now) ||
            (ready && cable_deliver(cable, frame, now))) {
            continue;
        }
        if (cable->rx_slots == 0) {
            stats->busy++;
            cable_trace_rx(cable, CABLE_TRACE_FEC_UNAVAILABLE, frame, now);
            continue;
        }
        /* The FEC gets one chance per grant once it reports busy. */
        ready = false;
        cable_enqueue_rx(cable, frame, now);
    }
    /* Every frame now has a terminal outcome or belongs to the FIFO. */
    bank->count = 0;
}

/* QMP may restore a transient link, but cannot reconnect an exited peer. */
static void cable_link_changed(NetClientState *nc)
{
    DglEthernetCable *cable = (DglEthernetCable *)nc;

    if (cable->disconnected) {
        nc->link_down = true;
    }
}

/* Acknowledge only after the FEC and lockstep link are both realized. */
void dgl_ethernet_ready(DglNodeMachineState *s)
{
    DglEthernetCable *cable = s->ethernet;

    if (cable && cable->capture) {
        if (!cable->nc.peer || !s->grant_timer ||
            qatomic_cmpxchg(&cable->capture->ready_pid, 0, getpid())) {
            dgl_desc_fail("cannot attach Ethernet endpoint");
        }
    }
}

static void cable_cleanup(NetClientState *nc)
{
    DglEthernetCable *cable = (DglEthernetCable *)nc;

    migrate_del_blocker(&cable->migration_blocker);
    cable->machine->ethernet = NULL;
    munmap(cable->memory, sizeof(CableMemory));
    if (cable->capture) {
        munmap(cable->capture, sizeof(CableCapture));
    }
}

static NetClientInfo cable_info = {
    .type = NET_CLIENT_DRIVER_DGL_ISOLATED,
    .size = sizeof(DglEthernetCable),
    .receive = cable_transmit,
    .cleanup = cable_cleanup,
    .link_status_changed = cable_link_changed,
};

NetClientState *dgl_ethernet_create(DglNodeMachineState *s, QDict *desc,
                                    const char **mac)
{
    const char *path = getenv(CABLE_PATH);
    const char *trace_path = NULL;
    DglEthernetCable *cable;
    CableMemory *memory;
    struct stat status;
    unsigned side;
    int fd;

    if (qdict_haskey(desc, "ethernet")) {
        QDict *eth = dgl_desc_dict(desc, "ethernet", "description");

        trace_path = dgl_desc_str(eth, "trace_path", "ethernet");
        if (path || !g_path_is_absolute(trace_path) ||
            !g_path_is_absolute(dgl_desc_str(eth, "path", "ethernet"))) {
            dgl_desc_fail("v3 needs absolute, unambiguous Ethernet paths");
        }
        path = dgl_desc_str(eth, "path", "ethernet");
        side = dgl_desc_u32(eth, "side", "ethernet");
        if (side > 1) {
            dgl_desc_fail("Ethernet cable side must be 0 or 1");
        }
    } else if (!path) {
        return NULL;
    } else if (!strcmp(s->node_name, "a")) {
        side = 0;
    } else if (!strcmp(s->node_name, "b")) {
        side = 1;
    } else {
        dgl_desc_fail(CABLE_PATH " requires i.MX6Q nodes named a and b");
    }
    *mac = side == 0 ? "02:00:00:00:00:01" : "02:00:00:00:00:02";
    fd = open(path, O_RDWR | O_CLOEXEC | O_NOFOLLOW);
    if (fd < 0) {
        dgl_desc_fail("opening Ethernet prototype buffer: %s", strerror(errno));
    }
    if (fstat(fd, &status) || !S_ISREG(status.st_mode) ||
        status.st_size != sizeof(CableMemory)) {
        close(fd);
        dgl_desc_fail("invalid Ethernet prototype buffer");
    }
    memory = mmap(NULL, sizeof(*memory), PROT_READ | PROT_WRITE, MAP_SHARED,
                  fd, 0);
    close(fd);
    if (memory == MAP_FAILED) {
        dgl_desc_fail("mapping Ethernet prototype buffer failed");
    }
    if (memcmp(memory->magic, CABLE_MAGIC, sizeof(memory->magic)) ||
        memory->slots < 1 || memory->slots > BANK_SLOTS ||
        memory->rx_slots > RX_SLOTS_MAX) {
        munmap(memory, sizeof(*memory));
        dgl_desc_fail("invalid Ethernet prototype header");
    }

    cable = (DglEthernetCable *)qemu_new_net_client(
        &cable_info, NULL, "dgl-ethernet-prototype", s->node_name);
    cable->machine = s;
    cable->side = side;
    cable->memory = memory;
    if (trace_path) {
        fd = open(trace_path, O_RDWR | O_CLOEXEC | O_NOFOLLOW);
        if (fd < 0 || fstat(fd, &status) || !S_ISREG(status.st_mode) ||
            status.st_size != sizeof(CableCapture)) {
            dgl_desc_fail("cannot open Ethernet capture buffer");
        }
        cable->capture = mmap(NULL, sizeof(CableCapture),
                              PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
        close(fd);
        if (cable->capture == MAP_FAILED) {
            dgl_desc_fail("cannot map Ethernet capture buffer");
        }
        if (memcmp(cable->capture->magic, "DGLETR01", 8) ||
            !memory->cookie || cable->capture->cookie != memory->cookie ||
            cable->capture->side != side || cable->capture->ready_pid) {
            dgl_desc_fail("Ethernet capture ABI or endpoint mismatch");
        }
    }
    cable->slots = memory->slots;
    cable->rx_slots = memory->rx_slots;
    cable->rx_max_age_ns = memory->rx_max_age_ns;
    cable->rx_queue = &memory->pending[side];
    error_setg(&cable->migration_blocker,
               "Ethernet prototype buffer is external");
    migrate_add_blocker(&cable->migration_blocker, &error_fatal);
    s->ethernet = cable;
    return &cable->nc;
}

#else

NetClientState *dgl_ethernet_create(DglNodeMachineState *s, QDict *desc,
                                    const char **mac)
{
    if (qdict_haskey(desc, "ethernet") || getenv("DGL_ETHERNET_PROTO_FILE")) {
        dgl_desc_fail("the Ethernet prototype requires a POSIX host");
    }
    return NULL;
}

void dgl_ethernet_ready(DglNodeMachineState *s)
{
}

void dgl_ethernet_seal(DglNodeMachineState *s)
{
}

void dgl_ethernet_advance(DglNodeMachineState *s, uint64_t now)
{
}
#endif
