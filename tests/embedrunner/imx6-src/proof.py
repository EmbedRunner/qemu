#!/usr/bin/env python3
"""Isolated aggregate/SRC/shared-DDR proof; no EmbedRunner link is exercised."""
import ctypes
import mmap
import os
from pathlib import Path
import socket
import struct
import subprocess
import tempfile
import time
import json

ROOT = Path(__file__).resolve().parents[3]
QEMU = os.environ.get('DGL_QEMU', str(ROOT / 'build/qemu-build/qemu-system-aarch64'))
SIZE = 16 * 1024 * 1024
libc = ctypes.CDLL(None, use_errno=True)
# shm_open is variadic on Darwin; only its fixed arguments belong in argtypes.
libc.shm_open.argtypes = [ctypes.c_char_p, ctypes.c_int]
libc.shm_open.restype = ctypes.c_int
libc.shm_unlink.argtypes = [ctypes.c_char_p]
name = f'/dglp{os.getpid()}'.encode()
fd = libc.shm_open(name, os.O_CREAT | os.O_EXCL | os.O_RDWR, ctypes.c_uint(0o600))
if fd < 0:
    raise OSError(ctypes.get_errno(), 'shm_open')
os.ftruncate(fd, SIZE)
ram = mmap.mmap(fd, SIZE)
process = None
try:
    with tempfile.TemporaryDirectory(prefix='dgl-imx6-proof-') as tmp:
        obj, binary, sock = (Path(tmp) / x for x in ('guest.o', 'guest.bin', 'qmp'))
        subprocess.run(['clang', '-target', 'armv7-none-eabi', '-c', str(Path(__file__).with_name('guest.S')), '-o', str(obj)], check=True, timeout=30)
        elf = obj.read_bytes()
        shoff = struct.unpack_from('<I', elf, 32)[0]
        entsize, count, names_idx = struct.unpack_from('<HHH', elf, 46)
        headers = [struct.unpack_from('<IIIIIIIIII', elf, shoff + i * entsize) for i in range(count)]
        names = headers[names_idx]
        strings = elf[names[4]:names[4] + names[5]]
        text = next(h for h in headers if strings[h[0]:].split(b'\0', 1)[0] == b'.text')
        binary.write_bytes(elf[text[4]:text[4] + text[5]])
        cmd = [QEMU, '-M', 'sabrelite,memory-backend=ram0', '-m', '16M', '-smp', '4', '-display', 'none', '-serial', 'none', '-monitor', 'none', '-qmp', f'unix:{sock},server=on,wait=off', '-object', f'memory-backend-dgl-shm,id=ram0,name={name.decode()[1:]},size={SIZE}', '-device', f'loader,file={binary},addr=0x10010000,cpu-num=0,force-raw=on', '-icount', 'shift=3,sleep=off']
        process = subprocess.Popen(cmd, stdout=subprocess.DEVNULL, stderr=subprocess.PIPE)
        deadline = time.monotonic() + 10
        while not sock.exists():
            if process.poll() is not None: raise RuntimeError(process.stderr.read().decode())
            if time.monotonic() > deadline: raise TimeoutError('QMP socket')
            time.sleep(.01)
        q = socket.socket(socket.AF_UNIX)
        q.settimeout(5)
        while True:
            try:
                q.connect(str(sock)); break
            except ConnectionRefusedError:
                if process.poll() is not None: raise RuntimeError(process.stderr.read().decode())
                if time.monotonic() > deadline: raise TimeoutError('QMP connect')
                time.sleep(.01)
        stream = q.makefile('rwb', buffering=0)
        stream.readline()
        def command(command):
            stream.write((json.dumps({'execute': command}) + '\n').encode())
            while True:
                result = json.loads(stream.readline())
                if 'error' in result: raise RuntimeError(result)
                if 'return' in result: return result['return']
        command('qmp_capabilities')
        def word(offset): return struct.unpack_from('<I', ram, 0x1000 + offset)[0]
        def wait(predicate):
            end = time.monotonic() + 5
            while not predicate():
                if process.poll() is not None: raise RuntimeError(process.stderr.read().decode())
                if time.monotonic() > end: raise TimeoutError('guest marker')
                time.sleep(.005)
        wait(lambda: word(0) == 0x11111111)
        time.sleep(.1)
        assert word(4) == 0 and word(16) == 0, 'secondary ran before SRC enable'
        print('PASS CPU0 marker visible; CPU1 remains off before SRC')
        struct.pack_into('<I', ram, 0x1008, 1)
        wait(lambda: word(4) == 0x22222222 and word(12) > 0 and word(16) > 0)
        print('PASS SRC starts CPU1; distinct CPU markers and counters visible in shared DDR')
        command('stop')
        before = word(12), word(16)
        time.sleep(.1)
        assert before == (word(12), word(16)), 'guest progressed while paused'
        command('cont')
        wait(lambda: word(12) != before[0] and word(16) != before[1])
        print('PASS QMP stop/continue stops and resumes both counters')
        command('quit')
        code = process.wait(timeout=5)
        if code != 0:
            raise RuntimeError(f'QEMU exit {code}: {process.stderr.read().decode()}')
        print('PASS QMP quit and clean QEMU exit')
        print('GAP EmbedRunner link, lockstep grants and run-control protocol not exercised')
finally:
    if process is not None and process.poll() is None:
        process.terminate()
        try: process.wait(timeout=5)
        except subprocess.TimeoutExpired: process.kill(); process.wait()
    ram.close(); os.close(fd); libc.shm_unlink(name)
