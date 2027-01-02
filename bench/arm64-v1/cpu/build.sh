#!/usr/bin/env bash
# Rebuild the exact Android test executables from the specified built AOSP and CoreMark trees.
set -euo pipefail
here=$(realpath "$(dirname "$0")")
aosp=$(realpath "${1:?built Android 17 AOSP tree}")
core=$(realpath "${2:?CoreMark (96a71e474305e2ba177bcc5427a46f5429582bc8)}")
out=$(realpath -m "${3:?new output directory}")
mkdir "$out"
cd "$core"
test "$(git rev-parse HEAD)" = 96a71e474305e2ba177bcc5427a46f5429582bc8
md5sum --quiet -c coremark.md5
tool=$aosp/prebuilts/clang/host/linux-x86/clang-r584948b/bin
libs=$aosp/out/soong/.intermediates/bionic/libc
b=$aosp/bionic/libc
export TMPDIR=$out
bash "$here/../../workloads/build-android.sh" "$aosp" "$out"
for arch in aarch64 x86_64; do
    kernel=arm64; product=android_native_bridge_arm64_armv8-a
    if [[ $arch == x86_64 ]]; then kernel=x86; product=android_x86_64; fi
    libc=$libs/libc/${product}_shared_current/libc.so
    crt1=$libs/crtbegin_dynamic/$product/crtbegin_dynamic.o
    crt2=$libs/crtend_android/$product/crtend_android.o
    opts=(--target="$arch-linux-android37" -fuse-ld=lld -std=gnu11 -O3 -fPIE -pie -fno-stack-protector -nostdlib -Wl,--dynamic-linker,/system/bin/linker64)
    cc=("$tool/clang-real" "${opts[@]}" -nostdlibinc -isystem "$b/include" -isystem "$b/kernel/uapi/asm-$kernel"
        -isystem "$b/kernel/uapi" -isystem "$b/kernel/android/uapi")
    for kind in bench pixel; do
        "${cc[@]}" -ffp-contract=off -ffreestanding -Wl,-e,_start "$here/source/$kind.c" "$libc" -o "$out/$kind-$arch"
    done
    "${cc[@]}" -ffp-contract=off "$crt1" "$here/source/game.c" "$libc" "$crt2" -o "$out/game-$arch"
    for kind in coremark split; do
        main=core_main.c
        if [[ $kind == split ]]; then main=$here/source/split.c; fi
        "${cc[@]}" -Ilinux -Iposix -I. -DITERATIONS=0 -DPERFORMANCE_RUN=1 "-DFLAGS_STR=\"${opts[*]}\"" \
            "$crt1" core_list_join.c "$main" core_matrix.c core_state.c core_util.c posix/core_portme.c \
            "$libc" "$crt2" -o "$out/$kind-$arch"
    done
done
cd "$out"
sha256sum --quiet -c "$here/data/binaries.sha256"
