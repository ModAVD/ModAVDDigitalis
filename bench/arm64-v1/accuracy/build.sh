#!/usr/bin/env bash
# Rebuild and verify the pinned Android and Linux AArch64 programs.
set -euo pipefail
aosp=$(realpath "${1:?Path to the built Android 17 AOSP checkout}")
root=$(cd -- "$(dirname -- "$0")" && pwd -P)
tool=$aosp/prebuilts/clang/host/linux-x86/clang-r584948b/bin
cc=$tool/clang-real
libc=$aosp/out/soong/.intermediates/bionic/libc/libc/android_native_bridge_arm64_armv8-a_shared_current/libc.so
mkdir -p "$root/bin"
tmp=$(mktemp -d "$root/bin/build.XXXXXX")
trap 'rm -rf -- "$tmp"' EXIT
cd "$tmp"
python3 -B "$root/tools/restore.py" "$root"
cp "$root/../../workloads/fma-check.c" fma.c
"$cc" --target=aarch64-linux-android37 -c suite.S -o suite.o
common=(-nostdlib -fuse-ld=lld -Wl,-e,_start)
c=(-O2 -std=gnu11 -ffreestanding -fno-stack-protector)
android=(--target=aarch64-linux-android37 -fPIE -pie -Wl,--dynamic-linker,/system/bin/linker64,--no-as-needed)
"$cc" "${common[@]}" "${android[@]}" suite.o "$libc" -o suite
"$cc" "${c[@]}" "${common[@]}" "${android[@]}" fma.c "$libc" -o fma
"$cc" "${common[@]}" --target=aarch64-linux-gnu -static suite.o -o suite-linux
"$cc" "${c[@]}" "${common[@]}" --target=aarch64-linux-gnu -static fma.c -o fma-linux
"$tool/llvm-objcopy" -O binary --only-section=.text suite suite.text
"$tool/llvm-objcopy" -O binary --only-section=.text suite-linux suite-linux.text
cmp suite.text suite-linux.text
sha256sum suite suite.text suite-linux fma fma-linux
for cpu in cortex-a53 cortex-a76; do
    for name in suite fma; do
        "${QEMU_AARCH64:-qemu-aarch64-static}" -cpu "$cpu" "./$name-linux" >"$name-$cpu.bin"
        sha256sum "$name-$cpu.bin"
        if [[ -f "$root/data/$name-qemu.bin.xz" ]]; then
            xzcat "$root/data/$name-qemu.bin.xz" | cmp - "$name-$cpu.bin"
        fi
    done
done
python3 -B - "$root" <<'PY'
from pathlib import Path
import hashlib, json, sys
pins=json.loads((Path(sys.argv[1]) / "data/pins.json").read_bytes())["reference"]
for name, row in pins.items():
    for file, field in ((name, 'android'), (name + '-linux', 'linux'),
                        (name+'-cortex-a53.bin', 'sha256')):
        if hashlib.sha256(Path(file).read_bytes()).hexdigest() != row[field]:
            raise SystemExit(f"Mismatch with pinned SHA-256 for {file}")
    if Path(name+'-cortex-a76.bin').read_bytes() != Path(name+'-cortex-a53.bin').read_bytes():
        raise SystemExit(f"QEMU CPU models disagree on {name}")
PY
for name in suite fma; do
    if [[ ! -e "$root/data/$name-qemu.bin.xz" ]]; then
        xz -T1 -3 -c "$name-cortex-a53.bin" >"$name-qemu.bin.xz"
        mv "$name-qemu.bin.xz" "$root/data/"
    fi
done
cp suite fma "$root/bin/"
