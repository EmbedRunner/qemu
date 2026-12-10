/* RFC 2131/2132 fixed-lease DHCP responder for the isolated peer.
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * Owner exception to D-100 (D-123): this protocol behaviour moves to the native
 * endpoint with DGL-158. The responder serves one lease, the declared guest
 * address, to the declared guest MAC only. It keeps no state: every DISCOVER is
 * offered the address, a REQUEST for it is acknowledged and a REQUEST for any
 * other address is refused.
 */
#ifndef DGL_ISOLATED_DHCP_H
#define DGL_ISOLATED_DHCP_H
#include "dgl-isolated-packet.h"

#define DHCP_MAX_EXTRA 255  /* encoded bytes of operator-supplied options */

/* What the responder hands out besides the address. */
typedef struct DhcpLease {
    uint32_t lease_s;
    /* Operator options, already encoded as code/length/value triples. */
    uint8_t extra[DHCP_MAX_EXTRA];
    size_t extra_len;
} DhcpLease;

enum { DHCP_IGNORED = 0, DHCP_OFFER = 2, DHCP_ACK = 5, DHCP_NAK = 6 };

/* Offsets: Ethernet 14, IPv4 20 (no options), UDP 8, then BOOTP. */
#define DHCP_IP 14
#define DHCP_UDP 34
#define DHCP_BOOTP 42
#define DHCP_OPTIONS (DHCP_BOOTP + 240)

static void dhcp_put32(uint8_t *p, uint32_t v)
{
    p[0] = v >> 24; p[1] = v >> 16; p[2] = v >> 8; p[3] = v;
}

/* The folded one's-complement sum of the IPv4 pseudo-header and `udp` (`n`
 * bytes). A datagram whose checksum field is right sums to 0xffff. */
static uint16_t dhcp_udp_sum(const uint8_t *ip, const uint8_t *udp, size_t n)
{
    uint8_t pseudo[12];
    memcpy(pseudo, ip + 12, 8);
    pseudo[8] = 0; pseudo[9] = 17; packet_put16(pseudo + 10, n);
    uint32_t sum = (uint16_t)~checksum(pseudo, 12) + (uint32_t)(uint16_t)~checksum(udp, n);
    while (sum >> 16) { sum = (sum & 0xffff) + (sum >> 16); }
    return sum;
}

/* The checksum field for `udp`, whose field is zero; 0 is sent as 0xffff. */
static uint16_t dhcp_udp_checksum(const uint8_t *ip, const uint8_t *udp, size_t n)
{
    uint16_t out = ~dhcp_udp_sum(ip, udp, n);
    return out ? out : 0xffff;
}

/* Whether `opts` (`n` bytes) is a well-formed option area: pads and
 * code/length/value triples that stay inside it, closed by the end option. */
static int dhcp_options_ok(const uint8_t *opts, size_t n)
{
    size_t i = 0;
    while (i < n) {
        if (opts[i] == 255) { return 1; }
        if (opts[i] == 0) { i++; continue; }
        if (i + 2 > n || i + 2 + opts[i + 1] > n) { return 0; }
        i += 2 + opts[i + 1];
    }
    return 0;
}

/* Option `code` in the well-formed area `opts`: its value and length, or NULL. */
static const uint8_t *dhcp_option(const uint8_t *opts, uint8_t code, size_t *len)
{
    for (size_t i = 0; opts[i] != 255; i += opts[i] ? 2 + opts[i + 1] : 1) {
        if (opts[i] && opts[i] == code) { *len = opts[i + 1]; return opts + i + 2; }
    }
    return NULL;
}

/* Answer a client frame `p` from `guest_mac` addressed to this server. Return
 * DHCP_IGNORED, or the reply's message type with the frame in `reply`. */
