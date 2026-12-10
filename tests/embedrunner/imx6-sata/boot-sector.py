#!/usr/bin/env python3
"""Cold-reset firmware SATA proof against immutable synthetic media."""
import argparse
import hashlib
import json
import os
import re
import selectors
import socket
import subprocess
import sys
import tempfile
import time
from pathlib import Path

ROOT = Path(__file__).resolve().parents[3]
PATTERN = bytes(range(256)) * 2
DMA = 0x18002000


def qmp(sock, name, arguments=None):
    stream = sock.makefile("rwb", buffering=0)
    greeting = json.loads(stream.readline())
    if "QMP" not in greeting:
        raise ValueError("missing QMP greeting")
    for command in ({"execute": "qmp_capabilities"}, {"execute": name, "arguments": arguments or {}}):
        stream.write(json.dumps(command).encode() + b"\n")
        while True:
            response = json.loads(stream.readline())
            if "error" in response:
                raise ValueError(f"QMP error: {response['error']}")
            if "return" in response:
                break
    return response["return"]


def run(qemu, firmware, mode, timeout):
    with tempfile.TemporaryDirectory(prefix="dgl-boot-", dir="/tmp") as temp:
        runtime = Path(temp)
        disk = runtime / "disk.raw"
        disk.write_bytes(bytes(512) + PATTERN + bytes(512 * 30))
        before = hashlib.sha256(disk.read_bytes()).digest()
        qmp_path = runtime / "qmp"
        argv = [str(qemu), "-M", "sabrelite,dgl-sata=on", "-m", "1G", "-smp", "4",
                "-accel", "tcg,thread=single", "-icount", "shift=3,sleep=off", "-nodefaults",
                "-display", "none", "-monitor", "none", "-serial", "stdio", "-nic", "none", "-no-reboot",
                "-device", f"loader,file={firmware},addr=0,force-raw=on", "-qmp", f"unix:{qmp_path},server=on,wait=off",
                "-trace", "enable=ide_bus_exec_cmd", "-trace", "enable=ahci_start_dma", "-trace", "enable=ahci_dma_rw_buf"]
        if mode != "no-media":
            # IDE requires writable media; a fresh overlay isolates the read-only base.
            overlay = runtime / "disk.qcow2"
            subprocess.run([str(qemu.parent / "qemu-img"), "create", "-q", "-f", "qcow2", "-F", "raw", "-b", str(disk), str(overlay)], check=True, timeout=10)
            base = {"driver": "raw", "node-name": "base", "read-only": True,
                    "file": {"driver": "file", "filename": str(disk), "read-only": True}}
            block = {"driver": "qcow2", "node-name": "sata", "backing": "base",
                     "file": {"driver": "file", "filename": str(overlay)}}
            argv.extend(["-blockdev", json.dumps(base), "-blockdev", json.dumps(block),
                         "-device", "ide-hd,bus=ide.0,drive=sata"])
        if mode == "phy":
            argv.extend(["-global", "dgl-imx6-sata.test-phy-failure=on"])
        expected = {"ok": b"DGL SATA TEST OK", "no-media": b"DGL SATA ERROR no-media", "phy": b"DGL SATA ERROR phy"}[mode]
        output = bytearray()
        proc = subprocess.Popen(argv, stdin=subprocess.DEVNULL, stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
        try:
            deadline = time.monotonic() + timeout
            with selectors.DefaultSelector() as selector:
                selector.register(proc.stdout, selectors.EVENT_READ)
                while time.monotonic() < deadline:
                    for key, _ in selector.select(min(0.1, max(0, deadline - time.monotonic()))):
                        data = os.read(key.fileobj.fileno(), 65536)
                        if data:
                            output.extend(data)
                        else:
                            selector.unregister(key.fileobj)
                    lines = {line.rstrip(b"\r") for line in bytes(output).splitlines()}
                    if expected in lines:
                        break
                    if proc.poll() is not None and not selector.get_map():
                        raise AssertionError(f"QEMU exited early: {proc.returncode}")
                else:
                    raise AssertionError("firmware marker timeout")
            lines = {line.rstrip(b"\r") for line in bytes(output).splitlines()}
            assert b"DGL SATA ROM" in lines, "no reset firmware marker"
            if mode == "ok":
                assert b"DGL SATA SECTOR 03020100" in lines, "missing sector marker"
                assert re.search(rb"IDE exec cmd:.*cmd 0x(?:25|c8)", output), "no ATA DMA read command trace"
                assert b"start dma" in output, "no AHCI DMA start trace"
                with socket.socket(socket.AF_UNIX) as sock:
                    sock.settimeout(5)
                    sock.connect(str(qmp_path))
                    qmp(sock, "stop")
                mem = runtime / "dma.bin"
                with socket.socket(socket.AF_UNIX) as sock:
                    sock.settimeout(5)
                    sock.connect(str(qmp_path))
                    response = qmp(sock, "human-monitor-command", {"command-line": f'pmemsave {DMA:#x} 512 "{mem}"'})
                    assert not response, f"pmemsave failed: {response}"
                assert mem.read_bytes() == PATTERN, "guest DMA bytes differ from LBA1"
                with socket.socket(socket.AF_UNIX) as sock:
                    sock.settimeout(5)
                    sock.connect(str(qmp_path))
                    registers = qmp(sock, "human-monitor-command", {"command-line": "info registers -a"})
                pcs = re.findall(r"\bR15=([0-9a-fA-F]+)", registers)
                assert len(pcs) == 4 and int(pcs[0], 16) != 0, "CPU0 did not execute the reset ROM"
                assert all(int(pc, 16) == 0 for pc in pcs[1:]), "secondary CPU left reset"
            else:
                assert b"DGL SATA TEST OK" not in lines, "negative case reported success"
            with socket.socket(socket.AF_UNIX) as sock:
                sock.settimeout(5)
                sock.connect(str(qmp_path))
                qmp(sock, "quit")
            assert proc.wait(timeout=5) == 0, "QMP quit failed"
            assert hashlib.sha256(disk.read_bytes()).digest() == before, "synthetic media changed"
            print(f"{mode}: passed reset marker, firmware outcome, QMP cleanup and media integrity")
        except BaseException:
            sys.stderr.write(output.decode("utf-8", "replace")[-16000:])
            raise
        finally:
            if proc.poll() is None:
                proc.kill()
                proc.wait()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--qemu", type=Path, default=ROOT / "build/qemu-build/qemu-system-aarch64")
    parser.add_argument("--firmware", type=Path, default=ROOT / "build/imx6q-disk/boot-sector.bin")
    parser.add_argument("--timeout", type=float, default=30)
    args = parser.parse_args()
    if not 0 < args.timeout <= 120:
        parser.error("timeout must be in (0, 120]")
    if not args.qemu.is_file() or not args.firmware.is_file():
        parser.error("QEMU or firmware missing: build both before running")
    for mode in ("ok", "no-media", "phy"):
        run(args.qemu.resolve(), args.firmware.resolve(), mode, args.timeout)
    return 0


if __name__ == "__main__":
    sys.exit(main())
