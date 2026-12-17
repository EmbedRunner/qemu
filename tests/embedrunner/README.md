# EmbedRunner engine tests

Build the patched engine with [`scripts/build-embedrunner.sh`](../../scripts/build-embedrunner.sh).
The test runners default to `build/qemu-build/qemu-system-aarch64`. Use
`DGL_QEMU` or the runner's `--qemu` option where available to test another build.
The SATA register test accepts the engine binary as its first argument.

The APBH and SATA Linux fixture tests use guest inputs and helper scripts from
an EmbedRunner product checkout. Set `EMRUN_PRODUCT_DIR` to that checkout for
those tests and the SATA register test. Output logs stay under this tree's `build/`.
The reset ROM tests and fixture build modes are described in the
[i.MX6Q firmware guide](../../firmware/imx6q-disk/README.md).

## STM32 USART migration

Run `python3 tests/embedrunner/stm32-usart-migration.py` from the engine
checkout. It sends a byte over USART1 on a Netduino Plus 2, migrates before
the guest can read it, then checks the configuration, pending receive data
and interrupt at the destination.

## Cortex-M stopped clock and level NMI

From the EmbedRunner product checkout, run:

```sh
cargo bootstrap dev-env bash -c 'python3 "$EMRUN_QEMU_TESTS/cortex-m-clock/check.py"'
```

The test builds a small Cortex-M3 guest and a native link peer with Cargo,
Clang and the Rust toolchain linker. It stops the CPU clock in an MMIO reply,
uses an independent virtual timer to assert an NMI while stopped, and migrates
before restoring the clock.
It also checks that clock recovery preserves WFE, deep-sleep and RUN holds,
and exercises the default behavior with a zero rate and the existing NMI input.

## Cortex-M wake delay

From the EmbedRunner product checkout, run:

```sh
cargo bootstrap dev-env bash -c 'python3 "$EMRUN_QEMU_TESTS/cortex-m-sleep-wake/check.py"'
```

A Cortex-M33 guest measures the selected virtual wake delay using SysTick.
The regression covers WFI, WFE, SLEEPONEXIT, waits skipped by an already
pending wake, and migration after the wake interrupt has been cleared.
It checks local timer dispatch with fixed icount, fallback for earlier or
coincident SysTick deadlines, and execution with host sleep or a connected
debugger. A standalone guest also checks its interrupt count and delay in
record and replay modes. Dispatch assertions use QEMU's log trace backend.

## WFI instruction-accounting regression

`icount-wfi-regression.py` is a local integration check for DGL-92. It needs the
normal CLI, TMP105 firmware, catalog PL011 image and production QEMU build. Run it with
exclusive access to the QEMU source/build directories; no other simulation or
build may use that QEMU binary during the check.

```sh
cargo bootstrap dev-env bash -c '
    python3 "$EMRUN_QEMU_TESTS/icount-wfi-regression.py" \
        --build "$DGL_QEMU_BUILD_DIR" --product-dir "$EMRUN_PRODUCT_WORKSPACE" \
        --cli "$EMRUN_PRODUCT_TARGET_DIR/debug/embedrunner"
'
```

The test-only patch widens two existing windows: after a WFI has set `halted` but
before the vCPU publishes its final instruction count, and after the main thread
calculates a warp delta but before it applies that delta. It does not change guest
instructions, deadlines or clock values. At most 128 WFI exits are delayed; the
production build has no test environment hook or added delay.

The runner first reverses the WFI fix from the downstream Git history and requires a late arrival equal
to the unpublished instruction count times 8 ns (`icount shift=3`). It then restores
the fix and requires the same widened WFI window to make forward progress without
a stale warp or late arrival. Both runs must deliver the sensor reading to Linux.
Logs are `build/icount-wfi-before.log` and `build/icount-wfi-after.log`. The source
and binary are restored to production in `finally`, including on a failed check,
Ctrl-C or SIGTERM. After an uncatchable termination, restore the downstream source checkout and rerun `scripts/build-embedrunner.sh` before
using that build directory.
The forced interleaving is a race regression, not a throughput benchmark.

The longer uninstrumented check remains available separately:

```sh
DGL_LATE_RUNS=50 DGL_LATE_IDLE_MS=5000 CARGO_INCREMENTAL=0 \
    cargo test -p emrun-core --test mvp_two_node_qemu \
    late_arrivals_after_mcu_exit_diagnostic -- --ignored --nocapture
```

It now asserts zero late arrivals. Before the fix, 50 runs observed three identical
2,008 ns overshoots across 13,345,951 post-MCU-exit solo grants. Instrumentation
showed 251 final WFI-path instructions being published after a stale warp delta
was calculated, exactly accounting for the 2,008 ns error.
