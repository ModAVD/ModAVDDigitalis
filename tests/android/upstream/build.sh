#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
# Compile exact upstream test sources with the official NDK; never ship these files.
set -euo pipefail
src="$(realpath "$1")"
out="$(realpath -m "$2")"
suite="$3"
case "$suite" in jni|apk|ndk|resolve) ;; *) echo "Invalid suite" >&2; exit 2 ;; esac
mkdir -p "$out"
export PATH="$ANDROID_HOME/cmdline-tools/latest/bin:$PATH"
bash .github/retry-download.sh sdkmanager --install 'platforms;android-37.0' 'build-tools;37.0.0' 'ndk;27.3.13750724'
ndk="$ANDROID_HOME/ndk/27.3.13750724"
tools="$ANDROID_HOME/build-tools/37.0.0"
jar="$ANDROID_HOME/platforms/android-37.0/android.jar"
clang="$ndk/toolchains/llvm/prebuilt/linux-x86_64/bin/aarch64-linux-android35-clang"
cxx="$clang++"
work="$(mktemp -d "$RUNNER_TEMP/digitalis-upstream.XXXXXX")"
python3 -I -B tests/android/upstream/inventory.py "$src/tests" "$out/manifest.json"
common=(-std=c++20 -O2 -fPIC -fexceptions -Wno-deprecated-declarations -static-libstdc++ -Wl,-z,max-page-size=16384)
if [[ "$suite" == apk || "$suite" == ndk ]]; then
test -f "$src/googletest/src/gtest-all.cc"
inc=(-I"$src/googletest/include" -I"$src/googletest")
"$cxx" -std=c++20 -O2 -fPIC "${inc[@]}" -c "$src/googletest/src/gtest-all.cc" -o "$work/gtest.o"
"$cxx" -std=c++20 -O2 -fPIC "${inc[@]}" -c "$src/googletest/src/gtest_main.cc" -o "$work/gtest-main.o"
cpufeatures="$ndk/sources/android/cpufeatures"
if [[ ! -f "$cpufeatures/cpu-features.c" ]]; then cpufeatures="$src/cpufeatures"; fi
test -f "$cpufeatures/cpu-features.c"
sha256sum "$cpufeatures/cpu-features.c" "$cpufeatures/cpu-features.h" >"$out/cpufeatures-inputs.txt"
"$clang" -O2 -fPIC -I"$cpufeatures" -c "$cpufeatures/cpu-features.c" -o "$work/cpu-features.o"
fi
if [[ "$suite" == ndk ]]; then
# Copy no source replacements. Derive common files from the exact Android.bp.
mapfile -t ndk_files < <(python3 -I -c 'import json,sys; print("\n".join(json.load(open(sys.argv[1]))["ndk_sources"]))' "$out/manifest.json")
test "${#ndk_files[@]}" -gt 20
for i in "${!ndk_files[@]}"; do ndk_files[$i]="$src/tests/ndk_program_tests/${ndk_files[$i]}"; done
"$cxx" "${common[@]}" "${inc[@]}" -I"$cpufeatures" -I"$src/tests/ndk_program_tests/include"   "${ndk_files[@]}" "$work/gtest.o" "$work/gtest-main.o" "$work/cpu-features.o"   -lz -ldl -o "$out/ndk_program_tests"
"$cxx" "${common[@]}" "${inc[@]}" -I"$src/tests/ndk_program_tests/include" \
  "$src/tests/ndk_program_tests/file_test.cc" tests/android/upstream/d12_bionic.cc \
  "$work/gtest.o" "$work/gtest-main.o" -ldl -o "$out/d12-ndk"
readelf -h "$out/d12-ndk" | grep -q 'Machine:.*AArch64'
(cd "$out" && sha256sum d12-ndk >d12-ndk.sha256)
readelf -h "$out/ndk_program_tests" >"$out/ndk-program-elf.txt"
readelf -l "$out/ndk_program_tests" >"$out/ndk-program-phdrs.txt"
grep -q 'Machine:.*AArch64' "$out/ndk-program-elf.txt"
grep -q INTERP "$out/ndk-program-phdrs.txt"

