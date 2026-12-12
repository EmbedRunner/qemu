#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Force the WFI/accounting interleaving before and after the DGL-92 fix.

Requires exclusive access to an already built QEMU source/build pair. Restores
the production patch and removes all instrumentation, even when a check fails.
"""
import argparse
import os
from pathlib import Path
import re
import signal
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[2]
FIX_SUBJECT = "Original-patch: 0003-tcg-defer-idle-warp-until-icount-is-published.patch"
GAP = ROOT / "tests/embedrunner/icount-wfi-account-gap.patch"


def command(args, **kwargs):
    return subprocess.run(args, check=True, cwd=ROOT, **kwargs)


def patch_command(args):
    # Finish an atomic git-apply before delivering a requested interruption.
    old = signal.pthread_sigmask(signal.SIG_BLOCK, {signal.SIGINT, signal.SIGTERM})
    try:
        return command(args)
    finally:
        signal.pthread_sigmask(signal.SIG_SETMASK, old)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--source", type=Path, default=ROOT)
    parser.add_argument("--build", type=Path, default=ROOT / "build/qemu-build")
    parser.add_argument("--product-dir", type=Path, required=True)
    parser.add_argument("--cli", type=Path)
    parser.add_argument("--firmware", type=Path)
    parser.add_argument("--timeout", type=int, default=75, help="CLI run duration in seconds")
    args = parser.parse_args()
    args.source, args.build, args.product_dir = (p.resolve() for p in
                                                 (args.source, args.build, args.product_dir))
    args.cli = (args.cli or args.product_dir / "target/debug/embedrunner").resolve()
    source_git = ["git", "-C", str(args.source)]
    fix_commit = command(source_git + ["log", "-1", "--format=%H", "--fixed-strings", f"--grep={FIX_SUBJECT}"],
                         stdout=subprocess.PIPE, text=True).stdout.strip()
    if not fix_commit:
        raise SystemExit("The QEMU source history must include the EmbedRunner WFI fix commit.")
    with tempfile.TemporaryDirectory() as directory:
        fix = Path(directory) / "wfi-fix.patch"
        with fix.open("wb") as patch:
            command(source_git + ["show", "--format=", "--binary", fix_commit], stdout=patch)
        run(args, fix)


def run(args, fix):
    qemu = args.build / ("qemu-system-aarch64.exe" if os.name == "nt" else "qemu-system-aarch64")
    firmware = args.firmware or (
        args.product_dir / "device-tests/firmware/target/thumbv7em-none-eabihf/release/tmp105"
    )
    firmware = firmware.resolve()
    image = args.product_dir / "build/linux-uart-test"
    for path in (args.cli, qemu, firmware, args.build / "build.ninja", image / "Image",
                 image / "initramfs.cpio.gz"):
        if not path.is_file():
            raise SystemExit(f"required build input missing: {path}")
    if os.name != "posix":
        raise SystemExit("this local regression runner requires POSIX process groups")
    source_line = next((line.removeprefix("SRC_PATH=") for line in
                        (args.build / "config-host.mak").read_text().splitlines()
                        if line.startswith("SRC_PATH=")), "")
    if not source_line or Path(source_line).resolve() != args.source:
        raise SystemExit("build directory is configured for a different source tree")
    git = ["git", "-C", str(args.source), "apply"]
    command(git + ["--reverse", "--check", str(fix)])
    command(git + ["--check", str(GAP)])
    logs = ROOT / "build"
    logs.mkdir(parents=True, exist_ok=True)

    def interrupted(signum, _frame):
        raise KeyboardInterrupt(f"signal {signum}")

    previous_term = signal.signal(signal.SIGTERM, interrupted)
    try:
        for name, baseline in (("before", True), ("after", False)):
            if baseline:
                patch_command(git + ["--reverse", str(fix)])
            patch_command(git + [str(GAP)])
            command(["ninja", "-C", str(args.build)], stdout=subprocess.DEVNULL)
            env = os.environ.copy()
            env.update(DGL_QEMU=str(qemu), DGL_TEST_WFI_ACCOUNT_GAP="1")
            proc = subprocess.Popen(
                [str(args.cli), "run", "fixtures/linux/stm32-uart.kdl", "--kernel", f"mcu={firmware}",
                 "--timeout", str(args.timeout)],
                cwd=args.product_dir, env=env, stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                text=True, start_new_session=True,
            )
            try:
                output, _ = proc.communicate(timeout=args.timeout + 60)
            finally:
                # Descendants may survive an unexpectedly exited group leader.
                try:
                    os.killpg(proc.pid, signal.SIGTERM)
                except ProcessLookupError:
                    pass
                try:
                    proc.wait(timeout=5)
                except subprocess.TimeoutExpired:
                    pass
                finally:
                    try:
                        os.killpg(proc.pid, signal.SIGKILL)
                    except ProcessLookupError:
                        pass
                    proc.wait()
            (logs / f"icount-wfi-{name}.log").write_text(output)
            if proc.returncode or "uart relay: temp = 21.5 C" not in output:
                raise RuntimeError(f"{name}: simulation did not complete the sensor exchange")
            late = re.search(r"first late time-grant arrival: node (\S+) mode \S+, "
                             r"boundary (\d+) ns, engine (\d+) ns \((\d+) ns late\)", output)
            if baseline:
                gap = re.search(r"\[([^]]+)\] DGL_WARP_GAP pending=(\d+) before=(\d+) "
                                r"after=(\d+) stale_delta=(\d+)", output)
                if not gap or not late:
                    raise RuntimeError("baseline did not exercise the stale warp interleaving")
                pending, before, after, delta = map(int, gap.groups()[1:])
                boundary, engine, overshoot = map(int, late.groups()[1:])
                if (gap[1] != late[1] or gap[1] != "gateway"
                        or after - before != pending * 8 or overshoot != pending * 8
                        or before + delta != boundary or after + delta != engine):
                    raise RuntimeError("baseline late arrival did not match unpublished instructions")
                print(f"baseline: {pending} unpublished instructions caused {overshoot} ns late", flush=True)
            elif (late or "DGL_WARP_GAP" in output
                  or not re.search(r"\[gateway\] DGL_WFI_GAP pending=[1-9]\d*\b", output)):
                raise RuntimeError("fixed run did not block the exercised unpublished WFI window")
            else:
                print("fixed: widened WFI window, sensor exchange complete, zero late arrivals", flush=True)
            patch_command(git + ["--reverse", str(GAP)])
            if baseline:
                patch_command(git + [str(fix)])
    finally:
        previous_int = signal.signal(signal.SIGINT, signal.SIG_IGN)
        signal.signal(signal.SIGTERM, signal.SIG_IGN)
        def applied(patch):
            return subprocess.run(git + ["--reverse", "--check", str(patch)], cwd=ROOT,
                                  stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL).returncode == 0
        try:
            # Probe actual state: an interrupt can arrive just after apply succeeds.
            if applied(GAP):
                command(git + ["--reverse", str(GAP)])
        finally:
            try:
                if not applied(fix):
                    command(git + [str(fix)])
            finally:
                try:
                    command(["ninja", "-C", str(args.build)], stdout=subprocess.DEVNULL)
                finally:
                    signal.signal(signal.SIGINT, previous_int)
                    signal.signal(signal.SIGTERM, previous_term)


if __name__ == "__main__":
    main()
