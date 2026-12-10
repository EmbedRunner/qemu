/* Isolated scripted ARP/ICMP test peer, with an optional fixed-lease DHCP responder.
 * SPDX-License-Identifier: GPL-2.0-or-later
 * Wire formats: RFC 826, RFC 791, RFC 792, RFC 2131/2132. No host networking or
 * guest driver code.
 */
#include "qemu/osdep.h"
#include "hw/core/qdev-properties.h"
#include "migration/vmstate.h"
#include "net/net.h"
#include "net/queue.h"
#include "qemu/error-report.h"
#include "qapi/qapi-commands-net.h"
#include "qapi/error.h"
#include "qobject/qnum.h"
#include "qemu/bswap.h"
#include "system/reset.h"
#include "dgl-node.h"
#include "dgl-isolated-peer.h"

#define TYPE_DGL_ISOLATED_PEER "dgl-isolated-peer"
OBJECT_DECLARE_SIMPLE_TYPE(DglIsolatedPeer, DGL_ISOLATED_PEER)
#include "dgl-isolated-packet.h"
#include "dgl-isolated-dhcp.h"
#define MAX_SCRIPT 16
#define MAX_REPLIES 16

typedef struct PeerClient {
    NetClientState nc;
    DglIsolatedPeer *owner;
} PeerClient;

typedef struct LinkEvent {
    uint32_t echo;
    uint64_t delay;
    bool up;
    int64_t deadline;
} LinkEvent;

typedef struct PeerReply {
    uint8_t data[MAX_FRAME];
    uint16_t len;
    int64_t at;
} PeerReply;

struct DglIsolatedPeer {
    DeviceState parent_obj;
    NetClientState *nc;
    char *endpoint;
    uint8_t mac[6], guest_mac[6], ip[4], guest_ip[4];
    uint32_t drops[MAX_SCRIPT], ndrops, nlinks;
    LinkEvent links[MAX_SCRIPT];
    QEMUTimer *link_timer, *reply_timer;
    uint32_t echo;
    uint64_t epoch, serial;
    bool up;
    bool dhcp;
    DhcpLease lease;
    uint32_t head, count;
    PeerReply replies[MAX_REPLIES];
    bool link_timer_last;
    bool receive_disabled, fec_receive_disabled;
};

static void peer_trace(DglIsolatedPeer *s, const char *event,
                       const uint8_t *data, size_t len)
{
    fprintf(stderr, "DGL_NET endpoint=%s epoch=%" PRIu64 " seq=%" PRIu64
            " ns=%" PRIu64 " event=%s echo=%u", s->endpoint, s->epoch,
            s->serial++, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL), event, s->echo);
    if (data) {
        fprintf(stderr, " frame=");
        for (size_t i = 0; i < len; i++) { fprintf(stderr, "%02x", data[i]); }
    }
    fputc('\n', stderr);
}

static void peer_link(DglIsolatedPeer *s, bool up)
{
    s->up = up;
    /* This net client has only the emulated FEC as its peer. */
    qmp_set_link(s->nc->name, up, &error_fatal);
    peer_trace(s, up ? "link-up" : "link-down", NULL, 0);
}

static void arm_links(DglIsolatedPeer *s)
{
    int64_t next = INT64_MAX;
    for (unsigned i = 0; i < s->nlinks; i++) {
        next = MIN(next, s->links[i].deadline);
    }
    if (next != INT64_MAX) {
        timer_mod(s->link_timer, next);
        s->link_timer_last = true;
    }
}

static void arm_replies(DglIsolatedPeer *s)
{
    if (s->count) {
        timer_mod(s->reply_timer, s->replies[s->head].at);
        s->link_timer_last = false;
    }
}

static void link_tick(void *opaque)
{
    DglIsolatedPeer *s = opaque;
    int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    for (unsigned i = 0; i < s->nlinks; i++) {
        if (s->links[i].deadline <= now) {
            s->links[i].deadline = INT64_MAX;
            peer_link(s, s->links[i].up);
        }
    }
    arm_links(s);
}

