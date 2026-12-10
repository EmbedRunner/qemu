#!/usr/bin/env python3
"""Boot a public Linux kernel from each synthetic SATA root slot via firmware."""
import argparse
import hashlib
import json
import lzma
import os
import re
import selectors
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
CATALOG = Path(os.environ.get("EMRUN_CATALOG_ROOT", PRODUCT)).resolve()
sys.path.insert(0, str(PRODUCT))
from scripts.imx6q_probe.fdt import Tree  # noqa: E402

ASSETS = PRODUCT / "build/linux-sata-test"
OUTPUT = ROOT / "build/linux-sata-test"
# The ROM builds the final DTB here (firmware/imx6q-disk/handoff.c FINAL_DTB). The dump
# window covers its DTB_SPACE (129 KiB) and is cut to the tree's totalsize.
FINAL_DTB = 0x18100000
FINAL_DTB_SPACE = 0x40000
CACHE = PRODUCT / "build/linux-driver-research"
VERSION = "6.12.113+deb13-armmp"
MODULES = ["drivers/scsi/scsi_common", "drivers/scsi/scsi_mod", "drivers/ata/libata",
           "drivers/ata/libahci", "drivers/ata/libahci_platform", "drivers/scsi/sd_mod",
           "drivers/ata/ahci_imx", "crypto/crc32c_generic", "lib/crc16", "fs/mbcache", "fs/jbd2/jbd2", "fs/ext4/ext4"]
INIT = r'''#!/bin/sh
mount -t proc proc /proc || exit 1
mount -t sysfs sysfs /sys || exit 1
mount -t devtmpfs devtmpfs /dev || exit 1
for m in scsi_common scsi_mod libata libahci libahci_platform sd_mod ahci_imx crc32c_generic crc16 mbcache jbd2 ext4; do
    insmod "/modules/$m.ko" || { echo DGL_LINUX_FAIL_MODULE_$m; exec /bin/sh; }
done
echo "DGL_CMDLINE:$(cat /proc/cmdline)"
slot=
for arg in $(cat /proc/cmdline); do
    case "$arg" in root=/dev/sda2) slot=2;; root=/dev/sda3) slot=3;; esac
done
[ -n "$slot" ] || { echo DGL_LINUX_FAIL_ROOTARG; exec /bin/sh; }
mkdir -p /mnt/root
mount -t ext4 -o ro,noload "/dev/sda$slot" /mnt/root || { echo DGL_LINUX_FAIL_MOUNT; exec /bin/sh; }
source=$(awk '$2=="/mnt/root" {print $1}' /proc/mounts)
[ "$source" = "/dev/sda$slot" ] || { echo DGL_LINUX_FAIL_SOURCE; exec /bin/sh; }
echo "DGL_ROOT_DEVICE:$source"
cat /mnt/root/slot-marker || { echo DGL_LINUX_FAIL_MARKER; exec /bin/sh; }
echo DGL_LINUX_FIXTURE_OK
exec /bin/sh
'''


def get_module(package, path):
    member = f"./usr/lib/modules/{VERSION}/kernel/{path}.ko.xz"
    ar = subprocess.Popen(["ar", "p", str(package), "data.tar.xz"], stdout=subprocess.PIPE)
    tar = subprocess.run(["tar", "-xJOf", "-", member], stdin=ar.stdout, stdout=subprocess.PIPE, check=True)
    ar.stdout.close()
    if ar.wait() != 0:
        raise RuntimeError("Debian binary package extraction failed")
    return lzma.decompress(tar.stdout)


def build_payload(runtime):
    kernel = (ASSETS / "Image").read_bytes()
    if hashlib.sha256(kernel).hexdigest() != "bfc172385aeb34bdd5a1c19e3787503853579b477e7eebb1a3e6e5cc2859875e":
        raise ValueError("public kernel hash mismatch")
    if len(kernel) > 0x2800000:
        raise ValueError("kernel overlaps fixture initramfs offset")
    package = CACHE / "debian-armmp.deb"
    alpine = CACHE / "alpine-armv7.tar.gz"
    for path, expected in ((package, "39b7df1f9651a80065340822148761b2afc581712c6dc694b042561b4432134d"),
                           (alpine, "dc1ddfaf03ede4be79ad7475490f6b7859dbcbbbbb85150aa1ee013b4bc2f0c1")):
        if hashlib.file_digest(path.open("rb"), "sha256").hexdigest() != expected:
            raise ValueError(f"public binary hash mismatch: {path}")
    overlay = runtime / "overlay"
    (overlay / "modules").mkdir(parents=True)
    (overlay / "init").write_text(INIT)
    for module in MODULES:
        (overlay / "modules" / (Path(module).name + ".ko")).write_bytes(get_module(package, module))
    initrd = runtime / "initramfs.gz"
    subprocess.run([sys.executable, "-I", str(CATALOG / "device-tests/tools/mkinitramfs.py"), str(alpine), str(overlay), str(initrd)], check=True, timeout=60)
    initrd_bytes = initrd.read_bytes()
    payload = runtime / "payload.bin"
    payload.write_bytes(kernel + bytes(0x2800000 - len(kernel)) + initrd_bytes)
    tree = Tree((ASSETS / "sabrelite.dtb").read_bytes())
    chosen = tree.nodes["/chosen"]
    chosen["linux,initrd-start"] = struct.pack(">I", 0x12808000)
    chosen["linux,initrd-end"] = struct.pack(">I", 0x12808000 + len(initrd_bytes))
    dtb = runtime / "fixture.dtb"
    dtb.write_bytes(tree.encode())
    return payload, dtb


