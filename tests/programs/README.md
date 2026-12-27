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
    tests/programs/syscalls.c -o reference/probe
(cd reference/work; ../probe > ../native.bin; test "$?" = 37)
```

Use the **same** ELF, fixture and transcript on Linux x86-64, downloading the
component job's host runner and inventory artifacts as the workflow does.
Verify the host runner hashes before running it:

```sh
(cd arm64-host-runner && sha256sum --quiet -c SHA256SUMS)
root=$(pwd)
(cd reference/work; bash "$root/tests/insn/run-guest.sh" interpret-only \
    "$root/arm64-host-runner" ../probe > ../actual.bin; test "$?" = 37)
python3 -I -B tests/programs/check.py compare tests/programs/expectations.json \
    programs-inventory.json reference/native.bin reference/actual.bin 37 37 \
    --mode interpret-only
```

Repeat with lite-translate-or-interpret and two-gear. Checks runs the three
independent jobs and records each full value transcript. Coverage reconciles
the actual patched source syscall switch exported by the component job
(explicit ENOSYS branches are unsupported). A missing or duplicate
observation, malformed record, changed value, wrong exit status, missing
mode report, stale pending entry or unlisted supported item fails.
The negative control changes one expected operand and checks that the real
comparator returns its mismatch exit code. This is separate from the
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
BSS-only writable PT_LOAD had filesz 0, offset 0xffe8 past the 0x14a0-byte
ELF. Native Linux executed it, while all three runner modes rejected it
before the first syscall. To keep this batch about real syscall results, the
probe now uses a file-backed initialized guard seed and checks its value via
canaries. CI logs program headers. The zero-filesz loader behavior remains a
named pending program test, not an accepted syscall mismatch. Reproduce the
original ELF from the first PR head with the same compile command.
