#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
# Build whole ARM64 programs as static bionic executables: upstream's own test
# programs from the source tree of this commit, CoreMark, and a zlib filter.
# Usage: build-upstream.sh SOURCES OUTPUT, where SOURCES is the unpacked
# android-upstream-sources artifact (GoogleTest, and cpufeatures if the NDK has none).
set -euo pipefail
sources="$(realpath "$1")"
out="$(realpath -m "$2")"
here="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)"
tests="$(realpath "$here/../../src/binary_translation/tests")"
# https://github.com/eembc/coremark, Apache-2.0 with its own terms for published
# scores. It is built unchanged and only its checksums are used, never a score.
coremark=96a71e474305e2ba177bcc5427a46f5429582bc8
mkdir -p "$out"
export PATH="$ANDROID_HOME/cmdline-tools/latest/bin:$PATH"
bash .github/retry-download.sh sdkmanager --install 'ndk;27.3.13750724'
ndk="$ANDROID_HOME/ndk/27.3.13750724"
clang="$ndk/toolchains/llvm/prebuilt/linux-x86_64/bin/aarch64-linux-android35-clang"
cxx="$clang++"
work="$(mktemp -d "$RUNNER_TEMP/digitalis-programs.XXXXXX")"

git init -q "$work/coremark"
bash .github/retry-download.sh git -C "$work/coremark" fetch -q --depth 1 https://github.com/eembc/coremark.git "$coremark"
git -C "$work/coremark" checkout -q "$coremark"
test "$(git -C "$work/coremark" rev-parse HEAD)" = "$coremark"
(cd "$work/coremark" && "$clang" -static -O2 -I. -Iposix -DPERFORMANCE_RUN=1 -DITERATIONS=0 '-DFLAGS_STR="-O2"' \
  core_list_join.c core_main.c core_matrix.c core_state.c core_util.c posix/core_portme.c -o "$out/coremark")

# libz.a is the NDK's own.
"$clang" -static -O2 -Wall -Wextra -Werror "$here/zlib_filter.c" -lz -o "$out/zlib_filter"

inc=(-I"$sources/googletest/include" -I"$sources/googletest")
flags=(-std=c++20 -O2 -fexceptions -Wno-deprecated-declarations -Wno-format)
for name in gtest-all gtest_main; do
  "$cxx" "${flags[@]}" "${inc[@]}" -c "$sources/googletest/src/$name.cc" -o "$work/$name.o"
done
gtest=("$work/gtest-all.o" "$work/gtest_main.o")
"$cxx" -static "${flags[@]}" "${inc[@]}" -march=armv8-a+crypto "$tests/inline_asm_tests/get_fp64_literal.S" \
  "$tests/inline_asm_tests/main_arm64.cc" "${gtest[@]}" -o "$out/inline_asm_tests"
"$cxx" -static "${flags[@]}" "${inc[@]}" "$tests/inline_asm_tests/precise_fp_arm64.cc" "${gtest[@]}" \
  -o "$out/inline_asm_tests_precise_fp"
mapfile -t files < <(python3 -I -B "$here/upstream_programs.py" sources)
test "${#files[@]}" -gt 25
"$cxx" -static "${flags[@]}" "${inc[@]}" -I"$tests/ndk_program_tests/include" "${files[@]}" "$here/upstream_support.cc" \
  "${gtest[@]}" -lz -ldl -o "$out/ndk_program_tests"
for name in coremark zlib_filter inline_asm_tests inline_asm_tests_precise_fp ndk_program_tests; do
  readelf -hl "$out/$name" >"$work/elf.txt"
  grep -q 'Machine:.*AArch64' "$work/elf.txt"
  if grep -q INTERP "$work/elf.txt"; then echo "$name is not static" >&2; exit 1; fi
done
(cd "$out" && sha256sum coremark zlib_filter inline_asm_tests inline_asm_tests_precise_fp ndk_program_tests >SHA256SUMS)