#!/usr/bin/env python3
"""Exercise APBH with pinned unmodified Debian MXS DMA and GPMI drivers."""

import argparse
import hashlib
import lzma
import os
import re
import selectors
import subprocess
import sys
import tarfile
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

VERSION = "6.12.113+deb13-armmp"
DEBIAN_HASH = "39b7df1f9651a80065340822148761b2afc581712c6dc694b042561b4432134d"
ALPINE_HASH = "dc1ddfaf03ede4be79ad7475490f6b7859dbcbbbbb85150aa1ee013b4bc2f0c1"
KERNEL = f"./boot/vmlinuz-{VERSION}"
CONFIG = f"./boot/config-{VERSION}"
DTB = f"./usr/lib/linux-image-{VERSION}/imx6q-sabrelite.dtb"
GPMI = (f"./usr/lib/modules/{VERSION}/kernel/drivers/mtd/nand/raw/"
        "gpmi-nand/gpmi-nand.ko.xz")

INIT = r"""#!/bin/sh
fail() { echo "DGL_APBH_FAIL $*"; exec /bin/sh; }
mount -t proc proc /proc || fail proc
mount -t sysfs sysfs /sys || fail sysfs
mount -t devtmpfs devtmpfs /dev || fail devtmpfs
insmod /modules/gpmi-nand.ko || fail module
test -c /dev/mtd0 || fail mtd
test "$(cat /sys/class/mtd/mtd0/name)" = gpmi-nand || fail binding
irq_count() { awk '$NF == "mxs-dma" {print $2}' /proc/interrupts; }

before=$(irq_count)
busybox nanddump -n -l 2048 -f /before /dev/mtd0 || fail erased-read
cmp /before /erased || fail erased-data
busybox nandwrite -n /dev/mtd0 /pattern || fail raw-write
busybox nanddump -n -l 2048 -f /after /dev/mtd0 || fail raw-read
cmp /after /pattern || fail raw-data
after=$(irq_count)
test "$after" -gt "$before" || fail irq
echo "DGL_APBH_IRQS $before $after"

dd if=/pattern of=/dev/mtd0 bs=2048 count=1 seek=1 || fail ecc-write
dd if=/dev/mtd0 of=/ecc bs=2048 count=1 skip=1 || fail ecc-read
cmp /ecc /pattern || fail ecc-data

if busybox nandwrite -n -s 131072 /dev/mtd0 /pattern >/error 2>&1; then
    fail expected-write-error
fi
cat /error
grep -q 'I/O error' /error || fail wrong-write-error
busybox nanddump -n -s 131072 -l 2048 -f /failed /dev/mtd0 || fail failed-page-read
cmp /failed /erased || fail failed-page-changed
echo DGL_APBH_WRITE_ERROR_OK
echo DGL_APBH_LINUX_OK
exec /bin/sh
"""


def verify_hash(path, expected):
    with path.open("rb") as stream:
        if hashlib.file_digest(stream, "sha256").hexdigest() != expected:
            raise ValueError(f"binary fixture checksum mismatch: {path}")


def extract_debian(package):
    needed = {KERNEL, CONFIG, DTB, GPMI}
    blobs = {}
    with subprocess.Popen(["ar", "p", str(package), "data.tar.xz"],
                          stdout=subprocess.PIPE) as archive:
        with tarfile.open(fileobj=archive.stdout, mode="r|xz") as tar:
            for member in tar:
                if member.name in needed:
                    with tar.extractfile(member) as stream:
                        blobs[member.name] = stream.read()
        if archive.wait(timeout=10) != 0:
            raise RuntimeError("Debian archive extraction failed")
    if needed != blobs.keys():
        raise RuntimeError(f"missing Debian files: {needed - blobs.keys()}")
    return blobs


