#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Migrate an STM32F405 with a pending USART1 byte and RX interrupt."""
import contextlib
import os
from pathlib import Path
import runpy
import tempfile
import time

tests = Path(__file__).parent
helpers = runpy.run_path(str(tests / 'imx6-src/timer-migration.py'))
Engine = helpers['Engine']
USART1 = 0x40011000
RXNE = 1 << 5
ISPR1 = 0xe000e204
ICPR1 = 0xe000e284
IRQ = 1 << (37 - 32)


def main():
    default = helpers['ROOT'] / 'build/qemu-build/qemu-system-aarch64'
    binary = os.environ.get('DGL_QEMU', default)
    board = 'netduinoplus2'
    with contextlib.ExitStack() as stack:
        tmp = tempfile.TemporaryDirectory(dir='/tmp')
        work = Path(stack.enter_context(tmp))
        source = Engine(stack, binary, board, work, 'source',
                        serial=f'unix:{work}/uart,server=on,wait=off')
        uart = stack.enter_context(source.connect(work / 'uart'))
        # BRR, CR1 (UE, RXNEIE, TE, RE), CR2, CR3 and GTPR.
        config = {8: 0x116, 12: 0x202c, 16: 0x2000, 20: 1, 24: 0x302}
        for offset, value in config.items():
            source.write(USART1 + offset, value)
        uart.sendall(b'Z')
        deadline = time.monotonic() + 5
        while not source.read(USART1) & RXNE:
            assert time.monotonic() < deadline, 'USART1 did not receive data'
            time.sleep(.01)
        assert source.read(ISPR1) & IRQ
        source.qmp('migrate', {'uri': f'file:{work}/migration'})
        result = source.wait('query-migrate',
                             lambda s: s['status'] in ('completed', 'failed'))
        assert result['status'] == 'completed', result
        dest = Engine(stack, binary, board, work, 'dest', incoming=True)
        dest.wait('query-status', lambda s: s['status'] != 'inmigrate')
        for offset, value in config.items():
            assert dest.read(USART1 + offset) == value, offset
        assert dest.read(USART1) & RXNE
        assert dest.read(ISPR1) & IRQ
        assert dest.read(USART1 + 4) == ord('Z')
        assert not dest.read(USART1) & RXNE
        dest.write(ICPR1, IRQ)
        assert not dest.read(ISPR1) & IRQ
        print('PASS STM32 USART configuration, pending byte and IRQ')


if __name__ == '__main__':
    main()