def qmp_quit(path, dump=None):
    """Optionally save the final DTB region to `dump`, then quit QEMU."""
    commands = [("qmp_capabilities", None)]
    if dump:
        commands.append(("human-monitor-command",
                         {"command-line": f'pmemsave {FINAL_DTB:#x} {FINAL_DTB_SPACE:#x} "{dump}"'}))
    commands.append(("quit", None))
    with socket.socket(socket.AF_UNIX) as sock:
        sock.settimeout(5)
        sock.connect(str(path))
        stream = sock.makefile("rwb", buffering=0)
        assert "QMP" in json.loads(stream.readline())
        for name, arguments in commands:
            request = {"execute": name}
            if arguments: request["arguments"] = arguments
            stream.write(json.dumps(request).encode() + b"\n")
            while True:
                result = json.loads(stream.readline())
                if "error" in result: raise RuntimeError(f"QMP: {result['error']}")
                if "return" in result: break


def verify_dma_removal(source, dump):
    """The ROM drops SDMA `dmas`/`dma-names` (D-92) and keeps everything else."""
    blob = dump.read_bytes()
    final = Tree(blob[:struct.unpack_from(">I", blob, 4)[0]])
    original = Tree(source)
    sdma = [props["phandle"] for props in original.nodes.values()
            if b"fsl,imx6q-sdma\0" in props.get("compatible", b"") and "phandle" in props]
    assert len(sdma) == 1, "fixture DTB must have one SDMA node with a phandle"
    removed = 0
    for path, props in original.nodes.items():
        kept = final.nodes[path]
        dmas = props.get("dmas", b"")
        if dmas[:4] == sdma[0]:
            assert "dmas" not in kept and "dma-names" not in kept, f"{path} still requests SDMA"
            removed += 1
            props = {k: v for k, v in props.items() if k not in ("dmas", "dma-names")}
        if path not in ("/chosen", "/memory", "/memory@10000000"):
            assert kept == props, f"{path} changed beyond the DMA properties"
    assert removed >= 3, "expected eCSPI and UART SDMA consumers in the fixture DTB"
    return removed


def verify_entry(path):
    trace = path.read_text()
    registers = re.search(r"R00=([0-9a-f]+) R01=([0-9a-f]+) R02=([0-9a-f]+)", trace)
    pc = re.search(r"R15=([0-9a-f]+)", trace)
    psr = re.search(r"PSR=([0-9a-f]+)", trace)
    assert registers and tuple(int(v, 16) for v in registers.groups()) == (0, 0xffffffff, FINAL_DTB)
    assert pc and int(pc[1], 16) == 0x10008000
    # ARM state, IRQ/FIQ masked, Supervisor mode.
    assert psr and int(psr[1], 16) & 0xff == 0xd3


