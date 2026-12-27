#!/system/bin/sh
# SPDX-License-Identifier: Apache-2.0
set -eu
cd /data/local/tmp/digitalis-ci
root=$PWD/system
mkdir "$3"
cd "$3"
# The stock Google APIs shell may create ordinary files but not FIFO nodes.
# Use an anonymous shell pipe. Its only writer releases the guest once the
# parent has observed the exact executable/shared library of this sample.
(
    count=0
    while [ ! -f checked ]; do
        [ "$count" -lt 180 ] || exit 1
        sleep 0.25
        count=$((count+1))
    done
    printf x
) | LD_LIBRARY_PATH="$root/lib64" "$root/bin/berberis_program_runner_arm64" \
    /data/local/tmp/digitalis-ci/probe "$1" "$2" >value 2>diagnostics &
pid=$!
trap ': >checked; kill "$pid" 2>/dev/null || true' EXIT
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
: >checked
wait "$pid"
trap - EXIT
cat value
