#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Check M33 IDAU, CPU bus faults, and revocation of translated RAM access."""
import json
import os
from pathlib import Path
import subprocess
import tempfile

HERE = Path(__file__).resolve().parent


def prepare(work, sdk, regions):
    host = next(line[6:] for line in subprocess.check_output(
        ["rustc", "-vV"], text=True).splitlines() if line.startswith("host: "))
    sysroot = Path(subprocess.check_output(
        ["rustc", "--print", "sysroot"], text=True).strip())
    lld = os.environ.get(
        "DGL_ARM_LLD", sysroot / "lib/rustlib" / host / "bin/rust-lld")
    cc = os.environ.get("DGL_ARM_CLANG", "clang")
    script = work / "guest.ld"
    script.write_text("ENTRY(start)\nSECTIONS { .text 0 : { *(.text*) } }\n")
    subprocess.run([cc, "--target=arm-none-eabi", "-mcpu=cortex-m33", "-mthumb",
                    f"-DEXPECTED_SAU_REGIONS={regions}",
                    "-c", HERE / "guest.S", "-o", work / "guest.o"], check=True)
    subprocess.run([lld, "-flavor", "gnu", "-T", script, work / "guest.o",
                    "-o", work / "guest.elf"], check=True)
    manifest = work / "Cargo.toml"
    bridge_path = json.dumps(str(HERE / "bridge.rs"))
    transport_path = json.dumps(str(sdk / "crates/emrun-transport"))
    manifest.write_text(
        "[package]\nname = 'cortex-m-protection-peer'\n"
        "version = '0.1.0'\nedition = '2024'\n"
        "[[bin]]\nname = 'cortex-m-protection-peer'\n"
        f"path = {bridge_path}\n"
        f"[dependencies]\nemrun-transport = {{path = {transport_path}}}\n")
    subprocess.run(["cargo", "build", "--quiet", "--offline",
                    "--manifest-path", manifest,
                    "--target-dir", work / "target"], check=True)


def check(binary, work, regions):
    fit = {} if regions is None else {"sau-regions": regions}
    node = work / "node.json"
    node.write_text(json.dumps({
        "format": "digilator-node", "version": 1, "node": "protection",
        "cpu": {"path": "cpu", "type": "armv7m", "properties": {
            "cpu-type": "cortex-m33-arm-cpu", "num-irq": 8, **fit}},
        "arena": {"size": 0x20000, "memories": [
            {"path": "flash", "base": 0, "offset": 0,
             "size": 0x10000, "read_only": True},
            {"path": "sram", "base": 0x20000000, "offset": 0x10000,
             "size": 0x10000, "read_only": False}]},
        "idau": [
            {"base": 0x20003020, "size": 0x20, "secure": True},
            {"base": 0xe0000000, "size": 0x20000000, "exempt": True}],
        "memory_permissions": [
            {"base": 0x20000404, "size": 4, "rights": 0x37},
            {"base": 0x20003000, "size": 0x1000, "rights": 0x3e}],
        "devices": [], "crossings": [], "wires": [],
        "proxy_regions": [
            {"id": 0, "base": 0x40000000, "size": 0x400, "aliases": [0x40001000]},
            {"id": 1, "base": 0xe0082400, "size": 0x400},
            {"id": 2, "base": 0x60000000, "size": 0x400,
             "aliases": [0x60001000], "split_word_pairs": True}],
    }))
    link = f"emrun-protect-{os.getpid()}"
    with subprocess.Popen([work / "target/debug/cortex-m-protection-peer", link],
                          stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                          text=True) as peer:
        assert peer.stdout.readline().strip() == "ready"
        try:
            result = subprocess.run(
                [binary, "-machine", f"dgl-node,desc={node},link={link}",
                 "-display", "none", "-serial", "none", "-nodefaults",
                 "-kernel", work / "guest.elf", "-icount", "shift=3,sleep=off",
                 "-semihosting-config", "enable=on,target=native", "-d", "int"],
                timeout=10, capture_output=True, text=True)
        finally:
            peer.stdin.close()
            peer.wait(timeout=10)
        assert peer.returncode == 0, (result.returncode, result.stderr)
        assert result.returncode == 0, (result.returncode, result.stderr)


def main():
    binary = Path(os.environ["DGL_QEMU"]).resolve()
    sdk = Path(os.environ.get("EMRUN_SDK_DIR") or HERE.parents[3] / "sdk").resolve()
    with tempfile.TemporaryDirectory(dir="/tmp") as directory:
        work = Path(directory)
        for regions in (None, 3):
            prepare(work, sdk, 8 if regions is None else regions)
            check(binary, work, regions)
    print("PASS M33 attribution, CPU permissions, denied MMIO alias and paired transfers")


if __name__ == "__main__":
    main()
