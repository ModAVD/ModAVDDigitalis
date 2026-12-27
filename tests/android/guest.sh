#!/system/bin/sh
# SPDX-License-Identifier: Apache-2.0
set -eu
cd /data/local/tmp/digitalis-ci
root=$PWD/system
mkdir "$3"
cd "$3"
mkfifo gate
exec 3<>gate
LD_LIBRARY_PATH="$root/lib64" "$root/bin/berberis_program_runner_arm64" \
    /data/local/tmp/digitalis-ci/probe "$1" "$2" <gate >value 2>diagnostics &
pid=$!
trap 'kill "$pid" 2>/dev/null || true' EXIT
# Wait for the calculation, not an arbitrary sleep. Only the probe is killed
# on failure. stdout is reserved for its result; maps and errors go to stderr.
n=0
while [ ! -s value ]; do
    if ! kill -0 "$pid" 2>/dev/null; then
        rc=0; wait "$pid" || rc=$?
        cat diagnostics >&2
        echo "ARM64 runner exited before writing a value: status=$rc" >&2
        exit 1
    fi
    if [ "$n" -ge 120 ]; then
        cat diagnostics >&2
        echo 'ARM64 probe did not produce its result' >&2
        exit 1
    fi
    sleep 0.25
    n=$((n+1))
done
readlink "/proc/$pid/exe" | grep -Fx "$root/bin/berberis_program_runner_arm64" >&2
awk '{print $NF}' "/proc/$pid/maps" | grep -Fx "$root/lib64/libberberis_arm64.so" | head -1 >&2
# Check the actual process, not merely component contents. POSIX sh on the
# guest has no pipefail, so do not let head/tee mask a missing maps entry.
grep -Fq " $root/lib64/libberberis_arm64.so" "/proc/$pid/maps"
if grep -q 'libndk_translation\.so' "/proc/$pid/maps"; then
    echo 'Stock translator mapped in test process' >&2
    exit 1
fi
printf x >&3
wait "$pid"
trap - EXIT
cat value
