#!/usr/bin/env python3
"""Exercise real GPIO/FlexCAN MMIO and both sides of the isolated supply gate."""
import contextlib
import os
from pathlib import Path
import runpy
import struct
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[3]
Engine = runpy.run_path(str(ROOT / 'tests/embedrunner/imx6-src/timer-migration.py'))['Engine']
GPIO, CAN = 0x020b0000, 0x02094000
MASK = 1 << 31


def get(e, prop, path='/machine/gpio-board'):
    return e.qmp('qom-get', {'path': path, 'property': prop})


def inject(e):
    e.qmp('qom-set', {'path': '/machine/can-peer', 'property': 'inject',
                       'value': '00000123#1020304050607080'})


def setup(e, loopback=False):
    e.write(CAN, 0xd890000f)
    e.write(CAN, 0x5980000f)
    e.write(CAN, 0x5b80000f)
    e.write(CAN + 0x10, 0)  # configure while frozen
    e.write(CAN + 4, (1 << 12) if loopback else 0)
    e.write(CAN, 0x4980000f if loopback else 0x4982000f)
    for i in range(16):
        e.write(CAN + 0x80 + i * 16, 0)
    arm_rx(e)


def arm_rx(e):
    e.read(CAN + 8)  # unlock receive mailbox
    e.write(CAN + 0x30, 0xffffffff)
    e.write(CAN + 0x84, 0)
    e.write(CAN + 0x80, 0x04000000)


def tx(e):
    e.write(CAN + 0x90, 0x08000000)
    e.write(CAN + 0x94, 0x321 << 18)
    e.write(CAN + 0x98, 0x12345678)
    e.write(CAN + 0x9c, 0x90abcdef)
    e.write(CAN + 0x90, 0x0c080000)


def exchange(e, on):
    before = get(e, 'received', '/machine/can-peer')
    tx(e)
    assert get(e, 'received', '/machine/can-peer') == before + int(on)
    if on:
        assert get(e, 'last', '/machine/can-peer') == '00000321#1234567890abcdef'
    arm_rx(e)
    inject(e)
    assert bool(e.read(CAN + 0x30) & 1) == on
    if on:
        assert e.read(CAN + 0x84) == 0x123 << 18
        assert e.read(CAN + 0x88) == 0x10203040
        assert e.read(CAN + 0x8c) == 0x50607080
    arm_rx(e)


def main():
    binary = os.environ.get('DGL_QEMU', str(ROOT / 'build/qemu-build/qemu-system-aarch64'))
    for saved_on in (False, True):
        with tempfile.TemporaryDirectory(prefix='dgl-gpio-', dir='/tmp') as tmp, contextlib.ExitStack() as stack:
            work = Path(tmp)
            e = Engine(stack, binary, 'dgl-imx6-gpio-test', work, 'source')
            assert not get(e, 'can2-powered')
            setup(e)
            exchange(e, False)
            e.write(GPIO + 4, MASK)
            assert get(e, 'can2-powered')
            exchange(e, True)
            control = (e.read(CAN), e.read(CAN + 4))
            e.write(GPIO, MASK)
            assert not get(e, 'can2-powered')
            exchange(e, False)
            assert (e.read(CAN), e.read(CAN + 4)) == control
            # Controller-internal loopback is independent of external power.
            before_loop = get(e, 'received', '/machine/can-peer')
            setup(e, loopback=True)
            arm_rx(e)
            tx(e)
            assert e.read(CAN + 0x30) & 1
            assert e.read(CAN + 0x84) == 0x321 << 18
            assert get(e, 'received', '/machine/can-peer') == before_loop
            setup(e)
            count = get(e, 'received', '/machine/can-peer')
            e.write(GPIO, 0)
            assert not (e.read(CAN + 0x30) & 1), 'off-state RX replayed on DR change'
            assert get(e, 'received', '/machine/can-peer') == count, 'off-state TX replayed'
            exchange(e, True)
            e.write(GPIO + 4, 0)  # floating must turn the supply off
            assert not get(e, 'can2-powered')
            exchange(e, False)
            e.write(GPIO + 4, MASK)
            assert not (e.read(CAN + 0x30) & 1), 'off-state RX replayed'
            exchange(e, True)
            e.qmp('system_reset')
            assert not get(e, 'can2-powered')
            setup(e)
            e.write(GPIO + 4, MASK)
            e.write(GPIO, 0 if saved_on else MASK)
            saved_peer = (get(e, 'received', '/machine/can-peer'),
                          get(e, 'last', '/machine/can-peer'))
            e.qmp('migrate', {'uri': 'file:' + str(work / 'migration')})
            e.wait('query-migrate', lambda s: s.get('status') == 'completed')
            # The test peer also rejects malformed restored frame lengths.
            raw = (work / 'migration').read_bytes()
            ident, payload = saved_peer[1].split('#')
            record = struct.pack('>QIB', saved_peer[0], int(ident, 16), len(payload) // 2) + bytes.fromhex(payload)
            assert raw.count(record) == 1
            bad = bytearray(raw)
            bad[raw.index(record) + 12] = 9
            (work / 'bad-migration').write_bytes(bad)
            rejected = subprocess.run([binary, '-M', 'dgl-imx6-gpio-test', '-accel', 'qtest',
                '-display', 'none', '-serial', 'none', '-nic', 'none', '-nodefaults',
                '-audio', 'driver=none', '-incoming', 'file:' + str(work / 'bad-migration')],
                capture_output=True, timeout=10)
            assert rejected.returncode != 0 and b'load of migration failed' in rejected.stderr
            dst = Engine(stack, binary, 'dgl-imx6-gpio-test', work, 'dest', incoming=True)
            dst.wait('query-status', lambda s: s.get('status') in ('paused', 'running'))
            assert get(dst, 'can2-powered') == saved_on
            assert (get(dst, 'received', '/machine/can-peer'),
                    get(dst, 'last', '/machine/can-peer')) == saved_peer
            exchange(dst, saved_on)
            dst.write(GPIO, MASK if saved_on else 0)
            exchange(dst, not saved_on)
            text = e.log.read_text()
            for event in ('direction=tx powered=0 event=power-drop',
                          'direction=rx powered=0 event=power-drop',
                          'direction=tx powered=1 event=forward',
                          'direction=rx powered=1 event=forward', 'pin=can2-supply'):
                assert event in text, event
    print('PASS: CAN2 bidirectional power, input/off states, no reset/replay, reset and migration on/off')


if __name__ == '__main__':
    main()