fi
if [[ "$suite" == resolve ]]; then
"$cxx" "${common[@]}" tests/android/upstream/resolve.cc -ldl -o "$out/resolve-probe"
readelf -h "$out/resolve-probe" >"$out/resolve-elf.txt"
readelf -l "$out/resolve-probe" >"$out/resolve-phdrs.txt"
grep -q 'Machine:.*AArch64' "$out/resolve-elf.txt"
grep -q INTERP "$out/resolve-phdrs.txt"
fi
make_apk() {
  local name="$1" manifest="$2" classpath="$3"
  shift 3
  local stage="$work/$name"
  mkdir -p "$stage/classes" "$stage/dex"
  javac -encoding UTF-8 -source 8 -target 8 -bootclasspath "$classpath" -d "$stage/classes" "$@"
  local libs=(--lib "$jar")
  if [[ "$name" == ndk-apk ]]; then
    libs+=(--lib "$ANDROID_HOME/platforms/android-37.0/optional/android.test.runner.jar")
    libs+=(--lib "$ANDROID_HOME/platforms/android-37.0/optional/android.test.base.jar")
  fi
  mapfile -t classes < <(find "$stage/classes" -name '*.class' -print)
  "$tools/d8" --min-api 26 "${libs[@]}" --output "$stage/dex" "${classes[@]}"
  "$tools/aapt2" link -I "$jar" --manifest "$manifest" -o "$stage/unsigned.apk"
  cp "$stage/dex/classes.dex" "$stage/classes.dex"
  (cd "$stage" && zip -q "$stage/unsigned.apk" classes.dex lib/arm64-v8a/*.so)
  "$tools/zipalign" -P 16 -f 4 "$stage/unsigned.apk" "$stage/aligned.apk"
  "$tools/apksigner" sign --ks "$work/test.jks" --ks-pass "pass:$keypass" --key-pass "pass:$keypass"     --out "$out/$name.apk" "$stage/aligned.apk"
  "$tools/apksigner" verify "$out/$name.apk"
  "$tools/aapt2" dump badging "$out/$name.apk" >"$out/$name-badging.txt"
  grep -Fx "native-code: 'arm64-v8a'" "$out/$name-badging.txt"
  for so in "$stage"/lib/arm64-v8a/*.so; do
    readelf -h "$so" >"$out/$(basename "$so").elf.txt"
    grep -q 'Machine:.*AArch64' "$out/$(basename "$so").elf.txt"
  done
}
if [[ "$suite" == jni || "$suite" == apk ]]; then
keypass="$(openssl rand -hex 16)"
keytool -genkeypair -keystore "$work/test.jks" -storepass "$keypass" -keypass "$keypass"   -alias ci -dname CN=Digitalis-Upstream-CI -keyalg RSA -keysize 2048 -validity 3
fi
if [[ "$suite" == jni ]]; then
mkdir -p "$work/jni-upstream/lib/arm64-v8a"
"$cxx" "${common[@]}" -shared "$src/tests/jni_tests/jni/jni_tests.cc"   -o "$work/jni-upstream/lib/arm64-v8a/libberberis_jni_tests.so"
make_apk jni-upstream tests/android/upstream/jni/AndroidManifest.xml "$jar"   "$src/tests/jni_tests/src/com/berberis/jnitests/JniTests.java" tests/android/upstream/jni/*.java

fi
if [[ "$suite" == apk ]]; then
mkdir -p "$work/ndk-apk/lib/arm64-v8a"
libdir="$work/ndk-apk/lib/arm64-v8a"
"$cxx" "${common[@]}" -shared "$src/tests/tests_apk/jni/shared_lib.cc"   -Wl,-soname,libberberis_ndk_tests_shared_lib.so -o "$libdir/libberberis_ndk_tests_shared_lib.so"
"$cxx" "${common[@]}" "${inc[@]}" -I"$cpufeatures" -shared   -DTMPFILE_TEMPLATE='"/data/data/com.example.ndk_tests/cache/ndk-tests-XXXXXX"'   "$src/tests/tests_apk/jni/shared_library_test.cc" "$src/tests/tests_apk/jni/user_apk_test.cc"   "$src/tests/tests_apk/jni/jni_test.cc" "$src/tests/tests_apk/jni/jni_test_main.cc"   "$work/gtest.o" "$work/cpu-features.o" -L"$libdir" -lberberis_ndk_tests_shared_lib -llog -lz -ldl   -o "$libdir/libberberis_ndk_tests.so"
optional="$ANDROID_HOME/platforms/android-37.0/optional"
test -f "$optional/android.test.runner.jar"
test -f "$optional/android.test.base.jar"
make_apk ndk-apk tests/android/upstream/apk/AndroidManifest.xml   "$jar:$optional/android.test.runner.jar:$optional/android.test.base.jar"   "$src/tests/tests_apk/src/com/example/ndk_tests/"*.java tests/android/upstream/apk/CiRunner.java
fi
cp "$src/sources.json" "$out/sources.json"
case "$suite" in
  ndk) artifact=ndk_program_tests ;;
  resolve) artifact=resolve-probe ;;
  jni) artifact=jni-upstream.apk ;;
  apk) artifact=ndk-apk.apk ;;
esac
(cd "$out" && sha256sum manifest.json sources.json "$artifact" >SHA256SUMS)
