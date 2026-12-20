#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-or-later
# Build the EmbedRunner engine from this QEMU checkout.
set -euo pipefail

root="$(cd "$(dirname "$0")/.." && pwd)"
build="${DGL_QEMU_BUILD_DIR:-$root/build/qemu-build}"
targets="${DGL_QEMU_TARGETS:-aarch64-softmmu}"
sdk="${EMRUN_SDK_DIR:-$root/../embedrunner-sdk}"
bridge="$root/hw/embedrunner"
sdk_rev="$(cat "$bridge/SDK_REVISION")"

mode="${EMRUN_QEMU_MODE:-pinned}"
header="$sdk/crates/emrun-bridge-ffi/include/dgl_link.h"
cargo_args=(build --release --manifest-path "$sdk/Cargo.toml" -p emrun-bridge-ffi)
case "$mode" in
    pinned)
        if [[ "$(git -C "$sdk" rev-parse HEAD 2>/dev/null || true)" != "$sdk_rev" ]]; then
            printf 'Set EMRUN_SDK_DIR to an EmbedRunner SDK checkout at %s.\n' "$sdk_rev" >&2
            exit 1
        fi
        if [[ -n "$(git -C "$sdk" status --porcelain --untracked-files=all -- Cargo.toml Cargo.lock crates)" ]]; then
            echo 'The SDK build inputs differ from the pinned revision.' >&2
            exit 1
        fi
        cmp "$header" "$bridge/dgl_link.h"
        cargo_args+=(--locked)
        ;;
    dev) ;;
    *) printf 'Unknown EMRUN_QEMU_MODE: %s\n' "$mode" >&2; exit 1 ;;
esac

mkdir -p "$build" "$bridge/lib"
build="$(cd "$build" && pwd)"
if [[ -f "$build/config-host.mak" ]] &&
   ! grep -Fxq "SRC_PATH=$root" "$build/config-host.mak"; then
    echo 'The QEMU build directory belongs to a different source checkout.' >&2
    exit 1
fi

rom="$(mktemp)"
trap 'rm -f "$rom"' EXIT
"$root/firmware/imx6q-disk/build.sh" "$rom" boot
python3 - "$rom" "$bridge/dgl-imx6-rom.inc" <<'PYROM'
import pathlib
import sys

rom = pathlib.Path(sys.argv[1]).read_bytes()
if not rom or len(rom) > 96 * 1024:
    raise SystemExit("i.MX6 disk ROM must fit the 96 KiB reset ROM")
header = pathlib.Path(sys.argv[2])
content = (
    "static const unsigned char dgl_imx6_rom[] = {\n" +
    "\n".join("    " + ", ".join(f"0x{x:02x}" for x in rom[i:i+12]) + ","
              for i in range(0, len(rom), 12)) + "\n};\n"
)
if not header.exists() or header.read_text() != content:
    header.write_text(content)
PYROM

CARGO_TARGET_DIR="$build/sdk-target" cargo "${cargo_args[@]}"
staged_header="$bridge/lib/dgl_link.h"
if ! cmp -s "$header" "$staged_header"; then
    cp "$header" "$staged_header"
fi
library="$build/sdk-target/release/libemrun_bridge_ffi.a"
staged_library="$bridge/lib/libemrun_bridge_ffi.a"
if ! cmp -s "$library" "$staged_library"; then
    cp "$library" "$staged_library"
fi

reconfigure=0
if [[ -f "$build/config-host.mak" ]]; then
    have=" $(sed -n 's/^TARGET_DIRS=//p' "$build/config-host.mak") "
    for target in ${targets//,/ }; do
        case "$have" in
            *" $target "*) ;;
            *) reconfigure=1 ;;
        esac
    done
fi
if [[ ! -f "$build/build.ninja" || "$reconfigure" == 1 ]]; then
    configure_args=(--target-list="$targets" --disable-docs --disable-werror)
    # The macOS 27 SDK removed the PGTask APIs used by QEMU's optional
    # virtual GPU. EmbedRunner uses emulated displays and does not need it.
    if [[ $(uname -s) == Darwin && ${DGL_QEMU_CONFIGURE_ARGS:-} != *-pvg* ]]; then
        sdk_version=$(xcrun --show-sdk-version 2>/dev/null || true)
        if [[ ${sdk_version%%.*} =~ ^[0-9]+$ && ${sdk_version%%.*} -ge 27 ]]; then
            configure_args+=(--disable-pvg)
        fi
    fi
    # Configure overrides are passed as shell words, as in the product build.
    (cd "$build" && "$root/configure" "${configure_args[@]}" ${DGL_QEMU_CONFIGURE_ARGS:-})
fi
ninja -C "$build" "$@"
