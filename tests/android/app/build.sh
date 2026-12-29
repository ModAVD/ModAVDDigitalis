#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
set -euo pipefail
out="$1"
export PATH="$ANDROID_HOME/cmdline-tools/latest/bin:$PATH"
work="$(mktemp -d "$RUNNER_TEMP/digitalis-app-build.XXXXXX")"
mkdir -p "$work/dex" "$work/staging/lib/arm64-v8a" "$work/classes"
bash .github/retry-download.sh sdkmanager --install 'platforms;android-37.0' 'build-tools;37.0.0' 'ndk;27.3.13750724'
tools="$ANDROID_HOME/build-tools/37.0.0"
jar="$ANDROID_HOME/platforms/android-37.0/android.jar"
clang="$ANDROID_HOME/ndk/27.3.13750724/toolchains/llvm/prebuilt/linux-x86_64/bin/aarch64-linux-android27-clang++"
"$clang" -std=c++17 -shared -fPIC -O2 -static-libstdc++ -Wl,-z,max-page-size=16384 -Wall -Wextra \
  tests/android/app/probe.cc tests/android/app/d12_env.cc tests/android/app/d12_pixels.cc \
  -lEGL -lGLESv2 -landroid -ljnigraphics -o "$work/staging/lib/arm64-v8a/libprobe.so"
program_compiler="${clang/android27/android35}"
"$program_compiler" -std=c++17 -O2 -static-libstdc++ -Wl,-z,max-page-size=16384 \
  tests/android/upstream/d12_program.cc -o "$out/d12-program"
readelf -h "$out/d12-program" >"$out/d12-program-elf.txt"
grep -q 'Machine:.*AArch64' "$out/d12-program-elf.txt"
(cd "$out" && sha256sum d12-program >d12-program.sha256)
readelf -h "$work/staging/lib/arm64-v8a/libprobe.so" >"$out/app-elf.txt"
grep -q 'Machine:.*AArch64' "$out/app-elf.txt"
javac -encoding UTF-8 -source 8 -target 8 -bootclasspath "$jar" \
  -d "$work/classes" tests/android/app/*.java
"$tools/d8" --min-api 26 --lib "$jar" --output "$work/dex" \
  $(find "$work/classes" -name '*.class' -print)
mkdir -p "$work/assets"
printf '%s' 'digitalis-d12:asset:019' >"$work/assets/d12-mutant.txt"
printf '%s' 'digitalis-d12:asset:073' >"$work/assets/d12.txt"
"$tools/aapt2" link -A "$work/assets" -I "$jar" --manifest tests/android/app/AndroidManifest.xml \
  -o "$work/unsigned.apk"
cp "$work/dex/classes.dex" "$work/staging/classes.dex"
(cd "$work/staging" && zip -q "$work/unsigned.apk" classes.dex lib/arm64-v8a/libprobe.so)
"$tools/zipalign" -P 16 -f 4 "$work/unsigned.apk" "$work/aligned.apk"
# Throwaway signing identity generated only for this fixture in the hosted CI.
keypass="$(openssl rand -hex 16)"
keytool -genkeypair -keystore "$work/test.jks" -storepass "$keypass" -keypass "$keypass" \
  -alias ci -dname CN=Digitalis-CI -keyalg RSA -keysize 2048 -validity 3
"$tools/apksigner" sign --ks "$work/test.jks" --ks-pass "pass:$keypass" \
  --key-pass "pass:$keypass" --out "$out/probe.apk" "$work/aligned.apk"
"$tools/apksigner" verify "$out/probe.apk"
"$tools/aapt2" dump badging "$out/probe.apk" >"$out/apk-badging.txt"
grep -Fx "native-code: 'arm64-v8a'" "$out/apk-badging.txt"

