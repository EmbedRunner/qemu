#!/usr/bin/env python3
"""Watchdog reset register checks from IMX6DQRM Rev 4, sections 70.5/70.7."""
import json
import os
from pathlib import Path
import socket
import subprocess
import tempfile
import time

ROOT = Path(__file__).resolve().parents[3]
BASE = 0x020BC000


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


def check(case):
    qemu = os.environ.get("DGL_QEMU", str(ROOT / "build/qemu-build/qemu-system-aarch64"))
    with tempfile.TemporaryDirectory(prefix="dgl-wdog-", dir="/tmp") as directory:
        work = Path(directory)
        with (work / "log").open("wb") as log:
            proc = subprocess.Popen([qemu, "-M", "sabrelite", "-accel", "qtest", "-display", "none",
                                     "-serial", "none", "-nic", "none", "-nodefaults",
                                     *(["-action", "watchdog=none"] if case == "timeout-latch" else []),
                                     "-qtest", f"unix:{work / 'qtest'},server=on,wait=off",
                                     "-qmp", f"unix:{work / 'qmp'},server=on,wait=off"], stdout=log, stderr=log)
            try:
                with connect(work / "qtest", proc) as qs, connect(work / "qmp", proc) as ms:
                    q, m = qs.makefile("rwb", buffering=0), ms.makefile("rwb", buffering=0)
                    json.loads(m.readline())
                    events, irqs = [], []

                    def monitor(name):
                        m.write(json.dumps({"execute": name}).encode() + b"\n")
                        while True:
                            response = json.loads(m.readline())
                            if "event" in response:
                                events.append(response)
                            elif "return" in response:
                                return response["return"]
                            else:
                                raise AssertionError(response)

                    def command(text):
                        q.write(text.encode() + b"\n")
                        while True:
                            response = q.readline().decode().strip()
                            if response.startswith("IRQ "):
                                irqs.append(response)
                            else:
                                assert response.startswith("OK"), (text, response)
                                return response[2:].strip()

                    def read(offset=0):
                        return int(command(f"readw {BASE + offset:#x}"), 0)

                    def write(value):
                        command(f"writew {BASE:#x} {value:#x}")

                    def resets():
                        monitor("query-status")
                        return sum(e["event"] == "RESET" for e in events)

                    def reset_seen():
                        deadline = time.monotonic() + 3
                        while resets() == 0:
                            assert time.monotonic() < deadline, "reset not delivered"
                            time.sleep(0.01)

                    monitor("qmp_capabilities")
                    assert read() == 0x30 and read(4) == 0x10, "power-on state"
                    if case == "software":
                        # SRS alone must reset even with WDA high and WDE clear.
                        write(0x120)
                        reset_seen()
                        assert read() == 0x30 and read(4) == 1, "software cause lost across reset"
                    elif case == "timeout":
                        # Lock WDE/WDT, then try clearing them while changing WT.
                        write(0x13C)
                        write(0x230)
                        assert read() == 0x23C, "write-once bits not retained"
                        command("clock_step 1499999999")
                        assert resets() == 0, "watchdog fired early"
                        command("clock_step 1")
                        reset_seen()
                        assert read(4) == 2 and read() == 0x38, "timeout cause/WDT not retained"
                    elif case == "service":
                        write(0x134)  # one second
                        command("clock_step 750000000")
                        command(f"writew {BASE + 2:#x} 0x5555")
                        command(f"writew {BASE + 2:#x} 0xaaaa")
                        command("clock_step 999999999")
                        assert resets() == 0, "serviced watchdog expired before its new deadline"
                        command("clock_step 1")
                        reset_seen()
                        assert read(4) == 2
                    elif case == "zero-timeout":
                        write(0x34)
                        assert resets() == 0, "WT=0 is 0.5 seconds, not an immediate reset"
                        command("clock_step 499999999")
                        assert resets() == 0
                        command("clock_step 1")
                        reset_seen()
                        assert read(4) == 2
                    elif case == "timeout-latch":
                        # Disable automatic system reset to observe the output
                        # independently. A fresh VM is the POR/unlatched case.
                        command("irq_intercept_out /machine/soc/wdt0 wdog-b")
                        write(0x3c)
                        assert any("raise" in irq for irq in irqs), irqs
                        command("clock_step 500000000")
                        assert read(4) == 2 and any("lower" in irq for irq in irqs)
                        asserted = list(irqs)
                        write(0x3c)
                        assert irqs == asserted, "WCR rewrite released latched WDOG_B"
                        monitor("system_reset")
                        assert read() == 0x38 and read(4) == 2
                        assert irqs == asserted, "warm reset changed latched WDOG_B"
                        write(0x3c)
                        command("clock_step 500000000")
                        assert read(4) == 2
                        assert irqs == asserted, "latched timeout emitted another reset edge"
                    else:
                        # No board wiring on the public SABRE Lite: WDA affects
                        # only the physical output, independently of SRS/WDE.
                        command("irq_intercept_out /machine/soc/wdt0 wdog-b")
                        write(0x30)  # establish the inactive level on the observer
                        write(0x10)
                        assert resets() == 0
                        assert any("lower" in irq for irq in irqs), irqs
                        write(0x30)
                        assert any("raise" in irq for irq in irqs), irqs
                    monitor("quit")
                    proc.wait(timeout=5)
                    assert proc.returncode == 0
            except BaseException:
                print((work / "log").read_text(errors="replace"))
                raise
            finally:
                if proc.poll() is None:
                    proc.terminate()
                    proc.wait(timeout=5)
    print(f"watchdog {case}: passed")


if __name__ == "__main__":
    for case in ("software", "timeout", "service", "zero-timeout", "external-output", "timeout-latch"):
        check(case)