static int isolated_dhcp(const uint8_t *p, size_t len,
                         const uint8_t *guest_mac, const uint8_t *mac,
                         const uint8_t *guest_ip, const uint8_t *ip,
                         const DhcpLease *lease,
                         uint8_t reply[MAX_FRAME], size_t *reply_len)
{
    static const uint8_t broadcast[6] = { 255, 255, 255, 255, 255, 255 };
    static const uint8_t any[4] = { 0, 0, 0, 0 };
    static const uint8_t cookie[4] = { 99, 130, 83, 99 };
    if (len < DHCP_OPTIONS + 4 || len > MAX_FRAME) { return DHCP_IGNORED; }
    if (memcmp(p + 6, guest_mac, 6) || (memcmp(p, mac, 6) && memcmp(p, broadcast, 6)) ||
        packet_u16(p + 12) != 0x800) { return DHCP_IGNORED; }
    /* IPv4 without options or fragments, to this server or the broadcast. */
    size_t iplen = packet_u16(p + DHCP_IP + 2);
    if (p[DHCP_IP] != 0x45 || iplen < 20 + 8 + 240 + 4 || iplen > len - 14 ||
        (packet_u16(p + DHCP_IP + 6) & 0xbfff) || !p[DHCP_IP + 8] || p[DHCP_IP + 9] != 17 ||
        checksum(p + DHCP_IP, 20) ||
        (memcmp(p + DHCP_IP + 12, any, 4) && memcmp(p + DHCP_IP + 12, guest_ip, 4)) ||
        (memcmp(p + DHCP_IP + 16, broadcast, 4) && memcmp(p + DHCP_IP + 16, ip, 4))) {
        return DHCP_IGNORED;
    }
    /* UDP from the client port to the server port; a zero checksum is "none". */
    size_t udplen = packet_u16(p + DHCP_UDP + 4);
    if (packet_u16(p + DHCP_UDP) != 68 || packet_u16(p + DHCP_UDP + 2) != 67 ||
        udplen != iplen - 20 ||
        (packet_u16(p + DHCP_UDP + 6) &&
         dhcp_udp_sum(p + DHCP_IP, p + DHCP_UDP, udplen) != 0xffff)) {
        return DHCP_IGNORED;
    }
    const uint8_t *b = p + DHCP_BOOTP;
    if (b[0] != 1 || b[1] != 1 || b[2] != 6 || memcmp(b + 28, guest_mac, 6) ||
        memcmp(b + 236, cookie, 4)) { return DHCP_IGNORED; }
    size_t optlen = udplen - 8 - 240;
    if (!dhcp_options_ok(b + 240, optlen)) { return DHCP_IGNORED; }
    size_t n = 0;
    const uint8_t *type = dhcp_option(b + 240, 53, &n);
    if (!type || n != 1) { return DHCP_IGNORED; }
    int answer;
    if (*type == 1) {
        answer = DHCP_OFFER;
    } else if (*type == 3) {
        /* A client that chose another server's offer is not ours to answer. */
        const uint8_t *server = dhcp_option(b + 240, 54, &n);
        if (server && (n != 4 || memcmp(server, ip, 4))) { return DHCP_IGNORED; }
        const uint8_t *wanted = dhcp_option(b + 240, 50, &n);
        if (wanted && n != 4) { return DHCP_IGNORED; }
        if (!wanted) { wanted = b + 12; } /* renewing: ciaddr */
        answer = memcmp(wanted, guest_ip, 4) ? DHCP_NAK : DHCP_ACK;
    } else {
        return DHCP_IGNORED; /* DECLINE, RELEASE, INFORM and replies */
    }

    /* Where the reply goes (RFC 2131 4.1): a NAK is broadcast; a renewing
     * client (ciaddr set) gets it unicast; otherwise the broadcast flag decides. */
    int renewing = memcmp(b + 12, any, 4) != 0;
    int bcast = answer == DHCP_NAK || (!renewing && (b[10] & 0x80));
    uint8_t *o = reply + DHCP_OPTIONS;
    size_t used = 0;
    memset(reply, 0, MAX_FRAME);
    memcpy(reply, bcast ? broadcast : guest_mac, 6);
    memcpy(reply + 6, mac, 6);
    packet_put16(reply + 12, 0x800);
    uint8_t *r = reply + DHCP_BOOTP;
    r[0] = 2; r[1] = 1; r[2] = 6;
    memcpy(r + 4, b + 4, 4);           /* xid */
    memcpy(r + 10, b + 10, 2);         /* flags */
    if (answer == DHCP_ACK) { memcpy(r + 12, b + 12, 4); }  /* ciaddr */
    if (answer != DHCP_NAK) { memcpy(r + 16, guest_ip, 4); } /* yiaddr */
    memcpy(r + 24, b + 24, 4);         /* giaddr */
    memcpy(r + 28, b + 28, 16);        /* chaddr */
    memcpy(r + 236, cookie, 4);
    o[used++] = 53; o[used++] = 1; o[used++] = answer;
    o[used++] = 54; o[used++] = 4; memcpy(o + used, ip, 4); used += 4;
    if (answer != DHCP_NAK) {
        uint32_t t = lease->lease_s;
        o[used++] = 51; o[used++] = 4; dhcp_put32(o + used, t); used += 4;
        o[used++] = 58; o[used++] = 4; dhcp_put32(o + used, t / 2); used += 4;
        o[used++] = 59; o[used++] = 4; dhcp_put32(o + used, t * 7 / 8); used += 4;
        o[used++] = 1; o[used++] = 4; dhcp_put32(o + used, 0xffffff00); used += 4;
        memcpy(o + used, lease->extra, lease->extra_len); used += lease->extra_len;
    }
    o[used++] = 255;
    if (used < 60) { used = 60; } /* BOOTP's 300-byte minimum message */
    size_t udp = 8 + 240 + used;
    uint8_t *h = reply + DHCP_IP;
    h[0] = 0x45; packet_put16(h + 2, 20 + udp); h[8] = 64; h[9] = 17;
    memcpy(h + 12, ip, 4);
    memcpy(h + 16, bcast ? broadcast : (renewing ? b + 12 : guest_ip), 4);
    packet_put16(h + 10, checksum(h, 20));
    uint8_t *u = reply + DHCP_UDP;
    packet_put16(u, 67); packet_put16(u + 2, 68); packet_put16(u + 4, udp);
    packet_put16(u + 6, dhcp_udp_checksum(h, u, udp));
    *reply_len = 14 + 20 + udp;
    return answer;
}
#endif