def build_fixture(runtime, package, alpine):
    verify_hash(package, DEBIAN_HASH)
    verify_hash(alpine, ALPINE_HASH)
    assets = extract_debian(package)
    config = set(assets[CONFIG].splitlines())
    required = {b"CONFIG_MXS_DMA=y", b"CONFIG_MTD_NAND_GPMI_NAND=m"}
    if not required <= config:
        raise ValueError(f"missing Debian kernel configuration: {required - config}")
    kernel = runtime / "zImage"
    kernel.write_bytes(assets[KERNEL])
    dtb = runtime / "fixture.dtb"
    tree = Tree(assets[DTB])
    tree.nodes["/soc/nand-controller@112000"]["status"] = b"okay\0"
    dtb.write_bytes(tree.encode())

    overlay = runtime / "overlay"
    (overlay / "modules").mkdir(parents=True)
    (overlay / "modules/gpmi-nand.ko").write_bytes(lzma.decompress(assets[GPMI]))
    (overlay / "init").write_text(INIT)
    (overlay / "pattern").write_bytes(bytes(range(256)) * 8)
    (overlay / "erased").write_bytes(b"\xff" * 2048)
    initrd = runtime / "initramfs.gz"
    subprocess.run([sys.executable, "-I", str(CATALOG / "device-tests/tools/mkinitramfs.py"),
                    str(alpine), str(overlay), str(initrd)], check=True, timeout=60)
    return kernel, dtb, initrd


def run_guest(qemu, kernel, dtb, initrd, log, timeout):
    argv = [
        str(qemu), "-M", "dgl-imx6-apbh-test", "-m", "1G", "-smp", "1",
        "-accel", "tcg,thread=single", "-icount", "shift=3,sleep=off",
        "-nodefaults", "-display", "none", "-monitor", "none",
        "-serial", "stdio", "-nic", "none", "-no-reboot",
        "-kernel", str(kernel), "-dtb", str(dtb), "-initrd", str(initrd),
        "-append", "console=ttymxc0,115200 rdinit=/init loglevel=7",
    ]
    output = bytearray()
    with subprocess.Popen(argv, stdin=subprocess.DEVNULL, stdout=subprocess.PIPE,
                          stderr=subprocess.STDOUT) as proc:
        try:
            with selectors.DefaultSelector() as selector:
                selector.register(proc.stdout, selectors.EVENT_READ)
                deadline = time.monotonic() + timeout
                while time.monotonic() < deadline:
                    for key, _ in selector.select(min(0.2, max(0, deadline - time.monotonic()))):
                        chunk = os.read(key.fileobj.fileno(), 65536)
                        if not chunk:
                            raise RuntimeError(f"QEMU exited before success marker: {proc.poll()}")
                        output.extend(chunk)
                    failure = re.search(rb"DGL_APBH_FAIL ([^\r\n]+)[\r\n]", output)
                    if failure:
                        raise RuntimeError(f"guest reported APBH fixture failure: {failure[1].decode()}")
                    if b"end Kernel panic" in output:
                        raise RuntimeError("Linux panicked during APBH fixture")
                    if b"DGL_APBH_LINUX_OK\r\n" in output or b"DGL_APBH_LINUX_OK\n" in output:
                        break
                else:
                    raise TimeoutError("APBH Linux fixture marker timeout")
            irq = re.search(rb"DGL_APBH_IRQS (\d+) (\d+)", output)
            markers = [b"mxs-dma 110000.dma-controller: initialized",
                       b"gpmi-nand 112000.nand-controller: driver registered",
                       b"DGL_APBH_WRITE_ERROR_OK"]
            if not irq or int(irq[2]) <= int(irq[1]) or any(m not in output for m in markers):
                raise RuntimeError("missing driver binding, APBH interrupt or write error proof")
            print(f"APBH raw NAND round-trip and write error passed. IRQs {int(irq[1])} → {int(irq[2])}.")
        finally:
            log.write_bytes(output)
            if proc.poll() is None:
                proc.terminate()
                try:
                    proc.wait(timeout=5)
                except subprocess.TimeoutExpired:
                    proc.kill()
                    proc.wait()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--qemu", type=Path, default=ROOT / "build/qemu-build/qemu-system-aarch64")
    parser.add_argument("--debian", type=Path, default=PRODUCT / "build/linux-driver-research/debian-armmp.deb")
    parser.add_argument("--alpine", type=Path, default=PRODUCT / "build/linux-driver-research/alpine-armv7.tar.gz")
    parser.add_argument("--log", type=Path, default=ROOT / "build/imx6q-apbh-linux.log")
    parser.add_argument("--timeout", type=float, default=90)
    args = parser.parse_args()
    if not 0 < args.timeout <= 180:
        parser.error("timeout must be in (0, 180]")
    with tempfile.TemporaryDirectory(prefix="dgl-apbh-linux-") as temp:
        kernel, dtb, initrd = build_fixture(Path(temp), args.debian, args.alpine)
        run_guest(args.qemu.resolve(), kernel, dtb, initrd, args.log, args.timeout)


if __name__ == "__main__":
    main()
