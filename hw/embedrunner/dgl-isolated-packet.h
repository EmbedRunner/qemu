/* RFC 826/791/792 bounded wire parser. SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef DGL_ISOLATED_PACKET_H
#define DGL_ISOLATED_PACKET_H
#include <stdint.h>
#include <stddef.h>
#include <string.h>
#define MAX_FRAME 1514
static uint16_t packet_u16(const uint8_t *p) { return ((uint16_t)p[0] << 8) | p[1]; }
static void packet_put16(uint8_t *p, uint16_t v) { p[0] = v >> 8; p[1] = v; }
static uint16_t checksum(const uint8_t *p, size_t n)
{
    uint32_t sum = 0;
    while (n >= 2) { sum += packet_u16(p); p += 2; n -= 2; }
    if (n) { sum += *p << 8; }
    while (sum >> 16) { sum = (sum & 0xffff) + (sum >> 16); }
    return ~sum;
}

/* Return 0 for ignored/invalid, 1 for ARP, 2 for a valid echo request. */
static int isolated_packet(const uint8_t *p, size_t len,
                           const uint8_t *guest_mac, const uint8_t *mac,
                           const uint8_t *guest_ip, const uint8_t *ip,
                           uint8_t reply[MAX_FRAME], size_t *reply_len)
{
    const uint8_t broadcast[6] = { 255, 255, 255, 255, 255, 255 };
    if (len < 14 || len > MAX_FRAME) { return 0; }
    if (memcmp(p + 6, guest_mac, 6)) { return 0; }
    if (packet_u16(p + 12) == 0x806) {
        if (len < 42 || (memcmp(p, mac, 6) && memcmp(p, broadcast, 6)) ||
            packet_u16(p + 14) != 1 || packet_u16(p + 16) != 0x800 ||
            p[18] != 6 || p[19] != 4 || packet_u16(p + 20) != 1 ||
            memcmp(p + 22, guest_mac, 6) || memcmp(p + 28, guest_ip, 4) ||
            memcmp(p + 38, ip, 4)) { return 0; }
        memset(reply, 0, 60);
        memcpy(reply, guest_mac, 6); memcpy(reply + 6, mac, 6);
        packet_put16(reply + 12, 0x806); packet_put16(reply + 14, 1);
        packet_put16(reply + 16, 0x800); reply[18] = 6; reply[19] = 4;
        packet_put16(reply + 20, 2);
        memcpy(reply + 22, mac, 6); memcpy(reply + 28, ip, 4);
        memcpy(reply + 32, guest_mac, 6); memcpy(reply + 38, guest_ip, 4);
        *reply_len = 60;
        return 1;
    } else if (packet_u16(p + 12) == 0x800 && len >= 42 && !memcmp(p, mac, 6)) {
        size_t iplen = packet_u16(p + 16);
        if (p[14] != 0x45 || iplen < 28 || iplen > len - 14 ||
            (packet_u16(p + 20) & 0xbfff) || !p[22] || p[23] != 1 ||
            checksum(p + 14, 20) || checksum(p + 34, iplen - 20) ||
            memcmp(p + 26, guest_ip, 4) || memcmp(p + 30, ip, 4) ||
            p[34] != 8 || p[35] != 0) { return 0; }
        size_t outlen = (iplen + 14 < 60 ? 60 : iplen + 14);
        memset(reply, 0, outlen); memcpy(reply, p, iplen + 14);
        memcpy(reply, guest_mac, 6); memcpy(reply + 6, mac, 6);
        memcpy(reply + 26, ip, 4); memcpy(reply + 30, guest_ip, 4);
        reply[22] = 64; packet_put16(reply + 24, 0);
        packet_put16(reply + 24, checksum(reply + 14, 20));
        reply[34] = 0; packet_put16(reply + 36, 0);
        packet_put16(reply + 36, checksum(reply + 34, iplen - 20));
        *reply_len = outlen;
        return 2;
    }
    return 0;
}


#endif