static void reply_tick(void *opaque)
{
    DglIsolatedPeer *s = opaque;
    int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    while (s->count && s->replies[s->head].at <= now) {
        unsigned n = s->head;
        s->head = (s->head + 1) % MAX_REPLIES;
        s->count--;
        if (s->up) {
            peer_trace(s, "rx", s->replies[n].data, s->replies[n].len);
            qemu_send_packet(s->nc, s->replies[n].data, s->replies[n].len);
        } else {
            peer_trace(s, "link-drop", NULL, 0);
        }
    }
    arm_replies(s);
}

static void enqueue_reply(DglIsolatedPeer *s, const uint8_t *data, size_t len)
{
    if (s->count == MAX_REPLIES) {
        peer_trace(s, "queue-drop", NULL, 0);
        return;
    }
    unsigned n = (s->head + s->count++) % MAX_REPLIES;
    memcpy(s->replies[n].data, data, len);
    s->replies[n].len = len;
    s->replies[n].at = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + 1000;
    arm_replies(s);
}

static ssize_t peer_receive(NetClientState *nc, const uint8_t *p, size_t len)
{
    DglIsolatedPeer *s = ((PeerClient *)nc)->owner;
    uint8_t reply[MAX_FRAME];
    size_t reply_len = 0;
    if (len < 14 || len > MAX_FRAME) { peer_trace(s, "invalid-frame", NULL, 0); return len; }
    peer_trace(s, "tx", p, len);
    if (!s->up) { return len; }
    int kind = isolated_packet(p, len, s->guest_mac, s->mac, s->guest_ip, s->ip,
                               reply, &reply_len);
    if (kind == 2) {
        if (s->echo == UINT32_MAX) { peer_trace(s, "ordinal-limit", NULL, 0); return len; }
        s->echo++;
        for (unsigned i = 0; i < s->nlinks; i++) {
            if (s->links[i].echo == s->echo) {
                s->links[i].deadline = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + s->links[i].delay;
            }
        }
        arm_links(s);
        for (unsigned i = 0; i < s->ndrops; i++) {
            if (s->drops[i] == s->echo) { peer_trace(s, "script-drop", NULL, 0); return len; }
        }
    }
    if (!kind && s->dhcp) {
        int answer = isolated_dhcp(p, len, s->guest_mac, s->mac, s->guest_ip, s->ip,
                                   &s->lease, reply, &reply_len);
        if (answer) {
            peer_trace(s, answer == DHCP_OFFER ? "dhcp-offer" :
                          answer == DHCP_ACK ? "dhcp-ack" : "dhcp-nak", NULL, 0);
            kind = 3;
        }
    }
    if (kind) { enqueue_reply(s, reply, reply_len); }
    return len;
}

static void peer_cleanup(NetClientState *nc)
{
    DglIsolatedPeer *s = ((PeerClient *)nc)->owner;
    timer_del(s->link_timer);
    timer_del(s->reply_timer);
    s->nc = NULL;
}

static NetClientInfo peer_info = {
    .type = NET_CLIENT_DRIVER_DGL_ISOLATED,
    .size = sizeof(PeerClient),
    .receive = peer_receive,
    .cleanup = peer_cleanup,
};

static void peer_reset(DeviceState *dev)
{
    DglIsolatedPeer *s = DGL_ISOLATED_PEER(dev);
    timer_del(s->link_timer); timer_del(s->reply_timer);
    s->echo = 0; s->head = s->count = 0; s->serial = 0; s->epoch++;
    s->link_timer_last = false;
    for (unsigned i = 0; i < s->nlinks; i++) { s->links[i].deadline = INT64_MAX; }
    if (!s->nc) { return; }
    qemu_purge_queued_packets(s->nc);
    if (s->nc->peer) { qemu_purge_queued_packets(s->nc->peer); }
    peer_trace(s, "reset", NULL, 0);
    peer_link(s, true);
}

