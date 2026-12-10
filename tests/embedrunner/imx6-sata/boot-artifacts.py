#!/usr/bin/env python3
"""Verify guest-only SATA A/B selection and artifact DMA from fresh reset."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import runpy
import selectors
import socket
import struct
import subprocess
import tempfile
import time

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[2]
qmp = runpy.run_path(str(HERE / "boot-sector.py"))["qmp"]
fixture = runpy.run_path(str(HERE / "disk-fixtures.py"))
KERNEL = 0x10008000
DTB = 0x19000000
FINAL_DTB = 0x18100000
PAYLOAD_SIZE = 307200


def fdt_nodes(blob):
    """Properties of every node of a DTB, by path, bounded by its own header."""
    magic, total, struct_off, strings_off = struct.unpack_from(">4I", blob)
    assert magic == 0xd00dfeed and total <= len(blob), "no final DTB"
    struct_size = struct.unpack_from(">I", blob, 36)[0]
    p, end, path, nodes = struct_off, struct_off + struct_size, [], {}
    while p < end:
        token = struct.unpack_from(">I", blob, p)[0]; p += 4
        if token == 1:
            name = blob[p:blob.index(b"\0", p)].decode(); p += (len(name) + 4) & ~3
            path.append(name)
            nodes.setdefault("/" + "/".join(path[1:]), {})
        elif token == 3:
            length, name_off = struct.unpack_from(">II", blob, p); p += 8
            name = blob[strings_off + name_off:blob.index(b"\0", strings_off + name_off)].decode()
            nodes["/" + "/".join(path[1:])][name] = blob[p:p + length]; p += (length + 3) & ~3
        elif token == 2:
            path.pop()
        elif token == 9:
            return nodes
    raise AssertionError("final DTB structure has no FDT_END")


def run(qemu, firmware, slot, case, expected, timeout, zimage=False):
    """Boot one synthetic disk and require the exact serial result `expected`.
    With `zimage`, the selected slot holds a payload that passes the ROM's
    zImage check, so the handoff build goes on to rebuild the DTB."""
    with tempfile.TemporaryDirectory(prefix="dgl-load-", dir="/tmp") as directory:
        runtime = Path(directory)
        raw, overlay, qmp_path = (runtime / name for name in ("disk.raw", "disk.qcow2", "qmp"))
        payloads = {2: None, 3: None}
        if zimage:
            payloads[slot] = fixture["zimage"](slot)
        fixture["write_disk"](raw, slot, case, payloads, {2: None, 3: None})
        with raw.open("rb") as stream:
            digest = hashlib.file_digest(stream, "sha256").digest()
        subprocess.run([str(qemu.with_name("qemu-img")), "create", "-q", "-f", "qcow2",
                        "-F", "raw", "-b", str(raw), str(overlay)], timeout=10, check=True)
        base = {"driver": "raw", "node-name": "base", "read-only": True,
                "file": {"driver": "file", "filename": str(raw), "read-only": True}}
        disk = {"driver": "qcow2", "node-name": "sata", "backing": "base",
                "file": {"driver": "file", "filename": str(overlay)}}
        argv = [str(qemu), "-M", "sabrelite,dgl-sata=on", "-m", "1G", "-smp", "4",
                "-accel", "tcg,thread=single", "-icount", "shift=3,sleep=off",
                "-nodefaults", "-display", "none", "-monitor", "none", "-serial", "stdio",
                "-nic", "none", "-no-reboot", "-qmp", f"unix:{qmp_path},server=on,wait=off",
                "-device", f"loader,file={firmware},addr=0,force-raw=on",
                "-blockdev", json.dumps(base), "-blockdev", json.dumps(disk),
                "-device", "ide-hd,bus=ide.0,drive=sata"]

        def monitor(command, args=None):
            with socket.socket(socket.AF_UNIX) as sock:
                sock.settimeout(5)
                sock.connect(str(qmp_path))
                return qmp(sock, command, args)

        output = bytearray()
        start = time.monotonic()
        proc = subprocess.Popen(argv, stdin=subprocess.DEVNULL, stdout=subprocess.PIPE,
                                stderr=subprocess.STDOUT)
        try:
            deadline = start + timeout
            with selectors.DefaultSelector() as selector:
                selector.register(proc.stdout, selectors.EVENT_READ)
                while time.monotonic() < deadline:
                    if not selector.select(max(0, deadline - time.monotonic())):
                        break
                    data = os.read(proc.stdout.fileno(), 65536)
                    if not data:
                        break
                    output.extend(data)
                    if b"DGL DISK LOADED" in output or b"DGL DISK ERROR" in output:
                        lines = output.split(b"\n")
                        if any(line.startswith((b"DGL DISK LOADED", b"DGL DISK ERROR"))
                               for line in lines[:-1]):
                            break
            elapsed = time.monotonic() - start
            lines = output.decode("utf-8", errors="replace").splitlines()
            assert "DGL DISK ROM" in lines and expected in lines, lines
            if expected.startswith("DGL DISK LOADED"):
                monitor("stop")
                expected_payload = payloads[slot] or (f"DGL_SLOT_{slot}".encode() * 30720)[:PAYLOAD_SIZE]
                for address, data, name in [(KERNEL, expected_payload, "kernel"),
                                            (DTB, fixture["fdt"](slot), "dtb")]:
                    mem = runtime / name
                    response = monitor("human-monitor-command",
                                       {"command-line": f'pmemsave {address:#x} {len(data)} "{mem}"'})
                    assert not response, response
                    assert mem.read_bytes() == data, f"guest {name} bytes differ from selected slot"
                if zimage:
                    # The handoff build rebuilt the tree for the kernel.
                    final = runtime / "final"
                    assert not monitor("human-monitor-command",
                                       {"command-line": f'pmemsave {FINAL_DTB:#x} 8192 "{final}"'})
                    nodes = fdt_nodes(final.read_bytes())
                    root = f"root=/dev/sda{slot} rootwait ".encode()
                    args = nodes.get("/chosen", {}).get("bootargs", b"")
                    assert args.startswith(root) and args.endswith(b"\0"), f"bootargs {args!r}"
                    memory = nodes.get("/memory@10000000", {})
                    # Default #address-cells 2 and #size-cells 1: 1 GiB at 0x10000000.
                    assert memory.get("device_type") == b"memory\0", memory
                    assert memory.get("reg") == struct.pack(">3I", 0, 0x10000000, 0x40000000), memory
            monitor("quit")
            assert proc.wait(timeout=5) == 0
        finally:
            if proc.poll() is None:
                proc.kill()
                proc.wait()
        with raw.open("rb") as stream:
            assert hashlib.file_digest(stream, "sha256").digest() == digest, "base disk changed"
        print(f"{case}, slot {slot}: {expected} ({elapsed:.3f}s)")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--qemu", type=Path, default=ROOT / "build/qemu-build/qemu-system-aarch64")
    parser.add_argument("--firmware", required=True, type=Path)
    parser.add_argument("--timeout", default=30, type=float)
    parser.add_argument("--handoff-negative", action="store_true",
                        help="test the boot ROM: synthetic non-zImage payloads must be rejected, "
                             "malformed trees must fail the DTB rebuild, and a zImage-shaped "
                             "valid disk must hand off")
    args = parser.parse_args()
    if not 0 < args.timeout <= 120 or not args.firmware.is_file() or not args.qemu.is_file():
        parser.error("build firmware and QEMU and set a timeout in (0, 120]")
    good_disks = [(n, "valid", "ERROR zimage" if args.handoff_negative else f"LOADED {n}")
                  for n in (2, 3)]
    good_disks.append((2, "boundary-args", "ERROR zimage" if args.handoff_negative else "LOADED 2"))
    good_disks += [(2, case, "ERROR zimage" if args.handoff_negative else "LOADED 2")
                   for case in ("journal-committed", "journal-wrap", "journal-incomplete", "journal-revoke", "journal-block-zero")]
    for slot, case, suffix in good_disks + [
        (2, "corrupt-env", "ERROR environment"), (3, "missing-kernel", "ERROR kernel-file"),
        # Malformed media (DGL-122.10): each must end in its diagnostic, not hang.
        (2, "fat-dir-cycle", "ERROR environment"), (2, "fat-file-cycle", "ERROR environment"),
        (2, "fat-next-range", "ERROR environment"), (3, "fat-start-range", "ERROR environment"),
        (2, "ext-sparse-indirect", "ERROR kernel-data"), (2, "ext-indirect-range", "ERROR kernel-data"),
        (3, "ext-sparse-entry", "ERROR kernel-data"), (3, "ext-entry-range", "ERROR kernel-data"),
        (2, "symlink-loop", "ERROR kernel-file"), (2, "journal-no-feature", "ERROR ext"),
        (2, "duplicate-slot", "ERROR slot"), (2, "duplicate-upgrade", "ERROR upgrade"),
        (2, "upgrade-active", "ERROR upgrade"), (2, "duplicate-cpu", "ERROR dtb-selector"),
        (2, "duplicate-sataboot", "ERROR dtb-selector"),
        (2, "dtb-bad-offset", "ERROR dtb-format"), (3, "dtb-truncated", "ERROR dtb-format"),
        (2, "missing-dtb", "ERROR dtb-file"), (2, "invalid-geometry", "ERROR partition"),
        (3, "unsafe-load", "ERROR kernel-range"),
        (2, "journal-bad-target", "ERROR ext"), (2, "journal-bad-uuid", "ERROR ext"),
        (2, "journal-checksum", "ERROR ext"),
    ] + [(2, case, "ERROR bootargs") for case in (
        "missing-args", "missing-silo", "missing-retries", "duplicate-args",
        "duplicate-silo", "duplicate-retries", "oversized-args", "empty-args",
        "control-args", "expansion-args", "invalid-silo", "invalid-retries",
        "oversized-retries", "overflow-args",
    )]:
        run(args.qemu.resolve(), args.firmware.resolve(), slot, case, f"DGL DISK {suffix}", args.timeout)
    if args.handoff_negative:
        # Trees the handoff build rejects while rebuilding them, after the
        # zImage check; then a valid disk still hands off in the same run.
        for slot, case in [(2, "dtb-unterminated-string"), (3, "dtb-unterminated-node"),
                           (2, "dtb-duplicate-chosen"), (3, "dtb-duplicate-memory")]:
            run(args.qemu.resolve(), args.firmware.resolve(), slot, case,
                "DGL DISK ERROR dtb-fixup", args.timeout, zimage=True)
        for slot in (2, 3):
            run(args.qemu.resolve(), args.firmware.resolve(), slot, "valid",
                f"DGL DISK LOADED {slot}", args.timeout, zimage=True)


if __name__ == "__main__":
    main()
