#!/usr/bin/env python3
"""TCG MMIO observation: translated aliases, values, filtering and bounded loss."""
import json
import os
from pathlib import Path
import socket
import struct
import subprocess
import tempfile
import time

ROOT = Path(__file__).resolve().parents[3]
QEMU = os.environ.get('DGL_QEMU', str(ROOT / 'build/qemu-build/qemu-system-aarch64'))


def compile_probe(work):
    obj = work / 'guest.o'
    subprocess.run(['clang', '-target', 'armv7-none-eabi', '-c', str(Path(__file__).with_name('guest.S')), '-o', str(obj)], check=True)
    data = obj.read_bytes()
    shoff = struct.unpack_from('<I', data, 32)[0]
    entsize, count, names_idx = struct.unpack_from('<HHH', data, 46)
    headers = [struct.unpack_from('<IIIIIIIIII', data, shoff + i * entsize) for i in range(count)]
    names = headers[names_idx]
    strings = data[names[4]:names[4] + names[5]]
    text = next(h for h in headers if strings[h[0]:].split(b'\0', 1)[0] == b'.text')
    binary = work / 'guest.bin'
    binary.write_bytes(data[text[4]:text[4] + text[5]])
    return binary


def run(work, binary, name, ranges=None, limit=100):
    env = os.environ.copy()
    env.pop('DGL_MMIO_TRACE', None)
    env.pop('DGL_MMIO_TRACE_LIMIT', None)
    if ranges is not None:
        env.update(DGL_MMIO_TRACE=ranges, DGL_MMIO_TRACE_LIMIT=str(limit))
    path = work / 'qmp'
    path.unlink(missing_ok=True)
    log = work / (name + '.log')
    args = [QEMU, '-M', 'sabrelite', '-m', '32M', '-smp', '4', '-display', 'none',
            '-serial', 'none', '-monitor', 'none', '-nic', 'none', '-audio', 'driver=none',
            '-qmp', f'unix:{path},server=on,wait=off', '-device',
            f'loader,file={binary},addr=0x10010000,cpu-num=0,force-raw=on',
            '-icount', 'shift=3,sleep=off']
    with log.open('wb') as output:
        p = subprocess.Popen(args, stdout=output, stderr=output, env=env)
        try:
            with socket.socket(socket.AF_UNIX) as sock:
                sock.settimeout(5)
                deadline = time.monotonic() + 10
                while True:
                    assert p.poll() is None, log.read_text()
                    try:
                        sock.connect(str(path))
                        break
                    except (FileNotFoundError, ConnectionRefusedError):
                        assert time.monotonic() < deadline, log.read_text()
                        time.sleep(.01)
                with sock.makefile('rwb', buffering=0) as stream:
                    stream.readline()
                    def qmp(command, arguments=None):
                        stream.write(json.dumps({'execute': command, 'arguments': arguments or {}}).encode() + b'\n')
                        while True:
                            result = json.loads(stream.readline())
                            assert 'error' not in result, result
                            if 'return' in result:
                                return result['return']
                    qmp('qmp_capabilities')
                    while True:
                        marker = qmp('human-monitor-command', {'command-line': 'xp /1wx 0x10001000'})
                        if '600dcafe' in marker:
                            break
                        assert 'deadbeef' not in marker and time.monotonic() < deadline, (marker, log.read_text())
                        time.sleep(.01)
                    time.sleep(.05)
                    qmp('quit')
            assert p.wait(timeout=5) == 0
        finally:
            if p.poll() is None:
                p.kill()
                p.wait()
    return log.read_text()


def records(text):
    return [dict(token.split('=', 1) for token in line.split()[1:])
            for line in text.splitlines() if line.startswith('DGL_MMIO ')]


def main():
    with tempfile.TemporaryDirectory(prefix='dgl-mmio-', dir='/tmp') as temp:
        work = Path(temp)
        binary = compile_probe(work)
        for config, limit in [('', '10'), ('2:1', '10'), ('1:2', '10000001'), ('1:2,', '10')]:
            env = dict(os.environ, DGL_MMIO_TRACE=config, DGL_MMIO_TRACE_LIMIT=limit)
            bad = subprocess.run([QEMU, '-M', 'sabrelite', '-m', '32M', '-display', 'none',
                '-serial', 'none', '-monitor', 'none', '-nic', 'none', '-device',
                f'loader,file={binary},addr=0x10010000,cpu-num=0,force-raw=on'],
                env=env, capture_output=True, timeout=10)
            assert bad.returncode == 1 and b'DGL_MMIO_TRACE' in bad.stderr, bad.stderr
        baseline = run(work, binary, 'disabled')
        assert 'DGL_MMIO' not in baseline
        ranges = '0x0209c000:0x0209c007,0x0b000000:0x0b000003,0x021a0004:0x021a0005'
        full = run(work, binary, 'full', ranges)
        rows = records(full)
        assert len(rows) == 12, full
        assert all(r['cpu'] == ('1' if i == 10 else '0') for i, r in enumerate(rows)), full
        assert [int(r['value'], 16) for r in rows[:6]] == [0xffffffff, 0x12345678, 0x12345678, 0x12345678, 0x87654321, 0x87654321], full
        assert all(r['addr'] == '0x209c000' for r in rows[3:6]), full
        assert all(r['va'] == '0x3009c000' for r in rows[3:6]), full
        assert rows[-1]['addr'] == '0xb000000' and rows[-1]['result'] != '0', full
        assert [(r['size'], int(r['value'], 16)) for r in rows[6:10]] == [('1', 0x2a), ('1', 0x2a), ('2', 0x35), ('2', 0x35)], full
        assert [int(r['seq']) for r in rows] == list(range(1, 13)), full
        times = [int(r['ns']) for r in rows]
        assert times == sorted(times) and times[-1] > times[0], full
        assert 'seen=12 emitted=12 dropped=0' in full, full
        filtered = run(work, binary, 'filtered', '0x0209c004:0x0209c007')
        assert len(records(filtered)) == 1, filtered
        saturated = run(work, binary, 'saturated', ranges, 2)
        assert len(records(saturated)) == 2 and 'seen=12 emitted=2 dropped=10' in saturated, saturated
        assert 'DGL_MMIO_SATURATED' in saturated
        out = ROOT / 'build/dgl1081-work'
        out.mkdir(parents=True, exist_ok=True)
        for name, text in [('disabled', baseline), ('full', full), ('filtered', filtered), ('saturated', saturated)]:
            (out / (name + '.log')).write_text(text)
        print('PASS CPU MMIO values, MMU alias physical addresses, fault, filtering, saturation and unchanged guest result')


if __name__ == '__main__':
    main()
