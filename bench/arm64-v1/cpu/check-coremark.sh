#!/usr/bin/env bash
# CPU checksum audit only. Never use timings from this host binary in the Android report.
set -euo pipefail
here=$(realpath "$(dirname "$0")")
cd "${1:?unmodified EEMBC CoreMark checkout}"
test "$(git rev-parse HEAD)" = 96a71e474305e2ba177bcc5427a46f5429582bc8
md5sum --quiet -c coremark.md5
out=$(mktemp -d)
trap 'rm -f -- "$out/coremark" && rmdir -- "$out"' EXIT
gcc -O3 -Ilinux -Iposix -I. -DITERATIONS=0 -DPERFORMANCE_RUN=1 \
    '-DFLAGS_STR="Independent checksum reference"' core_list_join.c core_main.c \
    core_matrix.c core_state.c core_util.c posix/core_portme.c -o "$out/coremark"
python3 -I -B - "$here" "$out/coremark" <<'PY'
import re, subprocess, sys
sys.path.insert(0,sys.argv[1])
from workloads import CRC, VALIDATION_CRC, FINAL, VALIDATION_FINAL, LOOPS, require
counts = {n*k for n in LOOPS.values() for k in (1,2,4)}
for seed, components, expected in [('0',CRC,FINAL),('0x3415',VALIDATION_CRC,VALIDATION_FINAL)]:
    require(expected.keys()==counts, 'Incomplete checksum table')
    for n in sorted(counts):
        text = subprocess.check_output([sys.argv[2],seed,seed,'0x66',str(n),'7','1','2000'],text=True)
        actual = dict(re.findall(r'(seedcrc|crc\w+)\s*:\s*(0x[a-f0-9]+)',text))
        require(actual=={**components,'crcfinal':expected[n]},'Reference CRC mismatch')
        print('Seed',seed,'loops',n,'CRC',actual['crcfinal'],flush=True)
PY