static int peer_pre_save(void *opaque)
{
    DglIsolatedPeer *s = opaque;

    /* The pair's crossing queues stay intact on pause. Resume to let the
     * normal receive path consume any packet that is still crossing. */
    if (!s->nc || !s->nc->peer ||
        !qemu_net_queue_empty(s->nc->incoming_queue) ||
        !qemu_net_queue_empty(s->nc->peer->incoming_queue)) {
        error_report("isolated FEC snapshot requires empty crossing queues");
        return -EBUSY;
    }
    s->receive_disabled = s->nc->receive_disabled;
    s->fec_receive_disabled = s->nc->peer->receive_disabled;
    return 0;
}

static int peer_post_load(void *opaque, int version_id)
{
    DglIsolatedPeer *s = opaque;

    if (!s->nc || !s->nc->peer || s->head >= MAX_REPLIES ||
        s->count > MAX_REPLIES) {
        return -EINVAL;
    }
    for (unsigned i = 0; i < s->count; ++i) {
        PeerReply *reply = &s->replies[(s->head + i) % MAX_REPLIES];
        if (reply->len < 14 || reply->len > MAX_FRAME || reply->at < 0) {
            return -EINVAL;
        }
    }
    for (unsigned i = 0; i < s->nlinks; ++i) {
        if (s->links[i].deadline < 0) {
            return -EINVAL;
        }
    }

    /* FEC migration owns PHY state, including latched status and IRQs. */
    s->nc->link_down = s->nc->peer->link_down = !s->up;
    s->nc->receive_disabled = s->receive_disabled;
    s->nc->peer->receive_disabled = s->fec_receive_disabled;

    /* Preserve insertion order when both peer timers have the same deadline. */
    if (s->link_timer_last) {
        arm_replies(s);
        arm_links(s);
    } else {
        arm_links(s);
        arm_replies(s);
    }
    return 0;
}

static const VMStateDescription link_event_vmstate = {
    .name = "dgl-isolated-link-event",
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_INT64(deadline, LinkEvent),
        VMSTATE_END_OF_LIST()
    },
};

static const VMStateDescription reply_vmstate = {
    .name = "dgl-isolated-reply",
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT8_ARRAY(data, PeerReply, MAX_FRAME),
        VMSTATE_UINT16(len, PeerReply),
        VMSTATE_INT64(at, PeerReply),
        VMSTATE_END_OF_LIST()
    },
};

static const VMStateDescription peer_vmstate = {
    .name = TYPE_DGL_ISOLATED_PEER,
    .version_id = 1,
    .minimum_version_id = 1,
    .pre_save = peer_pre_save,
    .post_load = peer_post_load,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32(echo, DglIsolatedPeer),
        VMSTATE_UINT64(epoch, DglIsolatedPeer),
        VMSTATE_UINT64(serial, DglIsolatedPeer),
        VMSTATE_BOOL(up, DglIsolatedPeer),
        VMSTATE_UINT32(head, DglIsolatedPeer),
        VMSTATE_UINT32(count, DglIsolatedPeer),
        VMSTATE_BOOL(link_timer_last, DglIsolatedPeer),
        VMSTATE_BOOL(receive_disabled, DglIsolatedPeer),
        VMSTATE_BOOL(fec_receive_disabled, DglIsolatedPeer),
        VMSTATE_STRUCT_ARRAY(links, DglIsolatedPeer, MAX_SCRIPT, 1,
                             link_event_vmstate, LinkEvent),
        VMSTATE_STRUCT_ARRAY(replies, DglIsolatedPeer, MAX_REPLIES, 1,
                             reply_vmstate, PeerReply),
        VMSTATE_END_OF_LIST()
    },
};

static void peer_init(Object *obj)
{
    DglIsolatedPeer *s = DGL_ISOLATED_PEER(obj);
    s->link_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, link_tick, s);
    s->reply_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, reply_tick, s);
}

