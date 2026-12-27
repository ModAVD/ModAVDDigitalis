# ARM64 program value checks

The same freestanding static ELF is compiled by the native AArch64 runner and
executed there and by the component's Linux guest runner in all three modes.
There is no Android, libc startup or benchmark dependency in this first group.
Linux AArch64 kernel headers provide syscall numbers and ABI layouts. The
guest only reads a private eight-byte fixture and uses local descriptors and
a nonblocking pipe; it does not act on machine-wide resources.

The independent expectations in expectations.json are compared with each
native and translated observation: return values, signed negative Linux
errno, actual file/pipe bytes, stat fields and guards, a full epoll event,
and a nonzero process exit status. File descriptor and inode/device/user
identities that differ across machines are checked via invariant relations,
not compared as absolute identities. Field coverage is bounded to the listed
cases: stat timestamps and additional fcntl commands are not exhaustive yet.

On a **native Linux AArch64** machine the reference build is:

```sh
mkdir -p reference/work
printf 'abcdefg!' > reference/work/fixture
chmod 0640 reference/work/fixture
gcc -O2 -Wall -Wextra -Werror -ffreestanding -fno-builtin -fno-stack-protector \
    -fno-pie -no-pie -static -nostdlib -Wl,-e,_start \
    tests/programs/syscalls.c tests/programs/start.S -o reference/probe
python3 -I -B tests/programs/check.py run tests/programs/expectations.json \
    programs-inventory.json reference/probe reference/work reference/native --mode native
python3 -I -B tests/programs/check.py compare tests/programs/expectations.json \
    programs-inventory.json reference/native reference/native --mode native
```

Use the **same** ELF, fixture and native transcripts on Linux x86-64,
downloading the component job's host runner and inventory artifacts as the
workflow does. Verify the host runner hashes before running it:

```sh
(cd arm64-host-runner && sha256sum --quiet -c SHA256SUMS)
python3 -I -B tests/programs/check.py run tests/programs/expectations.json \
    programs-inventory.json reference/probe reference/work actual \
    --mode interpret-only --runner tests/insn/run-guest.sh --root arm64-host-runner
python3 -I -B tests/programs/check.py compare tests/programs/expectations.json \
    programs-inventory.json reference/native actual --mode interpret-only --result result.json
```

Repeat with lite-translate-or-interpret and two-gear, choosing distinct
output directories. To rerun one syscall family directly, supply its guest
syscall number to the ELF (e.g. 80 for fstat), keeping reference/work as the
working directory. Each supported family has its own process, timeout, exit
status, stdout and stderr. Every actual value is written immediately; a crash
does not discard preceding complete values. The native reference job collects
all outputs even when some cases fail. The mode value gates and the final
coverage job adjudicate every family and fail only after writing reports.
The coverage artifact is uploaded even on failure. A synthetic missing-family
negative control demonstrates that an unrelated family remains visible.

Coverage reconciles the actual patched source syscall switch exported by the
component job (explicit ENOSYS branches are unsupported). A missing or
duplicate observation, malformed record, changed value, wrong exit status,
missing mode report, stale pending entry or unlisted supported item fails.
Each mode changes one expected operand as a negative control and checks that
the real comparator returns its mismatch exit code. This is separate from the
ordinary comparison; the branch contains no incorrect expectation.

To add a case, record a new actual value in the guest source with a unique
(syscall number, case number), specify the independent expected value and
description, and confirm the same binary on native ARM and all three modes.
If a supported syscall is covered for the first time, remove its exact name
from not-yet-tested.txt only when it has genuine value evidence.
features.txt lists the other planned program suites and concrete
subfeatures, not implemented in the first batch. Keep those entries pending
until their own value gates run. No pending item is counted as a pass.

The first hosted run found a separate loader discrepancy: GNU ld's original
BSS-only writable PT_LOAD had filesz 0, offset 0xffe8 past the 0x14a0-byte ELF.
Native Linux executed it, while all three runner modes rejected it before
the first syscall. To keep this batch about real syscall results, the probe
now uses a file-backed initialized guard seed and checks its value via
canaries. CI logs program headers. The zero-filesz loader behavior remains a
named pending program test, not an accepted syscall mismatch. Reproduce the
original ELF from the first PR head with its original compile command.
The interpret-only job also runs an isolated negative control with an invalid argument for fstat only; the exit checker must fail that family while preserving all 12 other families and their checked values.
