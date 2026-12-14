#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Exercise a clock loss and a level NMI on a Cortex-M3 dgl-node."""
import contextlib
import json
import os
from pathlib import Path
import runpy
import subprocess
import tempfile
import time

HERE = Path(__file__).resolve().parent
HELPERS = HERE.parent / "imx6-src/timer-migration.py"
Engine = runpy.run_path(str(HELPERS))["Engine"]
SRAM = 0x20000000
ICSR = 0xe000ed04
NMIPENDSET = 1 << 31
TIMEOUT = 5


def wait_for(predicate, message):
    deadline = time.monotonic() + TIMEOUT
    while not predicate():
        if time.monotonic() >= deadline:
            raise AssertionError(message)
        time.sleep(0.002)


def assert_stable(read, expected):
    until = time.monotonic() + 0.04
    while time.monotonic() < until:
        assert read() == expected
        time.sleep(0.002)


def descriptor(stop_clock):
    return {
        "format": "digilator-node", "version": 1, "node": "clock-check",
        "cpu": {"path": "cpu", "type": "armv7m", "properties": {
            "cpu-type": "cortex-m3-arm-cpu", "num-irq": 8,
            "enable-sleep-signals": True, "stop-on-no-cpu-clock": stop_clock}},
        "arena": {"size": 0x20000, "memories": [
            {"path": "flash", "base": 0, "offset": 0,
             "size": 0x10000, "read_only": True},
            {"path": "sram", "base": SRAM, "offset": 0x10000,
             "size": 0x10000, "read_only": False}]},
        "devices": [],
        "crossings": [{
            "id": 1, "type": "signal",
            "input": {"device": "cpu", "gpio": "level-nmi", "line": 0}}],
        # Route the deep request to a disabled NVIC interrupt so the
        # GPIO is connected and the CPU waits for an explicit release.
        "wires": [{"from": {"device": "cpu", "gpio": "deep-wfe", "line": 0},
                   "to": {"device": "cpu", "line": 7}}],
        "proxy_regions": [{"id": 0, "base": 0x40000000, "size": 0x400}],
    }


class ClockEngine(Engine):
    """Use the ordinary TCG vCPU with QTest memory and pin observations."""

    def __init__(self, stack, binary, work, name, stop_clock, incoming=False):
        self.log = work / (name + ".log")
        output = stack.enter_context(self.log.open("wb"))
        node = work / (name + ".json")
        node.write_text(json.dumps(descriptor(stop_clock)))
        fd = f"emrun-ck-{os.getpid()}-{name}"
        peer = work / "target/debug/cortex-m-clock-peer"
        self.bridge = subprocess.Popen(
            [peer, fd, str(stop_clock).lower()],
            stdin=subprocess.PIPE, stdout=subprocess.PIPE,
            stderr=output, text=True,
        )
        stack.callback(self.close_bridge)
        greeting = self.bridge.stdout.readline().strip()
        assert greeting == "ready", self.log.read_text()

        qtest = work / (name + ".qt")
        qmp = work / (name + ".qmp")
        args = [binary, "-machine", f"dgl-node,desc={node},link={fd}",
                "-display", "none", "-serial", "none", "-nodefaults",
                "-kernel", work / "guest.elf", "-S",
                "-icount", "shift=3,sleep=off",
                "-qtest", f"unix:{qtest},server=on,wait=off",
                "-qmp", f"unix:{qmp},server=on,wait=off"]
        if incoming:
            args += ["-incoming", f"file:{work}/migration"]
        self.proc = subprocess.Popen(args, stdout=output, stderr=output)
        stack.callback(self.close)
        for attribute, path in [("qtest", qtest), ("monitor", qmp)]:
            sock = stack.enter_context(self.connect(path))
            sock.settimeout(TIMEOUT)
            stream = stack.enter_context(sock.makefile("rwb", buffering=0))
            setattr(self, attribute, stream)
        self.monitor.readline()
        self.qmp("qmp_capabilities")

    def close_bridge(self):
        self.bridge.stdin.close()
        self.bridge.wait(timeout=TIMEOUT)
        self.bridge.stdout.close()
        assert self.bridge.returncode == 0, self.log.read_text()

    def clock(self, hz):
        self.bridge.stdin.write(f"{hz}\n")
        self.bridge.stdin.flush()
        reply = self.bridge.stdout.readline().strip()
        assert reply == "ok", self.log.read_text()

    def gpio(self, name, level):
        self.qt(f"set_irq_in /machine/armv7m {name} 0 {level}")

    def marker(self):
        return self.read(SRAM)

    def nmis(self):
        return self.read(SRAM + 4)


