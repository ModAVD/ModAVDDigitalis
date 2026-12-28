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
subitem coverage. The aggregate gate changes a copy of the actual secondary
receipt to a zero CPU (or an incorrect run status if unavailable) and requires
the normal receipt validator to reject it.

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
word. The modified-code case calls once before and once after the rewrite;
it does not prove that a retranslated region had already been installed before
the rewrite (`smc/rewrite-after-installed-translation` remains pending).
No RWX, arbitrary mappings, concurrent executable-page modification,
internal protected address probes, or product defect reproduction are
included. Repeated neighbor calls don't by themselves prove the heavy tier,
nor isolate cache-maintenance effects from mprotect, so those stronger
features stay pending.

The raw thread cases use only Linux clone, per-worker independent stacks
and actual clear-child-tid waits — no pthread_join dependency. Both real
worker TIDs must match the clone returns and the actual parent-TID pointers,
and their clear-TID words must become zero. The add case executes real
exclusive-load/store increments: both real workers independently announce
readiness before a single parent release opens their common start gate. Both
readiness flags, iteration counts and final sum are checked; the swap case performs real exchange and release/acquire handoff,
checking both per-worker prior-value sums, wrong counts and final token.
The classic MP protocol is measured using explicit DMB and LDAR/STLR,
and SB with DMB rejects the forbidden double zero. These litmus cases each
run 128 rounds and have no corresponding no-barrier control; observing no
forbidden outcome is not proof of correct barrier implementation. Other
litmus variants remain explicitly pending. The two bare clone workers have
completed normally in this suite; the causes of the three pthread_join
scenarios reported in #39 have not been investigated. This test does not
distinguish the pthread/libc layer from the prior fixture.
Ordinary futex probes measure mismatch/timeout/private, realtime flag,
bitset match/nonmatch, actual queued requeue and compare-requeue, WAKE_OP
including a genuinely queued waiter and its side-effect word, uncontended
PI/trylock/PI2/unlock ownership words, and legitimate obsolete/invalid command
and unaligned own-word returns. PI requeue/handoff variants and futex-EINTR
remain pending, as do out-of-scope unsafe pointer/protection scenarios.
For WAKE_BITSET, bounded polling of the real owned worker's task state must
observe sleeping S after readiness just before WAIT. The nonmatching mask 2
must return zero, followed by another sleeping S and an unfinished waiter;
then the matching mask 4 must return one on its single call, and the waiter's
actual WAIT_BITSET result must be zero. A premature initial wake cannot
satisfy all these observations.

A separate self-directed ordinary SIGUSR1 probe seeds and reads every saved
and post-return GPR, every vector register, the saved/current SP and FPSR/FPCR.
It captures
the actual restored values without modifying the signal frame. The controlled
SIGSEGV case allocates its own page, removes access by ordinary mprotect,
then checks the denial signal and its real address/register/PC context; its
handler immediately exits, never bypasses the denial, changes protections,
or resumes the faulted load. The hot signal case only targets the harness's
own disposable child; the actual handler must report a PC within the known
loop, ordinary signal values and real resumption. A two-gear receipt
additionally requires a separate installed-heavy-region proof covering the
loop. It cannot infer hot translated execution from a successful exit.
The aggregate negative control removes only the heavy proof in a copy of
the actual two-gear receipt; the same normal validator must reject it.
The source catalog explicitly leaves unmeasured variants pending.



