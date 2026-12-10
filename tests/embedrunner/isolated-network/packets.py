#!/usr/bin/env python3
"""Exercise the production wire parser with independent packets and corruptions."""
import ctypes
from pathlib import Path
import struct
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[3]
G = bytes.fromhex('020000000002')
P = bytes.fromhex('020000000001')
GI = bytes([192, 0, 2, 2])
PI = bytes([192, 0, 2, 1])


def checksum(data):
    data += bytes(len(data) % 2)
    total = sum(struct.unpack('>' + 'H' * (len(data) // 2), data))
    while total >> 16:
        total = (total & 65535) + (total >> 16)
    return total ^ 65535


def echo(payload=b'odd payload', flags=0x4000, ttl=64, protocol=1):
    icmp = struct.pack('>BBHHH', 8, 0, 0, 0x1234, 7) + payload
    icmp = icmp[:2] + struct.pack('>H', checksum(icmp)) + icmp[4:]
    ip = struct.pack('>BBHHHBB', 0x45, 0, 20 + len(icmp), 42, flags, ttl, protocol) + b'\0\0' + GI + PI
    ip = ip[:10] + struct.pack('>H', checksum(ip)) + ip[12:]
    return P + G + b'\x08\x00' + ip + icmp


with tempfile.TemporaryDirectory() as tmp:
    source = Path(tmp) / 'test.c'
    source.write_text('#include "dgl-isolated-packet.h"\nint parse(const unsigned char *p, size_t n, const unsigned char *g, const unsigned char *m, const unsigned char *gi, const unsigned char *mi, unsigned char *r, size_t *rn) { return isolated_packet(p,n,g,m,gi,mi,r,rn); }\n')
    lib = Path(tmp) / 'test.so'
    subprocess.run(['cc', '-std=c11', '-Wall', '-Wextra', '-Werror', '-shared', '-fPIC', '-I', str(ROOT / 'hw/embedrunner'), str(source), '-o', str(lib)], check=True)
    parser = ctypes.CDLL(str(lib)).parse
    parser.argtypes = [ctypes.c_char_p, ctypes.c_size_t] + [ctypes.c_char_p] * 5 + [ctypes.POINTER(ctypes.c_size_t)]
    parser.restype = ctypes.c_int

    def parse(packet):
        out = ctypes.create_string_buffer(1514)
        length = ctypes.c_size_t()
        kind = parser(packet, len(packet), G, P, GI, PI, out, ctypes.byref(length))
        return kind, out.raw[:length.value]

    arp = b'\xff' * 6 + G + bytes.fromhex('08060001080006040001') + G + GI + bytes(6) + PI
    kind, reply = parse(arp)
    assert kind == 1 and len(reply) == 60
    assert reply[:14] == G + P + b'\x08\x06'
    assert reply[20:42] == b'\0\2' + P + PI + G + GI
    for payload in [b'', b'odd payload', bytes(range(256)) * 5, bytes(1472)]:
        packet = echo(payload)
        kind, reply = parse(packet)
        assert kind == 2 and reply[:14] == G + P + b'\x08\x00'
        assert reply[26:34] == PI + GI and reply[34] == 0
        assert reply[38:42 + len(payload)] == packet[38:]
        assert checksum(reply[14:34]) == checksum(reply[34:42 + len(payload)]) == 0
        for length in range(len(packet)):
            assert parse(packet[:length])[0] == 0
    for length in range(len(arp)):
        assert parse(arp[:length])[0] == 0
    packet = echo()
    for offset in [0, 6, 12, 14, 16, 22, 23, 24, 26, 30, 34, 35, 36, 42]:
        broken = bytearray(packet); broken[offset] ^= 1
        assert parse(bytes(broken))[0] == 0, offset
    for flags in [1, 0x2000, 0x8000, 0x6000]:
        assert parse(echo(flags=flags))[0] == 0
    assert parse(echo(ttl=0))[0] == 0
    assert parse(echo(protocol=17))[0] == 0
    assert parse(echo(bytes(1473)))[0] == 0
    for offset in [0, 6, 12, 14, 16, 18, 19, 20, 22, 28, 38]:
        broken = bytearray(arp); broken[offset] ^= 1
        assert parse(bytes(broken))[0] == 0, offset
print('PASS: ARP, ICMP checksums/payloads, every truncation, MTU boundary, identity/protocol/fragment rejection')