static void peer_finalize(Object *obj)
{
    DglIsolatedPeer *s = DGL_ISOLATED_PEER(obj);
    qemu_unregister_resettable(obj);
    if (s->nc) { qemu_del_net_client(s->nc); }
    timer_free(s->link_timer); timer_free(s->reply_timer);
    g_free(s->endpoint);
}

static void peer_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    dc->desc = "Isolated in-process ARP/ICMP/DHCP scripted peer";
    dc->user_creatable = false;
    dc->vmsd = &peer_vmstate;
    device_class_set_legacy_reset(dc, peer_reset);
}

static const TypeInfo peer_type = {
    .name = TYPE_DGL_ISOLATED_PEER, .parent = TYPE_DEVICE,
    .instance_size = sizeof(DglIsolatedPeer), .instance_init = peer_init,
    .instance_finalize = peer_finalize, .class_init = peer_class_init,
};
static void register_peer(void) { type_register_static(&peer_type); }
type_init(register_peer)

static void parse_address(const char *text, uint8_t *out, unsigned n, char sep, unsigned base)
{
    g_auto(GStrv) words = g_strsplit(text, sep == ':' ? ":" : ".", -1);
    if (g_strv_length(words) != n) { dgl_desc_fail("invalid isolated network address"); }
    for (unsigned i = 0; i < n; i++) {
        char *end;
        for (const char *c = words[i]; *c; c++) {
            if (!(base == 16 ? g_ascii_isxdigit(*c) : g_ascii_isdigit(*c))) {
                dgl_desc_fail("invalid isolated network address");
            }
        }
        unsigned long v = strtoul(words[i], &end, base);
        if (!*words[i] || *end || v > 255 || (sep == ':' && strlen(words[i]) != 2)) {
            dgl_desc_fail("invalid isolated network address");
        }
        out[i] = v;
    }
}

/* The optional DHCP lease: its time and the operator's extra options, encoded
 * for the reply. Codes the responder sets itself are refused. */
static void parse_dhcp(DglIsolatedPeer *s, QDict *cfg)
{
    static const uint8_t own[] = { 0, 1, 50, 51, 52, 53, 54, 55, 57, 58, 59, 61, 255 };
    const QListEntry *e;
    s->dhcp = true;
    s->lease.lease_s = dgl_desc_u32(cfg, "lease_s", "network.dhcp");
    if (s->lease.lease_s < 60 || s->lease.lease_s > 604800) {
        dgl_desc_fail("isolated network DHCP lease must be 60 s to 7 days");
    }
    QList *options = dgl_desc_list(cfg, "options", "network.dhcp");
    QLIST_FOREACH_ENTRY(options, e) {
        QDict *d = dgl_desc_entry(e, "network.dhcp.options");
        uint32_t code = dgl_desc_u32(d, "code", "network.dhcp.option");
        const char *hex = dgl_desc_str(d, "hex", "network.dhcp.option");
        size_t n = strlen(hex) / 2;
        if (code > 254 || memchr(own, code, sizeof(own)) || !n || n > 253 || strlen(hex) % 2) {
            dgl_desc_fail("invalid isolated network DHCP option");
        }
        for (size_t i = 0; i < s->lease.extra_len; i += 2 + s->lease.extra[i + 1]) {
            if (s->lease.extra[i] == code) { dgl_desc_fail("duplicate isolated network DHCP option"); }
        }
        if (s->lease.extra_len + 2 + n > DHCP_MAX_EXTRA) {
            dgl_desc_fail("isolated network DHCP options exceed 255 bytes");
        }
        uint8_t *out = s->lease.extra + s->lease.extra_len;
        out[0] = code; out[1] = n;
        for (size_t i = 0; i < n; i++) {
            if (!g_ascii_isxdigit(hex[2 * i]) || !g_ascii_isxdigit(hex[2 * i + 1])) {
                dgl_desc_fail("invalid isolated network DHCP option");
            }
            out[2 + i] = g_ascii_xdigit_value(hex[2 * i]) * 16 + g_ascii_xdigit_value(hex[2 * i + 1]);
        }
        s->lease.extra_len += 2 + n;
    }
}