First hosted run [52346119784](https://github.com/ModAVD/ModAVDDigitalis/actions/runs/52346119784)
on head 02d6370 produced real native and mode evidence: the independent
reference, component, all syscall and all raw-thread/memory-order shards
passed; every first/second CPU receipt observed primary 3 and secondary 2
with raw `[0,2]`. The new signal value discrepancy was saved x0 in the handler: native 0;
interpret-only 2434, lite 2213, two-gear 2427, each exactly the same probe's
actual own PID (the first argument of its own tgkill). The post-return x0
was zero as expected. The review restores the saved-field observation and
records exactly one of three classes: 0 if raw x0 is zero, 1 if raw x0 equals
the probe's actual getpid, and 2 otherwise. The native criterion remains 0;
three exact class-1 wrong values are registered, not passes. Class 2 and a
changed-to-correct class 0 both fail the existing exact-error gate. The raw
register and actual getpid remain in the binary transcript and each group
receipt; that PID is independently checked against the spawned child, and
the aggregate recomputes the class from the receipt. Every other saved and
post-return GPR, all FPSIMD values and ordinary SP/FP state remain gated. [Original coverage receipt](https://github.com/ModAVD/ModAVDDigitalis/actions/runs/52346119784/artifacts/18074455451)
and mode reports retain all original values.

Two-gear hot-loop proof initially failed because the harness could not
read its own newly generated profiling report. Use the existing ordinary
own-report access convention only for a freshly generated regular file,
without following symlinks or changing another owner's permissions. The
actual host signal/PC/heavy-evidence requirements are unchanged.
The subsequent exact hosted run [52352604690](https://github.com/ModAVD/ModAVDDigitalis/actions/runs/52352604690)
on 5bf9e51 passed all-checks, with all 72 case exits and 718 observations in
each mode: 697 correct and 21 prior exact known wrong, zero unexpected and
zero missing. Its coverage receipt had 419 measured subitems, 402 correct in
all modes, 17 measured but wrong and 733 pending. The raw second CPU sample
was [0,2] with primary 3 on the reference and all three modes. The owned hot
loop resumed correctly; the two-gear mode had an independently observed
installed heavy translation covering its ELF loop symbol, not inferred
from its returned value. [Two-gear signal evidence](https://github.com/ModAVD/ModAVDDigitalis/actions/runs/52352604690/artifacts/18077271269).
The final reviewed B4 head 64b00a4 succeeded in exact hosted
[run 52366489370](https://github.com/ModAVD/ModAVDDigitalis/actions/runs/52366489370):
72 case exits and 725 observations per mode = 703 correct, 22 exact known
wrong, zero unexpected and zero missing. In the [coverage receipt](https://github.com/ModAVD/ModAVDDigitalis/actions/runs/52366489370/artifacts/18081996801),
420 subitems were measured, 400 correct in every mode, 20 measured wrong,
731 pending. The restored saved-x0 measurement produced native 0 (getpid
2244), and translated raw x0 equal to the respective own getpid
2518/2322/2232 (class 1); post-return x0 was zero on all sides. Both new
receipt negative controls rejected their corrupted copies. The bitset
waiter and raw add readiness gates passed. No historical count substitutes
for evidence from a changed head.

## Batch 5: finite classical memory-order litmus observations

This next batch schedules the 22 remaining declared classical litmus
variants, not the entire program-test backlog. Two workers, or four for
independent reads of independent writes (IRIW), run 128 rounds on private
ordinary aligned words. All workers announce readiness before the parent
releases the first epoch. Each round resets both words and the per-worker
result slots, releases one epoch, and waits for each real worker's completion
before recording its returned values and the actual final words. Worker
TIDs, distinctness, the parent/clear-TID words, readiness, and final epochs
have independent criteria. The raw pair is encoded as two complete 32-bit
words in a 64-bit observation; no value is masked into the legal {0,1}
domain. For IRIW both pairs are independently retained. The final words must
be (1,0) for CoRR and (1,1) for the other patterns, in every round.

The five primitive choices are plain LDR/STR; those same accesses with DMB
ISH between the two relevant operations; LDAR/STLR; relaxed identity RMW
reads and desired-value writes with actual LDXR/STXR retry loops; and relaxed
identity LDADD (zero increment) reads and SWP writes. The latter two are
RMW variants, not equivalent to a pure load. All access pairs in a worker
are sequenced without intervening harness synchronization. In particular,
unordered and ordered LB/IRIW variants have the same topology, different
primitive/order choices. The previously measured MP/DMB, MP/LDAR-STLR and
SB/DMB cases keep their original code, criteria and coverage.

The raw reader pair ordering is: CoRR reads x twice after an independent
writer; LB reads x and y before respectively writing y and x; IRIW readers
read x then y and y then x, with independent x/y writers; MP reads the
publication flag y and payload x after the writer stores x then y; SB
writes x/y then reads the other word y/x. This describes the two words in
each reported pair, not a forced ordering of independent workers.
Each CoRR pair must be coherent (not 1,0). For ordered LB, both 1 is forbidden.
For ordered IRIW, two opposite reader pairs both (1,0) in the same round are
forbidden; the second-pair criterion derives from the first raw pair on the
same side and round. The aggregate independently recomputes that criterion
and rejects a corrupt copy of one actual receipt with opposed pairs.
For the release/acquire (RCsc) SB variant, both 0 is forbidden. For the
relaxed LB, IRIW, MP and SB variants, the gate checks every actual read is
0 or 1 and every final value/worker lifecycle as specified; differing legal
outcome frequencies are not errors. The report retains round-level raw
values and an outcome distribution for the independent native ARM runner
and each translated mode separately. It never substitutes the native
sample's distribution for an architectural criterion.

A finite 128-round sample can show observed wrong values or a forbidden
outcome, and validates actual worker completion and data. A lack of a
forbidden outcome cannot prove the architecture's synchronization behavior,
barrier correctness or statistical equivalence across modes. In particular,
the unfenced controls need not produce a weak outcome in these finite runs.
The two-gear mode has no independent installed-heavy proof for these
litmus cases; the standard mode is measured, not a prescribed tier. The
remaining ordinary mapping, installed-translation rewrite, nested signal,
and file-syscall program tests are left in the existing pending list for
later batches. No product implementation or patch is changed.

