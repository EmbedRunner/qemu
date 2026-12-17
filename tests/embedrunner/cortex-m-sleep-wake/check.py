#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Exercise the local Cortex-M33 wake delay with TCG and virtual time."""
import contextlib
import json
import os
from pathlib import Path
import runpy
import subprocess
import tempfile
import time

HERE = Path(__file__).resolve().parent
Engine = runpy.run_path(str(HERE.parent / "imx6-src/timer-migration.py"))["Engine"]
SRAM = 0x20000000
SYST_CSR = 0xe000e010
NVIC_ICPR = 0xe000e280
SLOW = 16_000
FAST = 4_000
HCLK = 168_000_000
RELOAD = 8191


class SleepEngine(Engine):
    def __init__(self, stack, binary, work, name, slow=0, fast=0, incoming=False):
        self.log = work / (name + ".log")
        output = stack.enter_context(self.log.open("wb"))
        node = work / (name + ".json")
        node.write_text(json.dumps({
            "format": "digilator-node", "version": 1, "node": "sleep-check",
            "cpu": {"path": "cpu", "type": "armv7m", "properties": {
                "cpu-type": "cortex-m33-arm-cpu", "num-irq": 8,
                "sleep-wake-delay-ns": slow, "sleep-wake-fast-delay-ns": fast}},
            "arena": {"size": 0x20000, "memories": [
                {"path": "flash", "base": 0, "offset": 0, "size": 0x10000,
                 "read_only": True},
                {"path": "sram", "base": SRAM, "offset": 0x10000,
                 "size": 0x10000, "read_only": False}]},
            "devices": [], "crossings": [], "wires": [], "proxy_regions": [],
        }))
        qtest = work / (name + ".qt")
        qmp = work / (name + ".qmp")
        args = [binary, "-machine", f"dgl-node,desc={node}", "-display", "none",
                "-serial", "none", "-nodefaults", "-kernel", work / "guest.elf",
                "-S", "-icount", "shift=3,sleep=off",
                "-qtest", f"unix:{qtest},server=on,wait=off",
                "-qmp", f"unix:{qmp},server=on,wait=off"]
        if incoming:
            args += ["-incoming", f"file:{work}/migration"]
        self.proc = subprocess.Popen(args, stdout=output, stderr=output)
        stack.callback(self.close)
        for attribute, path in [("qtest", qtest), ("monitor", qmp)]:
            sock = stack.enter_context(self.connect(path))
            stream = stack.enter_context(sock.makefile("rwb", buffering=0))
            setattr(self, attribute, stream)
        self.monitor.readline()
        self.qmp("qmp_capabilities")

    def gpio(self, name, level):
        self.qt(f"set_irq_in /machine/armv7m {name} 0 {level}")

    def wait_marker(self, wanted):
        deadline = time.monotonic() + 5
        while True:
            actual = self.read(SRAM)
            if actual == wanted:
                return
            assert actual != 99 and time.monotonic() < deadline, (
                actual, self.log.read_text()[-1000:])
            time.sleep(0.002)

    def start_counter(self):
        self.write(SYST_CSR + 4, RELOAD)
        self.write(SYST_CSR + 8, 0)
        self.write(SYST_CSR, 5)

    def pulse_irq(self):
        self.gpio("unnamed-gpio-in", 1)
        self.gpio("unnamed-gpio-in", 0)


def measure(binary, work, mode, slow, fast, selector):
    name = f"m{mode}-{slow}-{fast}-{selector}"
    with contextlib.ExitStack() as stack:
        engine = SleepEngine(stack, binary, work, name, slow, fast)
        engine.write(SRAM + 4, mode)
        engine.gpio("sleep-wake-fast", selector)
        engine.qmp("cont")
        engine.wait_marker(2)
        assert engine.read(SRAM + 12) == {2: 2, 4: 0}.get(mode, 1)
        return engine.read(SRAM + 8), engine.read(SRAM + 16)


