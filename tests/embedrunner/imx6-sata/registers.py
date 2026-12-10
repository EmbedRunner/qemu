#!/usr/bin/env python3
"""Exercise the documented i.MX6 SATA register and PHY reset interface."""

import os
import socket
import struct
import subprocess
import sys
import tempfile
import time
from pathlib import Path

ROOT = Path(__file__).resolve().parents[3]
product_dir = os.environ.get("EMRUN_PRODUCT_DIR")
if not product_dir:
    raise SystemExit("Set EMRUN_PRODUCT_DIR to the EmbedRunner product checkout.")
PRODUCT = Path(product_dir).resolve()
sys.path.insert(0, str(PRODUCT))
from scripts.imx6q_probe.probe import quit_vm  # noqa: E402

BASE = 0x02200000
GPR13 = 0x020E0034
PHY_CTL = BASE + 0x178
PHY_STAT = BASE + 0x17C
ACK = 1 << 18


def connect(path, proc):
    sock = socket.socket(socket.AF_UNIX)
    sock.settimeout(4)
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


def check(qemu, runtime, log, with_disk=False):
    qtest = runtime / "qtest"
    qmp = runtime / "qmp"
    disk_args = []
    pattern = bytes(range(256)) * 2
    if with_disk:
        disk = runtime / "test.raw"
        disk.write_bytes(bytes(512) + pattern + bytes(512 * 30))
        disk_args = ["-drive", f"if=none,id=sata,format=raw,file={disk}",
                     "-device", "ide-hd,bus=ide.0,drive=sata"]
    proc = subprocess.Popen(
        [str(qemu), "-M", "sabrelite,dgl-sata=on", "-accel", "qtest",
         "-nodefaults", "-display", "none", "-nic", "none", "-serial", "none",
         "-qtest", f"unix:{qtest},server=on,wait=off",
         "-qmp", f"unix:{qmp},server=on,wait=off", *disk_args],
        stdout=log, stderr=log,
    )
    try:
        with connect(qtest, proc) as sock, sock.makefile("rwb", buffering=0) as stream:
            irq_events = []

            def command(msg):
                stream.write((msg + "\n").encode())
                response = stream.readline().decode().strip()
                while response.startswith("IRQ "):
                    irq_events.append(response)
                    response = stream.readline().decode().strip()
                assert response == "OK" or response.startswith("OK "), (msg, response)
                return response.removeprefix("OK").strip()

            def read(addr):
                return int(command(f"readl {addr:#x}"), 0)

            def write(addr, value):
                command(f"writel {addr:#x} {value:#x}")

            def cr_phase(request, data=0, expect_ack=True):
                write(PHY_CTL, request | data)
                status = read(PHY_STAT)
                assert bool(status & ACK) == expect_ack, (request, data, status)
                write(PHY_CTL, 0)
                assert not read(PHY_STAT) & ACK
                return status & 0xFFFF

            def pll_ready():
                cr_phase(1 << 16, 0x2003)
                return bool(cr_phase(1 << 19) & 2)

            if with_disk:
                command("irq_intercept_in /machine/soc/a9mpcore")
                write(GPR13, read(GPR13) | 2)
                command("clock_step 100000")
                assert read(BASE + 0x128) & 0xF == 3
                write(BASE + 0x170, 0x33)
                write(BASE + 0x12C, 1)
                assert not read(BASE + 0x128) & 0xF
                assert read(BASE + 0x170) == 0x44
                write(BASE + 0x12C, 0)
                assert read(BASE + 0x128) & 0xF == 3
                clb, fb, table, data = (0x10010000, 0x10011000,
                                        0x10012000, 0x10013000)

                # AHCI §4: one 20-byte Register H2D FIS and one PRD.
                def memory_write(addr, payload):
                    command(f"write {addr:#x} {len(payload):#x} 0x{payload.hex()}")

                header = struct.pack("<IIII", 5 | (1 << 16), 0, table, 0)
                fis = bytes([0x27, 0x80, 0x25, 0, 1, 0, 0, 0x40,
                             0, 0, 0, 0, 1, 0, 0, 0, 0, 0, 0, 0])
                memory_write(clb, header + bytes(16))
                memory_write(table, fis.ljust(0x80, b"\0"))
                write(BASE + 0x100, clb)
                write(BASE + 0x108, fb)
                write(BASE + 0x118, 0x10)
                write(BASE + 0x110, 0xFFFFFFFF)
                write(BASE + 0x08, 1)
                write(BASE + 0x114, 1)  # D2H Register FIS interrupt.
                write(BASE + 0x04, 2)
                write(BASE + 0x118, 0x11)

                for bad_addr, bad_count, error in ((BASE, 511, 1 << 29),
                                                   (data + 1, 511, 1 << 29),
                                                   (data, 510, 1 << 29),
                                                   (data, 255, 1 << 24)):
                    write(BASE + 0x114, 1)
                    memory_write(table + 0x80,
                                 struct.pack("<IIII", bad_addr, 0, 0, bad_count))
                    write(BASE + 0x138, 1)
                    assert read(BASE + 0x138) == 1  # failed command retained
                    assert read(BASE + 0x110) & error
                    assert not read(BASE + 0x08)
                    assert bytes.fromhex(command(f"read {data:#x} 0x200")[2:]) == bytes(512)
                    write(BASE + 0x114, error)  # unmask an already latched error
                    assert read(BASE + 0x08) == 1
                    assert "IRQ raise 39" in irq_events
                    write(BASE + 0x110, error)
                    assert not read(BASE + 0x08)
                    # Clearing IS alone must not restart a failed command.
                    memory_write(table + 0x80, struct.pack("<IIII", data, 0, 0, 511))
                    write(BASE + 0x138, 1)
                    assert read(BASE + 0x138) == 1
                    assert bytes.fromhex(command(f"read {data:#x} 0x200")[2:]) == bytes(512)
                    write(BASE + 0x118, 0x10)
                    assert read(BASE + 0x138) == 0
                    write(BASE + 0x130, 0xFFFFFFFF)
                    write(BASE + 0x118, 0x11)

                # A data command with no PRD bytes is an interface fatal error.
                memory_write(clb, struct.pack("<IIII", 5, 0, table, 0) + bytes(16))
                write(BASE + 0x138, 1)
                assert read(BASE + 0x110) & (1 << 27)
                assert read(BASE + 0x138) == 1
                write(BASE + 0x118, 0x10)
                write(BASE + 0x110, 0xFFFFFFFF)
                memory_write(clb, header + bytes(16))
                write(BASE + 0x118, 0x11)
                write(BASE + 0x114, 1)

                memory_write(table + 0x80, struct.pack("<IIII", data, 0, 0, 511))

                def issue():
                    write(BASE + 0x138, 1)
                    deadline = time.monotonic() + 4
                    while read(BASE + 0x138):
                        if time.monotonic() >= deadline:
                            raise TimeoutError("SATA DMA read did not complete")
                        command("clock_step 1000000")

                issue()
                observed = bytes.fromhex(command(f"read {data:#x} 0x200")[2:])
                assert observed == pattern
                assert read(BASE + 0x110) & 1
                assert read(BASE + 0x08) == 1
                assert "IRQ raise 39" in irq_events, irq_events
                write(BASE + 0x110, 1)
                write(BASE + 0x08, 1)
                assert not read(BASE + 0x08)
                assert "IRQ lower 39" in irq_events, irq_events
                irq_events.clear()
                # Losing the reference clock reports PRCS, cleared via SERR.
                write(BASE + 0x114, 1 << 22)
                write(GPR13, read(GPR13) & ~2)
                assert read(BASE + 0x128) == 0
                assert read(BASE + 0x130) & ((1 << 16) | (1 << 9))
                assert read(BASE + 0x110) & (1 << 22)
                write(BASE + 0x110, 1 << 22)
                assert read(BASE + 0x110) & (1 << 22)
                write(BASE + 0x130, 1 << 16)
                assert not read(BASE + 0x110) & (1 << 22)
                write(BASE + 0x138, 1)
                assert read(BASE + 0x138) == 1
                assert read(BASE + 0x110) & (1 << 27)
                write(BASE + 0x118, 0x10)
                write(BASE + 0x110, 0xFFFFFFFF)
                write(BASE + 0x130, 0xFFFFFFFF)
                write(GPR13, read(GPR13) | 2)
                command("clock_step 100000")
                write(BASE + 0x118, 0x11)
                write(BASE + 0x114, 1)
                issue()
                assert "IRQ raise 39" in irq_events, irq_events
                # COMRESET also clears SERR, so its reflected PRCS and IRQ
                # must clear even without a separate SERR acknowledgment.
                write(BASE + 0x118, 0x10)
                write(BASE + 0x110, 0xFFFFFFFF)
                write(BASE + 0x114, 1 << 22)
                write(GPR13, read(GPR13) & ~2)
                assert read(BASE + 0x130) & (1 << 16)
                assert read(BASE + 0x110) & (1 << 22)
                assert read(BASE + 0x08) == 1
                irq_events.clear()
                write(BASE + 0x12c, 1)
                write(BASE + 0x12c, 0)
                assert read(BASE + 0x130) == 0
                assert not read(BASE + 0x110) & (1 << 22), "stale PRCS after COMRESET"
                assert not read(BASE + 0x08), "stale link IRQ after COMRESET"
                assert "IRQ lower 39" in irq_events, irq_events
                # Software-reset FIS uses the same reset path, with the PHY
                # online again but its previous change still unacknowledged.
                write(GPR13, read(GPR13) | 2)
                command("clock_step 100000")
                write(GPR13, read(GPR13) & ~2)
                write(GPR13, read(GPR13) | 2)
                command("clock_step 100000")
                write(BASE + 0x118, 0x11)
                assert read(BASE + 0x110) & (1 << 22)
                memory_write(clb, struct.pack("<IIII", 5 | (1 << 10), 0, table, 0) + bytes(16))
                reset_fis = bytearray(128)
                reset_fis[0], reset_fis[15] = 0x27, 4
                memory_write(table, reset_fis)
                issue()
                irq_events.clear()
                reset_fis[15] = 0
                memory_write(table, reset_fis)
                issue()
                assert read(BASE + 0x130) == 0
                assert not read(BASE + 0x110) & (1 << 22), "stale PRCS after software reset"
                assert not read(BASE + 0x08), "stale link IRQ after software reset"
                assert "IRQ lower 39" in irq_events, irq_events
                write(BASE + 0x04, 1)
                assert not read(BASE + 0x08)
                assert "IRQ lower 39" in irq_events, irq_events
                return

            assert read(BASE + 4) == 0x80000000
            assert read(BASE + 0xC) == 1
            assert read(BASE + 0x10) == 0x10300
            assert not read(BASE) & ((1 << 31) | (1 << 30))
            assert read(BASE + 0xE0) == 100000
            assert read(BASE + 0x170) == 0x44
            assert read(BASE + 0x3FFC) == 0
            assert read(GPR13) == 0x059124C4

            # A CR request with no reference clock cannot complete.
            cr_phase(1 << 16, 0x2003, expect_ack=False)
            command(f"writeb {GPR13:#x} 0xc6")
            assert read(GPR13) == 0x059124C6
            assert not pll_ready()
            command("clock_step 100000")
            assert pll_ready()
            assert not read(BASE + 0x128) & 0xF  # no medium

            # Resetting the CR block itself is the exception to ACK.
            cr_phase(1 << 16, 0x7F3F)
            cr_phase(1 << 17, 1)
            cr_phase(1 << 18, expect_ack=False)
            assert not pll_ready()
            command("clock_step 100000")
            assert pll_ready()

            # Host reset does not alter the AHB-derived timer or the PHY.
            write(BASE + 0xE0, 66000)
            write(BASE + 0x170, 0x33)
            assert read(BASE + 0x170) == 0x33
            write(BASE + 4, 1)
            assert read(BASE + 4) == 0x80000000
            assert read(BASE + 0xE0) == 66000
            assert read(BASE + 0x170) == 0x44
            assert pll_ready()

            # The controller must never map its MMIO window as command RAM.
            write(BASE + 0x100, BASE)
            write(BASE + 0x108, 0x10010000)
            write(BASE + 0x118, 0x11)
            assert not read(BASE + 0x118) & ((1 << 15) | 1)
            write(BASE + 0x118, 0)
            command(f"writeb {GPR13:#x} 0xc4")
            assert not read(BASE + 0x128) & 0xF
            cr_phase(1 << 16, 0x2003, expect_ack=False)
    finally:
        cleanup = quit_vm(proc, qmp)
        if sys.exc_info()[0] is None:
            assert cleanup == {"method": "qmp_quit", "exit_code": 0}, cleanup


def main():
    qemu = Path(sys.argv[1]) if len(sys.argv) > 1 else ROOT / "build/qemu-build/qemu-system-aarch64"
    for with_disk in (False, True):
        with tempfile.TemporaryDirectory(prefix="dgl-sata-") as tmp:
            runtime = Path(tmp)
            with (runtime / "qemu.log").open("w+") as log:
                try:
                    check(qemu, runtime, log, with_disk)
                except BaseException:
                    log.seek(0)
                    print(log.read(), file=sys.stderr)
                    raise
    print("i.MX6 SATA register/PHY, DMA and interrupt conformance passed")


if __name__ == "__main__":
    main()
