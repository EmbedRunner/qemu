#!/usr/bin/env bash
# Build an A32 reset ROM from the freestanding firmware sources.
set -euo pipefail
src="$(cd "$(dirname "$0")" && pwd)"
out="${1:?Usage: build.sh OUTPUT [probe|load|boot|linux-fixture]}"
mode="${2:-probe}"
work="$(mktemp -d)"
trap 'rm -rf "$work"' EXIT
cc="${DGL_ARM_CC:-clang}"
if [[ -n "${DGL_ARM_LD:-}" ]]; then
    linker="$DGL_ARM_LD"
elif command -v ld.lld >/dev/null; then
    linker="$(command -v ld.lld)"
else
    host="$(rustc -vV | sed -n 's/^host: //p')"
    linker="$(rustc --print sysroot)/lib/rustlib/$host/bin/rust-lld"
fi
flags=(--target=armv7a-none-eabi -mcpu=cortex-a9 -marm -mfloat-abi=soft -mno-unaligned-access -ffreestanding
       -fno-builtin -fno-stack-protector -fno-unwind-tables -fno-asynchronous-unwind-tables
       -Os -Wall -Wextra -Werror)
"$cc" "${flags[@]}" -c "$src/reset.S" -o "$work/reset.o"
"$cc" "${flags[@]}" -c "$src/sata.c" -o "$work/sata.o"
case "$mode" in
    probe) sources=(probe) ;;
    load) sources=(disk artifacts load) ;;
    boot|linux-fixture)
        sources=(disk artifacts load handoff)
        flags+=(-DDGL_ARM_HANDOFF)
        if [[ "$mode" == linux-fixture ]]; then
            flags+=(-DDGL_LINUX_FIXTURE)
        fi
        ;;
    *) printf 'Unknown firmware build mode: %s\n' "$mode" >&2; exit 2 ;;
esac
for name in "${sources[@]}"; do
    "$cc" "${flags[@]}" -c "$src/$name.c" -o "$work/$name.o"
done
ld_flags=()
if [[ "$(basename "$linker")" == rust-lld ]]; then
    ld_flags=(-flavor gnu)
fi
"$linker" "${ld_flags[@]}" -T "$src/rom.ld" --oformat=binary -o "$out" "$work/"*.o
