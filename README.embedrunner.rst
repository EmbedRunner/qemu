EmbedRunner QEMU engine
========================

This downstream branch starts at upstream QEMU ``v11.1.3``. Its first
18 commits import the product's QEMU patches and bridge from EmbedRunner
revision ``00806093b498170f27c751d810637750bba06081``. The original filenames
are recorded in the commit messages. Engine development takes place on the
``embedrunner/v11.1.3`` branch. The fork's ``master`` follows upstream QEMU.

Build
-----

Check out EmbedRunner SDK at the commit in ``hw/embedrunner/SDK_REVISION``.
The engine build verifies the tracked C header against that revision and
links the static library built from the same checkout. The i.MX6Q reset ROM
is compiled locally from ``firmware/imx6q-disk`` using Clang and LLD.

::

    EMRUN_SDK_DIR=/path/to/embedrunner-sdk scripts/build-embedrunner.sh

Set ``EMRUN_QEMU_MODE=dev`` to build against an SDK working tree. This
stages its header and static library together, including local edits.
The default build mode checks the pinned SDK revision.

The default binary is ``build/qemu-build/qemu-system-aarch64``. Set
``DGL_QEMU_BUILD_DIR`` for another output directory or ``DGL_QEMU_TARGETS``
for another target list. QEMU's usual host build dependencies also apply.

Engine tests are in ``tests/embedrunner``. See ``tests/embedrunner/README.md``
for the product fixtures used by the Linux and WFI integration tests.

Licenses
--------

EmbedRunner's QEMU bridge code and changes follow the GPL-2.0-or-later terms
of this QEMU tree. The vendored ``hw/embedrunner/dgl_link.h`` and the SDK
static library use the MIT option of their MIT OR Apache-2.0 license when
linked into QEMU. The header and reset ROM use the MIT and Apache-2.0
license texts included in ``firmware/imx6q-disk``.

Patch inventory
---------------

* DGL-285, D-189 integration, gated RAM views. Version 5 descriptions
  can expose a writable slice of the shared arena above an MMIO proxy.
  The native controller supplies its enable level. The bridge restores the
  levels with the machine and invalidates writes to backing memory even
  when a view is hidden. No STM32 register decoding lives in the bridge.

Cortex-M qualification and controlled memory (D-130 tracking rule):

* DGL-195.1.31.1.1 and .7.1, D-161 CPU exception, 5d020b8853.
  Respect implemented priority bits and an absent MPU.
* DGL-195.1.31.1.2, D-161 CPU exception, 7db3368b4b.
  Include partial interrupt blocks in ICTR.
* DGL-195.1.31.7.2, D-162 integration, 4a9b02128d.
  Use the protocol 13 header for controlled memory events.
* DGL-195.1.31.7.2, D-162 integration, managed memory stores.
  Route stores and opt-in errors through the link, with direct reads from
  the shared backing and one-time firmware initialization.
* DGL-195.1.31.7.2, D-162 integration, managed memory read stalls.
  Suspend only the vCPU that reaches a busy region and retry the access
  after the native release event. Save the pending stalls in snapshots.
* DGL-195.1.31.7.3, D-162 integration, Cortex-M warm-reset input.
  Reuse the subsystem reset path after the native reset controller's pulse.
* DGL-195.1.31.7.3, D-162 integration, warm reset under icount.
  Service the queued subsystem reset before idle clock advancement.
* DGL-195.1.31.7.1, D-161 CPU exception, snapshot validation.
  Accept the reset value of MPU_RNR on an M-profile CPU with no MPU.
* DGL-195.1.31.7.2, D-162 integration, paused flash access.
  Inhibit virtual-time warp during a pending VM stop so snapshots retain
  a stalled fetch and its scheduled completion at the requested time.
* DGL-195.1.31.2.1 and .7.3, D-162 integration, 810df6aff7.
  Use the protocol 14 header for native boot-map selection.
* DGL-195.1.31.2.1 and .7.3, D-162 integration, boot mapping and read policy.
  Select Cortex-M reset vectors and the zero alias from the native event.
  Preserve boot memory across resets, fault managed CPU reads when requested,
  and restore the active map and read policy from snapshots.