def run(qemu, firmware, slot, payload, dtb, runtime, timeout):
    append = f"console=ttymxc0,115200 ro dgl_env_probe=slot{slot}"
    expected_args = f"root=/dev/sda{slot} rootwait {append} ts-silo=1 sata_retries=0 earlycon"
    base = runtime / f"slot{slot}.raw"
    subprocess.run([sys.executable, str(ROOT / "tests/embedrunner/imx6-sata/disk-fixtures.py"), str(base),
                    "--linux-fixture", "--slot", str(slot), "--cmdline-append", append, "--payload2", str(payload), "--payload3", str(payload),
                    "--dtb2", str(dtb), "--dtb3", str(dtb)], check=True, timeout=60)
    before = hashlib.file_digest(base.open("rb"), "sha256").hexdigest()
    disk = runtime / f"slot{slot}.qcow2"
    subprocess.run([str(qemu.parent / "qemu-img"), "create", "-q", "-f", "qcow2", "-F", "raw", "-b", str(base), str(disk)], check=True, timeout=30)
    backing = {"driver": "raw", "node-name": "base", "read-only": True,
               "file": {"driver": "file", "filename": str(base), "read-only": True}}
    block = {"driver": "qcow2", "node-name": "sata", "backing": "base", "file": {"driver": "file", "filename": str(disk)}}
    qmp = runtime / f"qmp{slot}"
    argv = [str(qemu), "-M", "sabrelite,dgl-sata=on", "-m", "1G", "-smp", "4", "-accel", "tcg,thread=single",
            "-icount", "shift=3,sleep=off", "-nodefaults", "-display", "none", "-monitor", "none", "-serial", "stdio", "-nic", "none", "-no-reboot",
            "-device", f"loader,file={firmware},addr=0,force-raw=on", "-qmp", f"unix:{qmp},server=on,wait=off",
            "-blockdev", json.dumps(backing), "-blockdev", json.dumps(block), "-device", "ide-hd,bus=ide.0,drive=sata"]
    OUTPUT.mkdir(parents=True, exist_ok=True)
    trace = OUTPUT / f"entry-slot{slot}.trace"
    trace.unlink(missing_ok=True)
    argv.extend(["-d", "cpu,in_asm", "-dfilter", "0x10008000+0x4", "-D", str(trace)])
    output = bytearray()
    started = time.monotonic()
    proc = subprocess.Popen(argv, stdin=subprocess.DEVNULL, stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
    try:
        deadline = time.monotonic() + timeout
        with selectors.DefaultSelector() as selector:
            selector.register(proc.stdout, selectors.EVENT_READ)
            while time.monotonic() < deadline:
                for key, _ in selector.select(min(0.1, max(0, deadline - time.monotonic()))):
                    data = os.read(key.fileobj.fileno(), 65536)
                    if data: output.extend(data)
                    else: selector.unregister(key.fileobj)
                lines = {line.rstrip(b"\r") for line in bytes(output).splitlines()}
                if b"DGL_LINUX_FIXTURE_OK" in lines: break
                if b"DGL_LINUX_FAIL_" in output: raise AssertionError("guest reported fixture failure")
                if proc.poll() is not None and not selector.get_map(): raise AssertionError(f"QEMU exited {proc.returncode}")
            else: raise AssertionError("Linux marker timeout")
        required = {f"DGL_ROOT_DEVICE:/dev/sda{slot}".encode(), f"DGL_ROOT_SLOT_{slot}".encode(), b"DGL_LINUX_FIXTURE_OK"}
        assert ("DGL_CMDLINE:" + expected_args).encode() in lines, "environment bootargs differ"
        assert required <= lines, f"missing proof {required - lines}"
        assert f"DGL_ROOT_SLOT_{5-slot}".encode() not in lines, "wrong slot marker"
        elapsed = time.monotonic() - started
        dump = runtime / f"final-dtb-slot{slot}.bin"
        qmp_quit(qmp, dump)
        assert proc.wait(timeout=5) == 0, "QMP quit failed"
        verify_entry(trace)
        removed = verify_dma_removal(dtb.read_bytes(), dump)
        assert hashlib.file_digest(base.open("rb"), "sha256").hexdigest() == before, "base disk changed"
        print(f"slot {slot}: reached executed SATA root marker in {elapsed:.3f}s; ARM entry, "
              f"immutable base and {removed} SDMA DMA requests removed verified")
    except BaseException:
        sys.stderr.write(output.decode("utf-8", "replace")[-20000:])
        raise
    finally:
        (OUTPUT / f"boot-linux-slot{slot}.log").write_bytes(output)
        if proc.poll() is None: proc.kill(); proc.wait()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--qemu", type=Path, default=ROOT / "build/qemu-build/qemu-system-aarch64")
    parser.add_argument("--firmware", type=Path, required=True)
    parser.add_argument("--timeout", type=float, default=120)
    args = parser.parse_args()
    if not 0 < args.timeout <= 180: parser.error("timeout must be in (0, 180]")
    with tempfile.TemporaryDirectory(prefix="dgl-linuxboot-", dir="/tmp") as temp:
        runtime = Path(temp)
        payload, dtb = build_payload(runtime)
        for slot in (2, 3): run(args.qemu.resolve(), args.firmware.resolve(), slot, payload, dtb, runtime, args.timeout)
    return 0


if __name__ == "__main__":
    sys.exit(main())
