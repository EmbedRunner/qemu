#!/usr/bin/env python3
"""Restore CCM and every Cortex-A9 timer clock without migration side effects."""
import contextlib
import json
import os
from pathlib import Path
import runpy
import subprocess
import tempfile
import time

helpers = runpy.run_path(str(Path(__file__).with_name('watchdog.py')))
ROOT, connect = helpers['ROOT'], helpers['connect']


class Engine:
    def __init__(self, stack, binary, board, work, name, incoming=False,
                 serial='none'):
        self.log = work / (name + '.log')
        output = stack.enter_context(self.log.open('wb'))
        args = [binary, '-M', board, '-accel', 'qtest', '-display', 'none',
                '-serial', serial, '-nic', 'none', '-nodefaults',
                '-audio', 'driver=none',
                '-qtest', f'unix:{work / name}.qt,server=on,wait=off',
                '-qmp', f'unix:{work / name}.qmp,server=on,wait=off']
        if incoming:
            args += ['-incoming', f'file:{work}/migration']
        self.proc = subprocess.Popen(args, stdout=output, stderr=output)
        stack.callback(self.close)
        self.qtest = stack.enter_context(stack.enter_context(self.connect(str(work / name) + '.qt')).makefile('rwb', buffering=0))
        self.monitor = stack.enter_context(stack.enter_context(self.connect(str(work / name) + '.qmp')).makefile('rwb', buffering=0))
        self.monitor.readline()
        self.qmp('qmp_capabilities')

    def connect(self, path):
        deadline = time.monotonic() + 5
        while True:
            assert self.proc.poll() is None, self.log.read_text()
            try:
                return connect(path, self.proc)
            except ConnectionRefusedError:
                assert time.monotonic() < deadline, self.log.read_text()
                time.sleep(.01)

    def close(self):
        if self.proc.poll() is None:
            self.proc.terminate()
        self.proc.wait(timeout=5)

    def qmp(self, command, arguments=None):
        self.monitor.write(json.dumps({'execute': command, 'arguments': arguments or {}}).encode() + b'\n')
        while True:
            line = self.monitor.readline()
            assert line, self.log.read_text()
            result = json.loads(line)
            assert 'error' not in result, result
            if 'return' in result:
                return result['return']

    def qt(self, command):
        self.qtest.write(command.encode() + b'\n')
        result = self.qtest.readline().decode().strip()
        assert result.startswith('OK'), (command, result, self.log.read_text())
        return result[2:].strip()

    def read(self, address):
        return int(self.qt(f'readl {address:#x}'), 0)

    def write(self, address, value):
        self.qt(f'writel {address:#x} {value:#x}')

    def step(self, ns):
        self.qt(f'clock_step {ns}')

    def wait(self, command, predicate):
        deadline = time.monotonic() + 10
        while True:
            result = self.qmp(command)
            if predicate(result):
                return result
            assert time.monotonic() < deadline, result
            time.sleep(.01)


def check(binary, board, divider=0, prescale=0, gated=False, source_binary=None):
    with tempfile.TemporaryDirectory(prefix='dgl-timer-migrate-', dir='/tmp') as directory, contextlib.ExitStack() as stack:
        work = Path(directory)
        source = Engine(stack, source_binary or binary, board, work, 'source')
        global_base = 0xa00200 if board == 'sabrelite' else 0x1e000200
        private = global_base + 0x400
        hz = 100_000_000
        if board == 'sabrelite':
            source.write(0x20c8000, 0x2042 | (0x1000 if gated else 0))
            source.write(0x20c400c, 0)
            source.write(0x20c4010, divider)
            hz = 0 if gated else 396_000_000 // (divider + 1)
        source.write(global_base + 8, 1 | (prescale << 8))
        source.step(1_000_000)
        counter = source.read(global_base)
        assert abs(counter - hz // (prescale + 1) // 1000) <= 1, (hz, counter)
        source.qmp('migrate', {'uri': f'file:{work}/migration'})
        status = source.wait('query-migrate', lambda s: s['status'] in ('completed', 'failed'))
        assert status['status'] == 'completed', status
        dest = Engine(stack, binary, board, work, 'dest', incoming=True)
        dest.wait('query-status', lambda s: s['status'] != 'inmigrate')
        # qtest's synthetic test clock is host harness state, not VMState.
        dest.qt('clock_set 1000000')
        assert dest.read(global_base) == counter, 'restore changed the counter'
        dest.step(1_000_000)
        delta = dest.read(global_base) - counter
        assert abs(delta - hz // (prescale + 1) // 1000) <= 1, (board, hz, prescale, delta)
        # Force use of the restored input Clock, not merely ptimer's saved period.
        for timer in (private, private + 0x20):
            dest.write(timer + 8, 0)
            dest.write(timer + 12, 1)
            dest.write(timer, hz // 2000 if hz else 100)
            dest.write(timer + 8, 0x101)  # new prescaler divides by two
            dest.step(900_000)
            assert dest.read(timer + 12) == 0, 'timer expired early'
            dest.step(200_000)
            if hz:
                assert dest.read(timer + 12) == 1, 'restored input clock has wrong rate'
            else:
                assert dest.read(timer + 4) == 100 and dest.read(timer + 12) == 0
        print(f'PASS migration {board}: {hz}Hz, global prescaler {prescale + 1}, private/watchdog reprogramming')


def reject_legacy_connected(binary, old_binary):
    with tempfile.TemporaryDirectory(prefix='dgl-timer-legacy-', dir='/tmp') as directory, contextlib.ExitStack() as stack:
        work = Path(directory)
        source = Engine(stack, old_binary, 'sabrelite', work, 'source')
        source.write(0x20c8000, 0x2042)
        source.qmp('migrate', {'uri': f'file:{work}/migration'})
        status = source.wait('query-migrate', lambda s: s['status'] in ('completed', 'failed'))
        assert status['status'] == 'completed', status
        log = work / 'rejected.log'
        with log.open('wb') as output:
            proc = subprocess.Popen([binary, '-M', 'sabrelite', '-accel', 'qtest', '-display', 'none', '-serial', 'none', '-nic', 'none', '-nodefaults', '-audio', 'driver=none', '-incoming', f'file:{work}/migration'], stdout=output, stderr=output)
            try:
                assert proc.wait(timeout=10) != 0, 'ambiguous old clock state was accepted'
            finally:
                if proc.poll() is None:
                    proc.kill(); proc.wait(timeout=5)
        assert 'load of migration failed' in log.read_text() and 'arm.cortex-a9-global-timer' in log.read_text(), log.read_text()
        print('PASS old connected-clock snapshot explicitly rejected')


def main():
    binary = os.environ.get('DGL_QEMU', str(ROOT / 'build/qemu-build/qemu-system-aarch64'))
    check(binary, 'sabrelite')
    check(binary, 'sabrelite', divider=1, prescale=255)
    check(binary, 'sabrelite', gated=True)
    check(binary, 'vexpress-a9')
    legacy = os.environ.get('DGL_CLOCK_LEGACY_QEMU')
    if legacy:
        reject_legacy_connected(binary, legacy)
        check(binary, 'vexpress-a9', source_binary=legacy)


if __name__ == '__main__':
    main()
