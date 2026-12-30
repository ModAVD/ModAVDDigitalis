#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
set -euo pipefail
out="$RUNNER_TEMP/android-result"
mkdir -p "$out"
export PATH="$ANDROID_HOME/platform-tools:$ANDROID_HOME/emulator:$ANDROID_HOME/cmdline-tools/latest/bin:$PATH"
test -c /dev/kvm || { echo "GitHub runner has no /dev/kvm" >&2; exit 1; }
sudo setfacl -m "u:$(id -un):rw" /dev/kvm
# PRs use the product's exact API-37.0 SDK image. Only the scheduled
# matrix variant selects the newest API-37 Google APIs image.
bash .github/retry-download.sh bash -c 'sdkmanager --list >"$1"' _ "$out/sdk-list.txt"
case "$ANDROID_IMAGE_MODE" in
  fixed) image="system-images;android-37.0;google_apis;x86_64" ;;
  latest)
    image=$(awk -F'|' '{gsub(/^[ ]+|[ ]+$/,"",$1);
      if ($1 ~ /^system-images;android-37(\.[0-9]+)?;google_apis;x86_64$/) print $1
    }' "$out/sdk-list.txt" | sort -Vu | tail -1) ;;
  *) echo 'Unknown Android image mode' >&2; exit 1 ;;
esac
test -n "$image"
bash .github/retry-download.sh sdkmanager --install platform-tools emulator "$image"
bash .github/retry-download.sh sudo apt-get update -qq
bash .github/retry-download.sh sudo apt-get install -y --no-install-recommends libpulse0
# The installed localPackage revision is the authority. Catalog and
# source.properties are retained for diagnosing a stale SDK cache.
sdkmanager --list_installed >"$out/sdk-installed.txt"
python3 -I tests/android/sdk_receipt.py --sdk "$ANDROID_HOME" --image "$image" \
  --installed "$out/sdk-installed.txt" --catalog "$out/sdk-list.txt" | tee "$out/sdk-metadata.json"
export ANDROID_TEST_SDK_JSON="$(cat "$out/sdk-metadata.json")"

# sdkmanager/avdmanager and the native emulator can pick different user-home
# defaults on runner images. Use one explicit directory for both sides, and
# verify the registered AVD is visible *before* waiting for ADB.
export ANDROID_USER_HOME="$RUNNER_TEMP/digitalis-android"
export ANDROID_EMULATOR_HOME="$ANDROID_USER_HOME"
export ANDROID_AVD_HOME="$ANDROID_USER_HOME/avd"
mkdir -p "$ANDROID_AVD_HOME"
avdmanager create avd --name digitalis-ci --package "$image" --device pixel_6 \
  --path "$ANDROID_AVD_HOME/digitalis-ci.avd" </dev/null
test -s "$ANDROID_AVD_HOME/digitalis-ci.ini"
test -s "$ANDROID_AVD_HOME/digitalis-ci.avd/config.ini"
# The SDK device profile leaves too little /data for the installed image and
# the uncompressed component. Size the new throwaway AVD before its first boot.
ini="$ANDROID_AVD_HOME/digitalis-ci.avd/config.ini"
sed -i '/^disk\.dataPartition\.size[[:space:]]*=/d' "$ini"
printf '\ndisk.dataPartition.size=6G\n' >> "$ini"
emulator -list-avds | grep -Fx digitalis-ci
emulator -accel-check
extra=()
# Stock API 37 needs the DMA extension. In the exact SDK probe,
# both flags enabled produced a stable platform in both rendering modes.
# Use the supported software renderer and tested 4 GiB on both shards.
memory=4096
gpu=software
if [[ "$ANDROID_SHARD" == app ]]; then
  cp "$RUNNER_TEMP/android-apk/"{probe.apk,app-elf.txt,apk-badging.txt} "$out/"
  extra=(-writable-system)
elif [[ "$ANDROID_SHARD" == program || "$ANDROID_SHARD" == upstream-* ]]; then
  extra=(-writable-system)
fi
export ANDROID_TEST_GPU_MODE="$gpu"
printf "%s\n" "$gpu" >"$out/gpu-mode.txt"
emulator @digitalis-ci "${extra[@]}" -port 5560 -wipe-data -no-metrics -no-window -no-snapshot -no-boot-anim -no-audio -gpu "$gpu" \
  -feature GLDirectMem,HasSharedSlotsHostMemoryAllocator -verbose -accel on -cores 2 -memory "$memory" >"$out/emulator.log" 2>&1 &
emu=$!
trap 'adb -s "$ANDROID_SERIAL" emu kill >/dev/null 2>&1 || true; kill "$emu" 2>/dev/null || true' EXIT
timeout 240 adb -s "$ANDROID_SERIAL" wait-for-device
timeout 360 bash -c 'until [[ "$(adb -s "$ANDROID_SERIAL" shell getprop sys.boot_completed | tr -d "\r")" == 1 ]]; do sleep 2; done'
adb -s "$ANDROID_SERIAL" shell df -k /data | tee "$out/guest-disk.txt"
zips=("$RUNNER_TEMP"/component/modavd-digitalis-*.zip)
[[ ${#zips[@]} = 1 && -f "${zips[0]}" ]]
if [[ "$ANDROID_SHARD" == app ]]; then
  python3 -I tests/android/app_check.py --component "${zips[0]}" --apk "$out/probe.apk" \
    --report "$out/receipt.json"
  exit
elif [[ "$ANDROID_SHARD" == program ]]; then
  ref="$RUNNER_TEMP/programs-reference"
  tar xzf "$ref/programs-reference.tar.gz" -C "$ref"
  (cd "$ref/reference" && sha256sum --quiet -c SHA256SUMS)
  python3 -I tests/android/app_check.py --component "${zips[0]}" \
    --program-reference "$ref/reference" --d12-program-artifacts "$RUNNER_TEMP/android-apk" --report "$out/receipt.json"
  exit
elif [[ "$ANDROID_SHARD" == upstream-* ]]; then
  python3 -I tests/android/app_check.py --component "${zips[0]}" --upstream-suite "${ANDROID_SHARD#upstream-}" \
    --upstream-artifacts "$RUNNER_TEMP/android-upstream" --report "$out/receipt.json"
  exit
fi
[[ "$ANDROID_SHARD" == boot ]]
# The explicit program runner is x86_64 and loads the same-run component.
# No change to a boot image, native bridge property or global app defaults.
clang --target=aarch64-linux-android -fuse-ld=lld -nostdlib -static -Wl,-e,_start \
  -Wl,--build-id=none tests/android/probe.S -o "$out/probe"
readelf -h "$out/probe" | tee "$out/guest-elf.txt"
grep -q 'Machine:.*AArch64' "$out/guest-elf.txt"
readelf -l "$out/probe" >"$out/guest-phdrs.txt"
if grep -q INTERP "$out/guest-phdrs.txt"; then echo 'Probe must be static' >&2; exit 1; fi
seed="$GITHUB_RUN_ID"
if [[ "${GITHUB_EVENT_NAME:-}" != schedule ]]; then seed=$((16#${GITHUB_SHA:0:8})); fi
echo "image=$image seed=$seed"
python3 -I tests/android/run.py --component "${zips[0]}" --probe "$out/probe" \
  --seed "$seed" --report "$out/receipt.json"
