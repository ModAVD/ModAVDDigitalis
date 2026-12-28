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
and a nonzero process exit status. File descriptor allocation is checked by explicit value/invariant tests;
inode/device/user identities and stat timestamps are compared with the
independent metadata from the same runner. The declared command/flag/field
subitem catalog and exact pending list bound the coverage claim.

On a **native Linux AArch64** machine the reference build is:

```sh
mkdir -p reference/work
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
workflow does. The kernel's core_pattern must not be a pipe (check.py refuses
to run otherwise, see below); use a disposable machine where you may change it.
Verify the host runner hashes before running it:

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
One negative control changes only the interpret-only actual observed value
and verifies the exact mode-specific comparator failure. The branch does
not contain an incorrect expected value.

To add an observation, record a new actual value with a unique
(named case, syscall number, observation number, thread, round), specify the independent expected value and
description, and confirm the same binary on native ARM and all three modes.
Remove an exact subitem from not-yet-tested.txt only when the independent
native and each translated mode have genuine comparison evidence. Exact
known-wrong observations are separately identified as measured, not correct.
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
The interpret-only job also runs an isolated negative control with an invalid argument for fstat only; the exit checker must fail that family while preserving the independently recorded statuses of all other groups.

## First-batch revision

Coverage is indexed by exact command, flag and structured output field in
syscall-subitems.json. A parent is not fully measured while any declared child
remains pending. The table separately lists explicit ENOSYS stubs, supported
not-run cases, exact known-wrong results, and correct observations. A known
failure names the case/mode and exact expected and actual value (or exact
exit status when an isolated pointer probe terminates before returning).
For an isolated invalid pointer, the failure token pins the actual guest
signal, address and the observed termination (exact negative process exit
or the exact deadline if it genuinely still hangs). The observed PC must
equal the ELF SVC symbol and X8 must equal the tested syscall; a generic
timeout, missing evidence, changed signal/address or unexpected pass fails.
Linux hosted CI records the original core_pattern. The opt-in workflow_dispatch
input programs_core_diagnostic diagnoses four bad pointers under a piped
handler, capturing /proc process state and thread wait states before any
timeout kill; normal PR runs do not generate those unnecessary core streams.
The actual review diagnostic (run 52184528926) found CoreDumping:1 and
anon_pipe_write in all four, then SIGSEGV exit -11 in all three modes.
For all gated runs CI
sets the disposable runner's pattern to a non-piped filename and inherits
RLIMIT_CORE=0. This distinguishes a real missing return from a core-handler
delay; the original handler is restored in the final CI step.
CI corrupts a copy of the receipt to prove these gates, without changing
the actual observations.

Each invocation uses an independent temporary fixture. stat timestamps are
set before execution and os.stat on the *same* runner provides all defined
fields, including seconds/nanoseconds, device/inode/UID/GID, blocks and
/dev/null rdev. The regular stat-only fixture has 19 bytes and a distinct
supplementary GID; fail the fixture if st_size equals st_blocks or the UID
equals the GID, so swapping those fields cannot be hidden. Native Python fcntl gives the exact ARM status flags; no
F_GETFL bit is masked in the probe. For lock conflict checks the runner owns
a real external byte-range lock and records its PID. Pipe sizing uses
independent local fcntl results on each runner. The transcript keeps actual
field values rather than comparing absolute identities between machines.
The epoll unused slots are initialized byte-by-byte to distinct values
and both raw 64-bit halves of each 16-byte slot are compared. A homogeneous
sentinel would conceal an in-place packed-to-aligned copy between unused slots.

Representative lseek (direct), fstat (structure), fcntl (flags), and close
(error) groups warm the same SVC site later used for measurement. In two-gear
the guest waits at the barrier until the host profiling map proves an
installed heavy region covers that site's address. A missing proof fails;
other two-gear results are explicitly not heavy-verified. Both sides record
uname -r. The negative control flips only an interpret-only actual value
and verifies the mode-specific mismatch. Failure isolation retains other
groups, including exact known-wrong statuses, while rejecting the failed case.


## Source-complete subitem registration

When splitting a syscall parent, audit its actual generated dispatch and all
translated wrappers/conditional branches, including platform-specific paths,
not just the one branch being tested in this batch. List them all in
syscall-subitems.json and leave genuine gaps in not-yet-tested.txt. A newly
discovered child may be added to pending only if it is declared in this PR's
catalog and absent from the previous catalog. A formerly measured child may
never go back to pending.

The coverage job reads the previous pending list, features.txt, catalog and
expectations.json from the main commit a PR merges into (the previous main
commit for a push, origin/main for scheduled and manual runs). There is no fallback copy; a base
without these files fails. Names retired by the first batch are rejected.

Observations are protected the same way: a reviewed record (case name, syscall
number, observation number, thread, round), its expected value and its covers,
and each case's argument, expected termination and covers_exit, may not be
removed or changed. When a change is really needed, add an entry to
`observation-changes.json` with `old` (the exact baseline snapshot),
`replacements` (exact current snapshots, or an empty list for a removal) and a
`reason`; `observation_snapshot` in check.py defines the snapshot fields. An entry already present in BASE is never active again; it may remain or be removed,
and Git history preserves its review reason. Neither choice re-authorizes it.

The B1 review audit traced openat through `open_emulation.cc`, ARM64 flag
conversion and main-executable path handling (proc maps/cpuinfo, paths and
redirect/nonredirect branches). fstat and close include emulated maps fd
state, signal/fork bookkeeping and Android-only fdsan branches; newfstatat
includes executable-link routing. fcntl includes Linux UAPI commands in the
default ENOSYS branch, flag conversion and host ABI conditional paths. The
three existing POSIX lock names now explicitly say return, and the self-owned
l_type result remains separately measured; another process verifying the
actual byte-range lock held/released is still pending. epoll_ctl/pwait include
null/non-null and successful/error buffer conversion paths. The generated
read/write/lseek/pipe2/epoll_create1/exit_group routes are direct host syscalls;
there are no additional translator-specific branch bodies for those six in
this pinned source. Android-only branches remain named pending, not passed
by the Linux host runner.

## Named cases, categories and real process/thread observations (batch 2)

The specification now declares each case independently in `expectations.json`:
a stable arbitrary name, guest argument, category, coverage children, and the
expected termination `{"code": n}` or `{"signal": n}`. Every declared child has
one or more exact observed records or a covered case exit. The old 37 selectors
and 184 observations retain their labels and 57 exact known-failure records.
A record's identity is now (case name, syscall number, observation number,
thread, round). The raw guest wire format is little-endian `<IIqII>` (24 bytes).
Each record is a separate write, preserving earlier values if a later record,
thread, process, or category fails.

One native ARM reference builds and records the same ELF for all cases.
Hosted translated jobs run the distinct categories in all three modes with
max-parallel 3; `--category syscalls`, `--category signals` or
`--category threads-process-memory-order` select the category for both run
and compare. Omit the argument for the complete native reference. The other
categories can be added when their real cases exist. Each case uses a private
temporary working directory and process group, including group cleanup on
timeouts. The final coverage gate requires every mode/category receipt with
the identical native-index digest, and independently reconstructs value
criteria from the same raw results and runner-specific oracle. One missing
category or case fails while retaining evidence from the others.

In addition to a literal integer value (or hexadecimal string), an expectation
may be a range with two independent bounds, an allowed set, a relation to a
separate raw observation in the same case, or a conjunction of criteria.
`{"host_value": "..."}` can read an independent same-runner oracle.
Examples use the real spawned PID, parent's PID, affinity CPU set,
monotonic ns bounds measured before/after the child and the relationship
between the real clone result, its distinct returned TID, parent/child TID
fields, and two rounds of actual child-thread getpid/gettid. A separate
thread's exit must actually clear its TID while the parent remains alive.
The guest reports the actual FUTEX_WAIT return, including the permitted
wake/clear race (0 or EAGAIN), rather than a synthesized success. Signals target literal
process group zero inside the runner's newly created case session, never an
unchecked translated PID; actual SIGTERM (-15 process status) is expected.
The exec success case replaces its image with a controlled executable shell
fixture; the replacement receives guest argv and environment, writes the
actual eight argv bytes and exits 52. This tests that exec actually replaces
the process, **not** ARM-to-ARM re-exec or the guest loader's platform-env
unmangling. The missing-file exec case checks -ENOENT. The zero and 77 exits
have separate exact expected statuses.

The pinned source dispatch for getpid/gettid/getppid/getcpu/clock_gettime/kill
and futex is direct. The clone path in kernel_api/runtime_bridge.cc and
guest_os_primitives/guest_thread_clone.cc has separate VM/fork/vfork paths,
guest stack/TLS/sighand and host pthread/raw-clone handling, with glibc's
explicit parent/child TID setup and child clear-TID. The tested case
specifically exercises real shared-VM threads and both distinct TID pointers;
other paths and flags remain separately pending. Execve uses ExecveForGuest
in kernel_api/exec_emulation.cc, with null, unchanged, and platform LD-variable
mangling and guest unmangling paths: only the host-script argv/exit and absent
file case are scheduled here. The other fields, branches and programmer-level
features remain pending; do not infer general clone/exec/signal support from
these single cases. The new child catalog expands the source-derived
pending denominator.

The category-specific negative controls change only translated observations
or the observed exit: outside monotonic range, outside affinity set, wrong
parent TID relation, wrong SIGTERM and exec termination. They must exit 1 in
the appropriate category; the old exact-value, known-error, failure isolation,
and baseline-removal controls remain. No incorrect expectation is committed.

## Batch 3: tighter observations, actual signals and futex wake

The coverage job protects every prior heavy-evidence group from BASE, in
addition to the original observation and subitem lists. The active observation
change registry is only for the current PR. Entries already in BASE are
inactive: they may stay or be removed, and later PRs do not fail because of
them. An inherited old/replacement pair never authorizes a change
again, even if its reason is reworded, the replacements reordered, or an older
observation reappears. Git history retains the reviewed reasons.
The actual BASE registry is fetched just like the other lists. Hosted negative
controls remove a heavy group, try resurrection and rewording, and keep the
previous deleted/renumbered observation and retired-name controls.

The getcpu case selects the highest-numbered allowed **nonzero** CPU independently in the Linux
host launcher. Temporarily bind the launching thread to that single CPU
before Popen, verify the binding, restore the original launcher affinity as
soon as the child has been spawned, and compare the raw guest CPU to that
exact value. A synthetic return of 0 fails. The older child-TID wait race
accepts only 0 or EAGAIN: no interrupting signal is sent in that case, so
EINTR is not an allowed result. The separate futex case keeps a nonzero word
unchanged and another real cloned thread calls FUTEX_WAIT with the matching
value. FUTEX_WAKE must return exactly 1 (a real queued waiter) and the waiter's
actual return must be 0, not EAGAIN. Both operations are recorded separately.

B3 adds independent named cases for signal action round-trip (including
legacy-handler and SA_SIGINFO ABIs, alias old/new, default and ignore),
full mask block/unblock/set and errors, actual alternate-stack address/size/
flags/handler SP and on-stack disable rejection, nested handlers and masks,
and synchronous UDF in the probe. An ordinary tgkill case verifies its own
main PID/TID against the independent Popen PID before targeting only that
thread. In the actual SA_SIGINFO handler, numeric signo/si_code/pid/uid,
saved x10/x11, PC displacement from the exact ELF symbol, architectural
NZCV and FPSIMD frame header/FPSR/FPCR/v0 low and high are observed. The
handler edits the selected saved register and FP fields, and the assembly
caller observes actual returned values. This covers the ordinary signal
return path (native kernel sigreturn or translator's context restoration),
not unsupported direct rt_sigreturn with an arbitrary frame. The UDF
fixture records SIGILL code, actual address/PC displacement and changed
saved register at a known program instruction, then resumes at the next
instruction in the same probe.

For asynchronous interruption the guest publishes a pipe's real fd; the
host observes its own child in the actual kernel read syscall (matching fd
and sleeping state in /proc), then sends SIGUSR1 to that precise Popen PID.
Both native and translated receipts must contain this proof. The result
checks read EINTR (not merely return success), unchanged byte, handler count,
SI_USER and real sender identity. No external process, account, production
device, protected application, or anti-tamper path is tested.

The signal dispatch/wrapper audit is in the expanded syscall-subitems.json.
Claimed/unclaimed and wrapped signal actions, signal mask flags/errors,
alternate stack branches, normal signal-frame restore and tgkill paths
not exercised by these fixtures remain pending. Only x10/x11 and selected
FP/v0 fields are covered here: full register/FP-state features, SIGSEGV
fault-frame checks, valid custom restorer ABI and a signal while executing
verified hot translated code remain named pending, not passed by the new
representative cases. There is no product code change in this batch.

Observed in hosted [CI 52271526703 attempt 2](https://github.com/ModAVD/ModAVDDigitalis/actions/runs/52271526703/attempts/2): the separate ARM64 native reference agreed with the two exact ABI criteria, and each translated mode completed all 53 named cases with 337 observations (316 correct, the previous 19 exact known wrong, and two new wrong values; no missing observations). The two observed differences were saved PC delta 0 -> -4 after self tgkill and synchronous UDF SIGILL si_code 1 -> -6. They are separately checked, exact known failures for each mode, not successes or relaxed expectations. The raw reference, three reports, and coverage receipt are retained by that run. Other new observations, including the actual futex wait/wake and the independent nonzero pinned CPU, passed in the same attempt. No product investigation or change is included here.

## Batch 4: owned mappings, raw workers and ordinary signal frames

The first getcpu invocation and its previous exact predicates are unchanged.
If the independent runner affinity includes more than two CPUs and at least
two are nonzero, a separate invocation of the very same probe is pinned to
the second-highest nonzero CPU. The second raw return/value must be exactly
0 and that CPU, respectively; the compare and aggregate jobs recompute the
expected pin, ensure it differs from the primary, and retain the extra raw
transcript and per-side pin receipt. With only one distinct permitted nonzero
sample, the report explicitly records the unavailable second pin; it is not
a second measured value. The optional repeat does not inflate distinct
subitem coverage.

The five memory syscall parents are split according to the public
arm64-to-x86-64 dispatch, `kernel_api/runtime_bridge.cc` wrappers and ordinary
`kernel_api/sys_mman_emulation.cc` mapping operations; madvise is direct.
The source catalog explicitly retains unused ordinary flags, alternative
remapping paths, file/ELF and platform-specific mapping cases, protected
mapping restrictions and untested advice/error paths. Tests only allocate
and operate on the probe's own disposable memory or file. They check actual
zero/data bytes, private versus shared file effects, anonymous DONTNEED,
mapping alignment, remap retention/extension, ordinary return codes and
unmap. Two code-related cases contain only a fixed arithmetic return on
owned pages: change RW to RX, call, change RX back to RW, alter the constant,
perform ordinary instruction-cache maintenance, restore RX and call again;
and repeatedly call the unchanged return while updating the adjacent private
data page, checking the exact result sum, wrong-value count and last data
word. No RWX, arbitrary mappings, concurrent executable-page modification,
internal protected address probes, or product defect reproduction are
included. Repeated neighbor calls don't by themselves prove the heavy tier,
nor isolate cache-maintenance effects from mprotect, so those stronger
features stay pending.

The raw thread cases use only Linux clone, per-worker independent stacks
and actual clear-child-tid waits — no pthread_join dependency. Both real
worker TIDs must match the clone returns and the actual parent-TID pointers,
and their clear-TID words must become zero. The add case executes real
exclusive-load/store increments and checks both iteration counts and final
sum; the swap case performs real exchange and release/acquire handoff,
checking both per-worker prior-value sums, wrong counts and final token.
The classic MP protocol is measured using explicit DMB and LDAR/STLR,
and SB with DMB rejects the forbidden double zero. Each has actual finite
round and result checks; other litmus variants remain explicitly pending.
Ordinary futex probes measure mismatch/timeout/private, realtime flag,
bitset match/nonmatch, actual queued requeue and compare-requeue, WAKE_OP
including a genuinely queued waiter and its side-effect word, uncontended
PI/trylock/PI2/unlock ownership words, and legitimate obsolete/invalid command
and unaligned own-word returns. PI requeue/handoff variants and futex-EINTR
remain pending, as do out-of-scope unsafe pointer/protection scenarios.

A separate self-directed ordinary SIGUSR1 probe seeds every GPR and reads every saved register except the explicitly
deferred saved-x0 field (all post-return GPRs are still read)
and every vector register, the saved/current SP and FPSR/FPCR. It captures
the actual restored values without modifying the signal frame. The controlled
SIGSEGV case allocates its own page, removes access by ordinary mprotect,
then checks the denial signal and its real address/register/PC context; its
handler immediately exits, never bypasses the denial, changes protections,
or resumes the faulted load. The hot signal case only targets the harness's
own disposable child; the actual handler must report a PC within the known
loop, ordinary signal values and real resumption. A two-gear receipt
additionally requires a separate installed-heavy-region proof covering the
loop. It cannot infer hot translated execution from a successful exit.
All new counts are planned until real CI results arrive; any fixture which
cannot yield reliable reference/actual evidence will remain pending.



First hosted run [52346119784](https://github.com/ModAVD/ModAVDDigitalis/actions/runs/52346119784)
on head 02d6370 produced real native and mode evidence: the independent
reference, component, all syscall and all raw-thread/memory-order shards
passed; every first/second CPU receipt observed primary 3 and secondary 2
with raw `[0,2]`. The only new signal value discrepancy was saved x0 in
the handler (native 0, each observed translated value dynamic). It cannot
be represented by the existing exact numeric known-failure mechanism.
No broader waiver is introduced. That specific saved-frame field and the
unqualified all-register feature remain explicitly pending; every other
saved GPR and all post-return GPRs including x0, all FPSIMD values and ordinary
SP/FP state are still tested. [Original coverage receipt](https://github.com/ModAVD/ModAVDDigitalis/actions/runs/52346119784/artifacts/18074455451)
and mode reports retain all original values.

Two-gear hot-loop proof initially failed because the harness could not
read its own newly generated profiling report. Use the existing ordinary
own-report access convention only for a freshly generated regular file,
without following symlinks or changing another owner's permissions. The
actual host signal/PC/heavy-evidence requirements are unchanged. A new
full hosted run is required; the earlier values are evidence, not proof
of the next head.