def prepare(work, sdk):
    version = subprocess.check_output(["rustc", "-vV"], text=True)
    host = next(line[6:] for line in version.splitlines()
                if line.startswith("host: "))
    sysroot = Path(subprocess.check_output(
        ["rustc", "--print", "sysroot"], text=True).strip())
    default_lld = sysroot / "lib/rustlib" / host / "bin/rust-lld"
    lld = os.environ.get("DGL_ARM_LLD", default_lld)
    cc = os.environ.get("DGL_ARM_CLANG", "clang")
    script = work / "guest.ld"
    script.write_text("ENTRY(start)\nSECTIONS { .text 0 : { *(.text*) } }\n")
    obj = work / "guest.o"
    subprocess.run([cc, "--target=arm-none-eabi", "-mcpu=cortex-m3", "-mthumb",
                    "-c", HERE / "guest.S", "-o", obj], check=True)
    subprocess.run([lld, "-flavor", "gnu", "-T", script, obj,
                    "-o", work / "guest.elf"], check=True)
    transport = sdk / "crates/emrun-transport"
    assert (transport / "Cargo.toml").is_file(), transport
    manifest = work / "Cargo.toml"
    bridge_path = json.dumps(str(HERE / "bridge.rs"))
    transport_path = json.dumps(str(transport))
    manifest.write_text(
        "[package]\nname = 'cortex-m-clock-peer'\n"
        "version = '0.1.0'\nedition = '2024'\n"
        "[[bin]]\nname = 'cortex-m-clock-peer'\n"
        f"path = {bridge_path}\n"
        f"[dependencies]\nemrun-transport = {{path = {transport_path}}}\n")
    subprocess.run(["cargo", "build", "--quiet", "--offline",
                    "--manifest-path", manifest,
                    "--target-dir", work / "target"], check=True)


def check(binary, work):
    with contextlib.ExitStack() as stack:
        source = ClockEngine(stack, binary, work, "source", True)
        source.qmp("cont")
        wait_for(lambda: source.marker() == 1,
                 "guest did not reach the clock loss")
        assert_stable(source.marker, 1)
        wait_for(lambda: source.read(ICSR) & NMIPENDSET,
                 "virtual time did not advance to the NMI timer while stopped")
        assert_stable(source.nmis, 0)
        source.qmp("stop")
        source.qmp("migrate", {"uri": f"file:{work}/migration"})
        terminal = ("completed", "failed")
        result = source.wait("query-migrate",
                             lambda state: state["status"] in terminal)
        assert result["status"] == "completed", result

        dest = ClockEngine(stack, binary, work, "dest", True, incoming=True)
        dest.wait("query-status", lambda state: state["status"] != "inmigrate")
        dest.qmp("cont")
        assert_stable(dest.marker, 1)
        assert_stable(dest.nmis, 0)
        dest.clock(8_000_000)
        wait_for(lambda: dest.nmis() >= 2, "held NMI did not re-pend")
        dest.gpio("level-nmi", 0)
        wait_for(lambda: dest.marker() == 2,
                 "clock recovery did not resume the same PC")
        nmis = dest.nmis()
        assert_stable(dest.nmis, nmis)
        assert_stable(dest.marker, 2)

        dest.clock(0)
        assert_stable(dest.marker, 2)
        dest.clock(8_000_000)
        assert_stable(dest.marker, 2)
        dest.gpio("event", 1)
        dest.gpio("event", 0)
        wait_for(lambda: dest.marker() == 3,
                 "clock recovery changed the WFE state")
        assert_stable(dest.marker, 3)

        dest.clock(0)
        dest.clock(8_000_000)
        dest.gpio("event", 1)
        dest.gpio("event", 0)
        assert_stable(dest.marker, 3)
        dest.gpio("sleep-hold", 0)
        wait_for(lambda: dest.marker() == 4,
                 "clock recovery changed the deep hold")

        dest.clock(0)
        dest.gpio("dgl-run", 0)
        assert_stable(dest.marker, 4)
        dest.clock(8_000_000)
        assert_stable(dest.marker, 4)
        dest.gpio("dgl-run", 1)
        wait_for(lambda: dest.marker() == 1,
                 "RUN release did not reset the guest")

        default = ClockEngine(stack, binary, work, "default", False)
        default.qmp("cont")
        wait_for(lambda: default.marker() == 2,
                 "zero frequency gated the default CPU")
        default.gpio("NMI", 1)
        wait_for(lambda: default.nmis() == 1, "ordinary NMI was not delivered")
        assert_stable(default.nmis, 1)
        default.gpio("NMI", 0)


def main():
    qemu = Path(os.environ["DGL_QEMU"]).resolve()
    sdk_dir = os.environ.get("EMRUN_SDK_DIR", HERE.parents[3] / "sdk")
    sdk = Path(sdk_dir).resolve()
    with tempfile.TemporaryDirectory(dir="/tmp") as directory:
        work = Path(directory)
        prepare(work, sdk)
        check(qemu, work)
    print("PASS clock migration, WFE/Stop/RUN holds, level NMI and default NMI")


if __name__ == "__main__":
    main()
