#!/usr/bin/env python3
"""Exercise the fixed-lease DHCP responder with independent packets and corruptions."""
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
ANY = bytes(4)
BCAST_IP = b'\xff' * 4
BCAST = b'\xff' * 6
COOKIE = bytes([99, 130, 83, 99])
EXTRA = bytes([214, 3, 0xc0, 0xff, 0xee])
OFFER, ACK, NAK = 2, 5, 6


def fold(data):
    data += bytes(len(data) % 2)
    total = sum(struct.unpack('>' + 'H' * (len(data) // 2), data))
    while total >> 16:
        total = (total & 65535) + (total >> 16)
    return total


def options(*items, end=True):
    out = b''.join(bytes([code, len(value)]) + value for code, value in items)
    return out + (b'\xff' if end else b'')


def client(msg, opts=None, src=ANY, dst=BCAST_IP, mac_dst=BCAST, ciaddr=ANY,
           flags=0, chaddr=G, udp_sum=True, op=1):
    if opts is None:
        opts = options((53, bytes([msg])))
    bootp = struct.pack('>BBBBIHH', op, 1, 6, 0, 0x12345678, 3, flags) + ciaddr + ANY * 3
    bootp += chaddr + bytes(10) + bytes(64 + 128) + COOKIE + opts
    bootp += bytes(max(0, 300 - len(bootp)))
    udp = struct.pack('>HHHH', 68, 67, 8 + len(bootp), 0) + bootp
    if udp_sum:
        pseudo = src + dst + struct.pack('>BBH', 0, 17, len(udp))
        value = 65535 - fold(pseudo + udp) or 65535
        udp = udp[:6] + struct.pack('>H', value) + udp[8:]
    ip = struct.pack('>BBHHHBB', 0x45, 0, 20 + len(udp), 1, 0, 64, 17) + b'\0\0' + src + dst
    ip = ip[:10] + struct.pack('>H', 65535 - fold(ip)) + ip[12:]
    return mac_dst + G + b'\x08\x00' + ip + udp


def reply_options(frame):
    opts, i, found = frame[42 + 240:], 0, {}
    while opts[i] != 255:
        found[opts[i]] = opts[i + 2:i + 2 + opts[i + 1]]
        i += 2 + opts[i + 1]
    return found


class Lease(ctypes.Structure):
    _fields_ = [('lease_s', ctypes.c_uint32), ('extra', ctypes.c_uint8 * 255),
                ('extra_len', ctypes.c_size_t)]


with tempfile.TemporaryDirectory() as tmp:
    source = Path(tmp) / 'test.c'
    source.write_text('#include "dgl-isolated-dhcp.h"\nint dhcp(const unsigned char *p, size_t n, const unsigned char *g, const unsigned char *m, const unsigned char *gi, const unsigned char *mi, const DhcpLease *l, unsigned char *r, size_t *rn) { return isolated_dhcp(p,n,g,m,gi,mi,l,r,rn); }\n')
    lib = Path(tmp) / 'test.so'
    subprocess.run(['cc', '-std=c11', '-Wall', '-Wextra', '-Werror', '-Wno-unused-function',
                    '-shared', '-fPIC', '-I', str(ROOT / 'hw/embedrunner'), str(source),
                    '-o', str(lib)], check=True)
    responder = ctypes.CDLL(str(lib)).dhcp
    responder.argtypes = [ctypes.c_char_p, ctypes.c_size_t] + [ctypes.c_char_p] * 4 + \
        [ctypes.POINTER(Lease), ctypes.c_char_p, ctypes.POINTER(ctypes.c_size_t)]
    responder.restype = ctypes.c_int
    lease = Lease(3600)
    lease.extra[:len(EXTRA)] = list(EXTRA)
    lease.extra_len = len(EXTRA)

    def answer(packet):
        out = ctypes.create_string_buffer(1514)
        length = ctypes.c_size_t()
        kind = responder(packet, len(packet), G, P, GI, PI, ctypes.byref(lease), out,
                         ctypes.byref(length))
        return kind, out.raw[:length.value]

    def check(frame, kind, mac_dst, ip_dst):
        assert frame[:14] == mac_dst + P + b'\x08\x00'
        assert frame[14] == 0x45 and frame[23] == 17 and fold(frame[14:34]) == 65535
        assert frame[26:30] == PI and frame[30:34] == ip_dst
        udp = frame[34:]
        assert struct.unpack('>HHH', udp[:6]) == (67, 68, len(udp))
        assert fold(frame[26:34] + struct.pack('>BBH', 0, 17, len(udp)) + udp) == 65535
        assert len(udp) - 8 >= 300
        b = frame[42:]
        assert b[:3] == bytes([2, 1, 6]) and b[4:8] == bytes.fromhex('12345678')
        assert b[28:34] == G and b[236:240] == COOKIE
        found = reply_options(frame)
        assert found[53] == bytes([kind]) and found[54] == PI
        if kind == NAK:
            assert b[16:20] == ANY and 51 not in found and 214 not in found
        else:
            assert b[16:20] == GI
            assert found[51] == struct.pack('>I', 3600)
            assert found[58] == struct.pack('>I', 1800) and found[59] == struct.pack('>I', 3150)
            assert found[1] == bytes([255, 255, 255, 0]) and found[214] == EXTRA[2:]
        return b

    # Selecting: DISCOVER, then REQUEST for the offered address with our server id.
    kind, frame = answer(client(1))
    assert kind == OFFER
    check(frame, OFFER, G, GI)
    kind, frame = answer(client(1, flags=0x8000))
    assert kind == OFFER
    check(frame, OFFER, BCAST, BCAST_IP)
    selecting = client(3, options((53, b'\x03'), (50, GI), (54, PI)))
    kind, frame = answer(selecting)
    assert kind == ACK
    assert check(frame, ACK, G, GI)[12:16] == ANY
    # Init-reboot asks for its old address without a server id.
    assert answer(client(3, options((53, b'\x03'), (50, GI))))[0] == ACK
    # Renewing: unicast from the leased address, ciaddr set, no requested address.
    renew = client(3, src=GI, dst=PI, mac_dst=P, ciaddr=GI)
    kind, frame = answer(renew)
    assert kind == ACK
    assert check(frame, ACK, G, GI)[12:16] == GI
    # Without a UDP checksum (field zero) the request is still valid.
    assert answer(client(1, udp_sum=False))[0] == OFFER
    # Another address is refused, broadcast.
    kind, frame = answer(client(3, options((53, b'\x03'), (50, bytes([192, 0, 2, 9])))))
    assert kind == NAK
    check(frame, NAK, BCAST, BCAST_IP)
    kind, frame = answer(client(3, src=GI, dst=PI, mac_dst=P, ciaddr=bytes([192, 0, 2, 9])))
    assert kind == NAK
    check(frame, NAK, BCAST, BCAST_IP)
    # Rebinding: broadcast from the leased address; the reply is still unicast,
    # even with the broadcast flag set.
    for flags in [0, 0x8000]:
        kind, frame = answer(client(3, src=GI, ciaddr=GI, flags=flags))
        assert kind == ACK
        check(frame, ACK, G, GI)
    # A requested address of the wrong length is not a request we can answer.
    assert answer(client(3, options((53, b'\x03'), (50, GI[:3]))))[0] == 0
    # Not ours: another server chosen, other message types, another client.
    assert answer(client(3, options((53, b'\x03'), (50, GI), (54, bytes([192, 0, 2, 7])))))[0] == 0
    for msg in [2, 4, 5, 6, 7, 8]:
        assert answer(client(msg))[0] == 0, msg
    assert answer(client(1, chaddr=bytes.fromhex('020000000003')))[0] == 0
    assert answer(client(1, op=2))[0] == 0
    assert answer(client(1, mac_dst=bytes.fromhex('020000000009')))[0] == 0
    assert answer(client(1, dst=bytes([192, 0, 2, 7])))[0] == 0
    assert answer(client(1, src=bytes([192, 0, 2, 7])))[0] == 0
    # Malformed options: no message type, a length running past the end, no end.
    assert answer(client(1, options((12, b'host'))))[0] == 0
    assert answer(client(1, options((53, b'\x01\x01'))))[0] == 0
    assert answer(client(1, options((53, b'\x01'), end=False) + bytes([12, 200])))[0] == 0
    assert answer(client(1, options((53, b'\x01'), (12, b'host'), end=False)))[0] == 0
    # T2 is 7/8 of a lease that is not a multiple of 8.
    lease.lease_s = 100
    found = reply_options(answer(client(1))[1])
    assert found[51] == struct.pack('>I', 100) and found[58] == struct.pack('>I', 50)
    assert found[59] == struct.pack('>I', 87)
    # The largest extra area (one 253-byte option) still fits the classic
    # 576-byte DHCP datagram.
    big = bytes([224, 253]) + bytes(range(253))
    lease.extra[:len(big)] = list(big)
    lease.extra_len = len(big)
    kind, frame = answer(client(1))
    assert kind == OFFER and reply_options(frame)[224] == bytes(range(253))
    assert len(frame) - 14 <= 576, len(frame)
    lease.lease_s = 3600
    lease.extra[:len(EXTRA)] = list(EXTRA)
    lease.extra_len = len(EXTRA)
    # Every truncation, and single-bit corruption of every checked field.
    packet = client(1)
    for length in range(len(packet)):
        assert answer(packet[:length])[0] == 0, length
    for offset in [6, 12, 13, 14, 16, 20, 23, 24, 26, 30, 34, 36, 38, 40, 42, 43, 44, 70,
                   42 + 236, 42 + 240, 42 + 242]:
        broken = bytearray(packet)
        broken[offset] ^= 1
        assert answer(bytes(broken))[0] == 0, offset
print('PASS: DHCP offer/ack/nak, broadcast and unicast replies, renewals, server choice, '
      'checksums, malformed options, every truncation and checked-field corruption')
