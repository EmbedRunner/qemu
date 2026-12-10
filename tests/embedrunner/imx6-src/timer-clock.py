#!/usr/bin/env python3
"""Cortex-A9 timer clocks follow CCM ARM/2 (IMX6DQRM rev4 18.6/18.7)."""
import os
from pathlib import Path
import runpy
import subprocess
import tempfile

helpers = runpy.run_path(str(Path(__file__).with_name("watchdog.py")))
ROOT, connect = helpers["ROOT"], helpers["connect"]


def check_unwired_default(qemu):
    """The generic timers retain 100 MHz on boards without a clock source."""
    with tempfile.TemporaryDirectory(prefix="dgl-a9-default-", dir="/tmp") as directory:
        work = Path(directory)
        with (work / "log").open("wb") as log:
            proc = subprocess.Popen([qemu, "-M", "vexpress-a9", "-accel", "qtest",
                                     "-display", "none", "-serial", "none", "-nic", "none",
                                     "-qtest", f"unix:{work / 'qtest'},server=on,wait=off"],
                                    stdout=log, stderr=log)
            try:
                with connect(work / "qtest", proc) as sock:
                    stream = sock.makefile("rwb", buffering=0)

                    def command(text):
                        stream.write(text.encode() + b"\n")
                        reply = stream.readline().decode().strip()
                        assert reply.startswith("OK"), (text, reply)
                        return reply[2:].strip()

                    command("writel 0x1e000208 1")
                    command("writel 0x1e000600 100000")
                    command("writel 0x1e000608 1")
                    command("clock_step 900000")
                    assert int(command("readl 0x1e000200"), 0) == 90000
                    assert int(command("readl 0x1e00060c"), 0) == 0
                    command("clock_step 200000")
                    assert int(command("readl 0x1e00060c"), 0) == 1
            finally:
                proc.terminate()
                proc.wait(timeout=5)


def main():
    qemu = os.environ.get("DGL_QEMU", str(ROOT / "build/qemu-build/qemu-system-aarch64"))
    check_unwired_default(qemu)
    with tempfile.TemporaryDirectory(prefix="dgl-a9-clock-", dir="/tmp") as directory:
        work = Path(directory)
        with (work / "log").open("wb") as log:
            proc = subprocess.Popen([qemu, "-M", "sabrelite", "-smp", "4", "-accel", "qtest",
                                     "-display", "none", "-serial", "none", "-nic", "none",
                                     "-qtest", f"unix:{work / 'qtest'},server=on,wait=off"],
                                    stdout=log, stderr=log)
            try:
                with connect(work / "qtest", proc) as sock:
                    stream = sock.makefile("rwb", buffering=0)

                    def command(text):
                        stream.write(text.encode() + b"\n")
                        reply = stream.readline().decode().strip()
                        assert reply.startswith("OK"), (text, reply)
                        return reply[2:].strip()

                    def read(addr): return int(command(f"readl {addr:#x}"), 0)
                    def write(addr, value): command(f"writel {addr:#x} {value:#x}")
                    def step(ns): command(f"clock_step {ns}")
                    global_base, private = 0xa00200, 0xa00600
                    ccsr, cacrr, pll = 0x20c400c, 0x20c4010, 0x20c8000
                    write(global_base + 8, 1)

                    def rate(expected):
                        before = read(global_base)
                        step(1_000_000)
                        after = read(global_base)
                        assert abs((after - before) - expected // 1000) <= 1, (expected, before, after)

                    rate(12_000_000)  # reset PLL bypass: 24 MHz / 2
                    write(pll, 0x2000 | 66)
                    write(ccsr, 0)
                    rate(396_000_000)
                    write(global_base + 8, 0xff01)
                    rate(396_000_000 // 256)
                    write(global_base + 8, 1)
                    rate(396_000_000)
                    write(private, 396000)
                    write(private + 8, 1)
                    step(900_000)
                    assert read(private + 12) == 0
                    step(200_000)
                    assert read(private + 12) == 1
                    write(private + 12, 1)
                    write(cacrr, 1)
                    rate(198_000_000)
                    write(private, 99000)
                    write(private + 8, 0x101)  # divide peripheral clock by 2
                    step(900_000)
                    assert read(private + 12) == 0
                    step(200_000)
                    assert read(private + 12) == 1
                    write(pll, 0x3000 | 66)  # PLL powerdown
                    rate(0)
                    write(private + 12, 1)
                    write(private, 100)
                    write(private + 8, 1)
                    step(10_000_000)
                    assert read(private + 4) == 100 and read(private + 12) == 0
                    write(pll, 0x2000 | 66)
                    step(10_000)
                    assert read(private + 12) == 1
                    write(cacrr, 0)
                    write(0x20c8030, 0x2001)  # PLL2 enabled, not bypassed
                    write(ccsr, 0x104)  # PLL2 PFD2 step clock
                    rate(198_000_000)
                    write(ccsr, 0x10c)  # PLL2 step clock
                    rate(264_000_000)
                    write(ccsr, 4)  # oscillator step clock
                    rate(12_000_000)
            finally:
                proc.terminate()
                proc.wait(timeout=5)
        print("Cortex-A9 clock: PLL, divider, prescaler, gate and step-source checks passed")


if __name__ == "__main__":
    main()
