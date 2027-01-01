#!/usr/bin/env bash
# Builds the ARM64 workloads on an ARM64 Linux machine. All are static, so that the Linux runner can load them.
set -euo pipefail
here=$(cd -- "$(dirname -- "$0")" && pwd -P)
out=$(mkdir -p "$1" && cd -- "$1" && pwd -P)
free=(--target=aarch64-linux-android31 -fuse-ld=lld -O2 -ffreestanding -fno-builtin-memcpy -fno-stack-protector -fno-pic
      -nostdlib -static -Wl,-e,_start -Wl,--build-id=none -mno-outline-atomics -mbranch-protection=none -w)
for name in game frame mc; do clang "${free[@]}" "$here/$name.c" -o "$out/$name"; done
clang "${free[@]}" -O3 -ffp-contract=off "$here/../workloads/cpu.c" -o "$out/cpu"
# glibc starts real.c. The libraries are Ubuntu's.
gcc -O2 -static -w -fno-builtin -mno-outline-atomics "$here/real.c" "$here/evp.c" \
    -Dreal_main=main -lsqlite3 -lz -lcrypto -lm -lpthread -ldl -o "$out/real"
(cd "$out" && sha256sum game frame mc cpu real)