* DGL-195.1.31.2.1, D-162 integration, cold boot ordering.
  Wait for the native boot map before running a selectable boot. Incoming
  migration restores its saved boot map without waiting for cold effects.
* DGL-195.1.31.1.7, D-161 CPU properties, CPUID and SysTick calibration.
  An armv7m container can specify the CPUID variant and revision nibbles
  and a fixed SysTick CALIB value. Unset properties retain the CPU model's
  CPUID and derive CALIB from the reference clock.
* Cortex-M RUN input ordering.
  Apply the initial hold together with cold boot vectors before execution,
  and recheck the hold before a queued CPU release.
* Cortex-M sleep handoff.
  The opt-in Armv7M sleep interface makes SCR.SLEEPDEEP writable and exposes
  wait entry, context hold, event delivery and nominated NVIC wake inputs
  through GPIO lines. The power controller chooses clocks and wake policy.
  The wait and pending wake state are migrated with the CPU container.
* Cortex-M stopped clock and NMI inputs.
  The opt-in stop-on-no-cpu-clock property stops TCG execution at a zero
  CPU clock rate. Virtual timers remain live and the CPU resumes its
  previous context when the clock returns. The separate level-nmi input
  re-pends on exception return while high.
* DGL-195.1.31.1.4, Armv7-M lockup and reset recovery.
  Allow NMI to preempt priority -1 lockup and retain both lockup states
  across snapshots. Priority -2 lockup waits for reset.
* DGL-195.1.31.7.4, D-100 CPU integration, M-profile TXEV output.
  A connected core reports each SEV through a GPIO pulse. The native
  receiver handles pin selection and physical timing.
* DGL-195.1.31.1.8, D-170 CPU integration, guest Armv7-M CoreSight.
  Optional comparator counts expose DWT register and HCLK-time cycle
  counting, data address watchpoints, FPBv1 code breakpoints and
  DebugMonitor on the guest CPU. Host debug events retain precedence.
  The debug-power input distinguishes a Local reset from debug domain
  power loss. Snapshots retain the registers and rebuild the comparator
  registrations. The literal comparator registers provide storage only.
  Flash patch remapping, halting debug, and trace packet generation and
  transport are outside this model.
* DGL-195.1.31.9.30.4, Cortex-M3 SVC exception ordering.
  The ``armv7m`` property ``erratum-740455`` lets an unmapped return PC
  pend an instruction BusFault with SVC. It inspects the address map on
  selected SVCs only. MPU permissions and mapped device failures are
  outside this model.
* DGL-195.1.31.9.30.2, D-100 CPU integration and D-169 opt-in.
  The ``armv7m`` property ``erratum-563915`` suppresses exception entry and
  return events while preserving the explicit event and SEVONPEND paths.
* DGL-195.1.31.9.30.6, D-100 CPU integration and D-169 opt-in.
  The ``armv7m`` property ``erratum-463764`` can stall an interrupted
  handler after a nested return-only BX under SLEEPONEXIT. A preempting
  interrupt releases the stall. Save state retains pending entry and stall.
* DGL-195.1.30.29.1, external private peripheral bus.
  Expose native MMIO windows fitted wholly inside the external PPB
  (0xe0040000 to 0xe00fffff) in each M-profile CPU container. Reject
  unprivileged loads and stores locally and retain the PPB fallback
  outside those windows. The native model owns device identification.
* DGL-195.4.8.16 and DGL-195.4.8.17, D-100 CPU integration, protocol v16.
  An optional little-endian 32-bit region callback can satisfy an aligned
  data load after MMU and watchpoint checks, before an icount I/O exit.
  Fixed icount bounds the load between committed time and the full
  translation block debit. Both ends must fit the same stable read
  window. The lookup never commits time. Counters, split accesses,
  replay, instrumentation and uncertain intervals use normal dispatch.
  The Rust model owns eligibility and expiry. The engine needs no
  peripheral identifiers. Rebuild with the matching v16 link library.