def assert_delay(countdown_ticks, ns):
    expected = ns * HCLK / 1_000_000_000
    # SysTick rounds its tick interval and icount batches 8 ns instructions.
    assert abs(countdown_ticks - expected) < 8, (countdown_ticks, expected)


def check_event(binary, work):
    with contextlib.ExitStack() as stack:
        engine = SleepEngine(stack, binary, work, "event", SLOW, FAST)
        engine.write(SRAM + 4, 5)
        engine.gpio("sleep-report-enable", 1)
        engine.qmp("cont")
        engine.wait_marker(1)
        engine.gpio("sleep-report-enable", 0)
        engine.qmp("stop")
        assert engine.read(SRAM) == 1
        engine.gpio("sleep-wake-fast", 1)
        engine.start_counter()
        engine.pulse_irq()
        engine.qmp("cont")
        engine.wait_marker(2)
        assert_delay(RELOAD - engine.read(SRAM + 8), FAST)


def check_migration(binary, work):
    with contextlib.ExitStack() as stack:
        source = SleepEngine(stack, binary, work, "source", SLOW, FAST)
        source.write(SRAM + 4, 3)
        source.qmp("cont")
        source.wait_marker(1)
        source.qmp("stop")
        source.start_counter()
        source.pulse_irq()
        assert source.read(NVIC_ICPR) & 1
        source.write(NVIC_ICPR, 1)
        assert not source.read(NVIC_ICPR) & 1
        # Changing the mode during the delay leaves its deadline in place.
        source.gpio("sleep-wake-fast", 1)
        source.qmp("migrate", {"uri": f"file:{work}/migration"})
        result = source.wait("query-migrate",
                             lambda state: state["status"] in ("completed", "failed"))
        assert result["status"] == "completed", result

        dest = SleepEngine(stack, binary, work, "dest", SLOW, FAST, incoming=True)
        dest.wait("query-status", lambda state: state["status"] != "inmigrate")
        assert dest.read(SRAM) == 1
        dest.qmp("cont")
        dest.wait_marker(2)
        assert_delay(RELOAD - dest.read(SRAM + 8), SLOW)


def prepare(work):
    host = next(line[6:] for line in subprocess.check_output(
        ["rustc", "-vV"], text=True).splitlines() if line.startswith("host: "))
    sysroot = Path(subprocess.check_output(
        ["rustc", "--print", "sysroot"], text=True).strip())
    clang = os.environ.get("DGL_ARM_CLANG", "clang")
    default_lld = sysroot / "lib/rustlib" / host / "bin/rust-lld"
    lld = os.environ.get("DGL_ARM_LLD", default_lld)
    script = work / "guest.ld"
    script.write_text("ENTRY(start)\nSECTIONS { .text 0 : { *(.text*) } }\n")
    obj = work / "guest.o"
    subprocess.run([clang, "--target=arm-none-eabi", "-mcpu=cortex-m33", "-mthumb",
                    "-c", HERE / "guest.S", "-o", obj], check=True)
    subprocess.run([lld, "-flavor", "gnu", "-T", script, obj,
                    "-o", work / "guest.elf"], check=True)


def main():
    binary = os.environ.get("DGL_QEMU", "build/qemu-build/qemu-system-aarch64")
    with tempfile.TemporaryDirectory(prefix="emrun-wake-", dir="/tmp") as directory:
        work = Path(directory)
        prepare(work)
        for mode in [0, 1, 2, 4]:
            baseline, before_wait = measure(binary, work, mode, 0, 0, 0)
            for selector, delay in [(0, SLOW), (1, FAST)]:
                actual, before_delayed_wait = measure(binary, work, mode, SLOW,
                                                      FAST, selector)
                assert_delay(baseline - actual, 0 if mode == 4 else delay)
                assert before_delayed_wait == before_wait
        check_event(binary, work)
        check_migration(binary, work)
    print("PASS Cortex-M33 WFI, WFE, SLEEPONEXIT and an in-flight wake snapshot")


if __name__ == "__main__":
    main()