NetClientState *dgl_isolated_peer_create(Object *parent, QDict *cfg, const char *node)
{
    DeviceState *dev = qdev_new(TYPE_DGL_ISOLATED_PEER);
    DglIsolatedPeer *s = DGL_ISOLATED_PEER(dev);
    if (strcmp(dgl_desc_str(cfg, "endpoint", "network"), "fec")) {
        dgl_desc_fail("unsupported isolated network endpoint");
    }
    s->endpoint = g_strdup_printf("%s.fec", node);
    parse_address(dgl_desc_str(cfg, "mac", "network"), s->guest_mac, 6, ':', 16);
    parse_address(dgl_desc_str(cfg, "peer_mac", "network"), s->mac, 6, ':', 16);
    parse_address(dgl_desc_str(cfg, "guest_ip", "network"), s->guest_ip, 4, '.', 10);
    parse_address(dgl_desc_str(cfg, "peer_ip", "network"), s->ip, 4, '.', 10);
    const uint8_t zero[6] = { 0 };
    if ((s->mac[0] & 1) || (s->guest_mac[0] & 1) || !memcmp(s->mac, zero, 6) ||
        !memcmp(s->guest_mac, zero, 6) || !memcmp(s->mac, s->guest_mac, 6) ||
        memcmp(s->ip, s->guest_ip, 3) || !memcmp(s->ip, s->guest_ip, 4) ||
        !s->ip[0] || s->ip[0] == 127 || s->ip[0] >= 224 || !s->ip[3] ||
        s->ip[3] == 255 || !s->guest_ip[3] || s->guest_ip[3] == 255) {
        dgl_desc_fail("invalid isolated network identities");
    }
    const QListEntry *e;
    QList *drops = dgl_desc_list(cfg, "drop_echo", "network");
    QList *links = dgl_desc_list(cfg, "links", "network");
    if (qlist_size(drops) > MAX_SCRIPT || qlist_size(links) > MAX_SCRIPT) {
        dgl_desc_fail("isolated network scripts are limited to 16 entries");
    }
    QLIST_FOREACH_ENTRY(drops, e) {
        QNum *num = qobject_to(QNum, qlist_entry_obj(e));
        uint64_t n;
        if (!num || !qnum_get_try_uint(num, &n) || !n || n > UINT32_MAX ||
            (s->ndrops && n <= s->drops[s->ndrops - 1])) {
            dgl_desc_fail("invalid isolated network drop ordinal");
        }
        s->drops[s->ndrops++] = n;
    }
    QLIST_FOREACH_ENTRY(links, e) {
        QDict *d = dgl_desc_entry(e, "network.links");
        LinkEvent *l = &s->links[s->nlinks];
        l->echo = dgl_desc_u32(d, "after_echo", "network.link");
        l->delay = dgl_desc_u64(d, "delay_ns", "network.link");
        l->up = dgl_desc_bool(d, "up", "network.link");
        l->deadline = INT64_MAX;
        if (!l->echo || l->delay > 60 * NANOSECONDS_PER_SECOND ||
            (s->nlinks && (l->echo < l[-1].echo ||
             (l->echo == l[-1].echo && l->delay <= l[-1].delay)))) {
            dgl_desc_fail("invalid isolated network link schedule");
        }
        s->nlinks++;
    }
    if (qdict_haskey(cfg, "dhcp")) { parse_dhcp(s, dgl_desc_dict(cfg, "dhcp", "network")); }
    s->nc = qemu_new_net_client(&peer_info, NULL, TYPE_DGL_ISOLATED_PEER, s->endpoint);
    ((PeerClient *)s->nc)->owner = s;
    object_property_add_child(parent, "isolated-fec", OBJECT(dev));
    qdev_realize_and_unref(dev, NULL, &error_fatal);
    /* A busless backend is outside the system bus reset tree. */
    qemu_register_resettable(OBJECT(dev));
    return s->nc;
}
