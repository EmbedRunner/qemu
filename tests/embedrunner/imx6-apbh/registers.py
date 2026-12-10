#!/usr/bin/env python3
"""Verify APBH channel scheduling, descriptor chaining, reset, and IRQs."""

import argparse
import socket
import struct
import subprocess
import tempfile
import time
from pathlib import Path

ROOT = Path(__file__).resolve().parents[3]
BASE = 0x00110000
RAM = 0x10010000
IRQ = 13


def connect(path, proc):
    sock = socket.socket(socket.AF_UNIX)
    sock.settimeout(5)
    deadline = time.monotonic() + 5
    while True:
        try:
            sock.connect(str(path))
            return sock
        except (FileNotFoundError, ConnectionRefusedError):
            if proc.poll() is not None or time.monotonic() >= deadline:
                sock.close()
                raise
            time.sleep(0.01)


def verify(stream):
    events = []

    def command(msg):
        stream.write((msg + "\n").encode())
        while True:
            response = stream.readline().decode().strip()
            if not response.startswith("IRQ "):
                assert response == "OK" or response.startswith("OK "), (msg, response)
                return response.removeprefix("OK").strip()
            events.append(response)

    def read(offset):
        return int(command(f"readl {BASE + offset:#x}"), 0)

    def write(offset, value):
        command(f"writel {BASE + offset:#x} {value:#x}")

    def descriptor(address, next_address, flags, buffer=0, pio=()):
        data = struct.pack(f"<{3 + len(pio)}I", next_address, flags, buffer, *pio)
        command(f"write {address:#x} {len(data):#x} 0x{data.hex()}")

    command("irq_intercept_in /machine/soc/a9mpcore")
    assert read(0x000) == 0xe0000000
    write(0x008, 0xc0000000)
    assert read(0x000) == 0x20000000

    # Channel 3 executes two no-transfer commands. Only the second command
    # decrements the semaphore and raises completion.
    channel = 0x100 + 3 * 0x70
    bit = 1 << 3
    descriptor(RAM, RAM + 0x20, 1 << 2)
    descriptor(RAM + 0x20, 0, (1 << 6) | (1 << 3))
    write(0x034, bit)
    write(0x014, bit << 16)
    write(channel + 0x10, RAM)
    write(channel + 0x40, 1)
    command("clock_step 5000")
    assert read(channel) == 0
    assert read(channel + 0x40) == 0x10000
    write(0x038, bit)
    command("clock_step 1000")
    assert read(channel) == RAM
    assert read(channel + 0x40) == 0x10000
    command("clock_step 1000")
    assert read(channel) == RAM + 0x20
    assert read(channel + 0x40) == 0
    assert read(0x010) & bit
    assert f"IRQ raise {IRQ}" in events
    write(0x018, bit)
    assert f"IRQ lower {IRQ}" in events

    # Point a descriptor at MMIO. The engine must report a bus error without
    # accessing the peripheral or changing its control registers.
    events.clear()
    write(channel + 0x10, BASE)
    write(channel + 0x40, 1)
    command("clock_step 1000")
    assert read(0x000) == 0x20000000
    assert read(0x020) == bit | (bit << 16)
    assert f"IRQ raise {IRQ}" in events
    write(0x028, bit)
    assert read(0x020) == 0
    assert f"IRQ lower {IRQ}" in events

    # Reset drops work pending behind the channel clock gate.
    write(0x004, bit)
    write(channel + 0x10, RAM)
    write(channel + 0x40, 1)
    write(0x034, bit << 16)
    write(0x008, bit)
    command("clock_step 5000")
    assert read(channel) == 0
    assert read(channel + 0x40) == 0
    assert read(0x030) == 0
    assert read(0x010) == bit << 16

    # A mismatching GPMI status comparison drives SENSE true. It chooses
    # BUFFER_ADDRESS as the next descriptor even with CHAIN clear.
    command("writel 0x00112008 0xc0000000")
    descriptor(RAM, RAM + 0x20, 3 | (2 << 12), RAM + 0x40,
               (0x02800001, 0x00010001))
    descriptor(RAM + 0x20, 0, 1 << 6)
    descriptor(RAM + 0x40, 0, (1 << 6) | (1 << 3))
    write(0x014, 1 << 16)
    write(0x110, RAM)
    write(0x140, 1)
    command("clock_step 1000")
    assert read(0x110) == RAM + 0x40
    command("clock_step 1000")
    assert read(0x100) == RAM + 0x40
    assert read(0x140) == 0
    assert read(0x010) & 1


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--qemu", type=Path, default=ROOT / "build/qemu-build/qemu-system-aarch64")
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix="dgl-apbh-", dir="/tmp") as temp:
        path = Path(temp) / "qtest"
        argv = [str(args.qemu.resolve()), "-M", "dgl-imx6-apbh-test", "-accel", "qtest",
                "-nodefaults", "-display", "none", "-nic", "none", "-serial", "none",
                "-qtest", f"unix:{path},server=on,wait=off", "-qtest-log", "none"]
        with subprocess.Popen(argv) as proc:
            try:
                with connect(path, proc) as sock, sock.makefile("rwb", buffering=0) as stream:
                    verify(stream)
            finally:
                if proc.poll() is None:
                    proc.terminate()
                    try:
                        proc.wait(timeout=5)
                    except subprocess.TimeoutExpired:
                        proc.kill()
                        proc.wait()
    print("APBH descriptor chaining, gating, bus error, IRQ and reset passed.")


if __name__ == "__main__":
    main()
