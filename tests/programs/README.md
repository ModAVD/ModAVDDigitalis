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

Coverage reconciles the actual source-tree syscall switch exported by the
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
canaries. CI logs program headers. `s2-zero-filesz-elf` now tests such a
program on its own.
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
With zero, one or two ready events, the epoll probe checks both 64-bit halves
of every unused slot in a four-event array. Each byte starts with a distinct
value so an in-place copy between unused slots is visible.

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

The ARM64 guest translates pipe2 flags before dispatch. fcntl forwards
the three OFD lock commands with the LP64 flock layout. File metadata
and epoll event conversions check the guest buffer before reporting success.
The Linux runner still leaves Android-only branches pending.

## Named cases, categories and real process/thread observations (batch 2)

The specification now declares each case independently in `expectations.json`:
a stable arbitrary name, guest argument, category, coverage children, and the
expected termination `{"code": n}` or `{"signal": n}`. Every declared child has
one or more exact observed records or a covered case exit. The original 37
selectors and 184 observations retain their labels. The initial run recorded 57
exact failures. With one or two events ready, all ten observations of unused
`epoll_pwait` slots must now match native ARM in each mode.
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
and futex is direct. The clone path in src/binary_translation/kernel_api/runtime_bridge.cc and
src/binary_translation/guest_os_primitives/guest_thread_clone.cc has separate VM/fork/vfork paths,
guest stack/TLS/sighand and host pthread/raw-clone handling, with glibc's
explicit parent/child TID setup and child clear-TID. The tested case
specifically exercises real shared-VM threads and both distinct TID pointers;
other paths and flags remain separately pending. Execve uses ExecveForGuest
in src/binary_translation/kernel_api/exec_emulation.cc, with null, unchanged, and platform LD-variable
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
arm64-to-x86-64 dispatch, `src/binary_translation/kernel_api/runtime_bridge.cc` wrappers and ordinary
`src/binary_translation/kernel_api/sys_mman_emulation.cc` mapping operations; madvise is direct.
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
word. The original modified-code case called once before and once after the
rewrite; it did not itself establish a previously installed translation.
The later warmed rewrite case established that ordinary feature in completed
CI 52455682675. Its existing observations remain valid for
`smc/rewrite-after-installed-translation`, but do not distinguish standalone
cache-maintenance behavior. That has its own cases, see
[code rewriting without mprotect](#code-rewriting-without-mprotect).
No RWX, arbitrary mappings, concurrent executable-page modification,
internal protected address probes, or product defect reproduction are
included. Repeated neighbor calls don't by themselves prove the heavy tier.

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
completed normally in this suite. The three pthread_join scenarios reported in
#39 hung because `clone3` lost `child_tid`; `tests/insn/memory-aux.py` runs them
again since that is fixed.
Ordinary futex probes measure mismatch/timeout/private, realtime flag,
bitset match/nonmatch, actual queued requeue and compare-requeue, WAKE_OP
including a genuinely queued waiter and its side-effect word, uncontended
PI/trylock/PI2/unlock ownership words, and legitimate obsolete/invalid command
and unaligned own-word returns. PI requeue/handoff variants and futex-EINTR
remain pending, as do out-of-scope unsafe pointer/protection scenarios.
For WAKE_BITSET, bounded polling must observe the real owned worker asleep
(state S) in its own WAIT: `/proc/self/task/<tid>/syscall` has to name the
futex call (98 on ARM64, 202 on an x86-64 host) and the address of the word it
waits on. S alone is not enough, because a worker also sleeps while it waits for
a lock of the translator on its way to the call. If that file cannot be read,
the case says so on stderr and exits with 166. All cases below that wait for a
sleeping worker do this; the pipe case requires write (64 or 1) and the
descriptor. The recorded value is still 83. The nonmatching mask 2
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
own disposable child, once its main thread has used at least five clock ticks
of CPU time after its marker; the actual handler must report a PC within the known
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

## Batch 5 actual outcome receipt

Exact head 01f6d3f2 in [CI 52381805723](https://github.com/ModAVD/ModAVDDigitalis/actions/runs/52381805723) completed all-checks: 94 case exits, 7,321 observations per mode = 7,299 correct + 22 exact existing known wrong, zero unexpected and zero missing. The [coverage receipt](https://github.com/ModAVD/ModAVDDigitalis/actions/runs/52381805723/artifacts/18088672312) has 442 measured subitems, 422 correct across all modes, 20 measured wrong and 709 pending. All 22 new litmus groups actually completed 128 rounds each on each side, all 6,596 new observations correct in every mode. The table below lists outcomes in the test's permitted sets which were *not observed* in that exact finite sample, not a claim that every such outcome is architecturally possible. `01` denotes a complete raw pair (0,1); `01/10` denotes both IRIW reader pairs.

| B5 case | native ARM | interpret-only | lite-translate-or-interpret | two-gear |
|---|---|---|---|---|
| litmus-corr-dmb | 01, 11 | 00 | none | none |
| litmus-corr-ldar-stlr | 01 | 00 | none | none |
| litmus-corr-ldxr-stxr | 00, 01 | 00 | none | none |
| litmus-corr-lse | 00, 01 | 00 | none | none |
| litmus-corr-plain | 11 | 00 | none | 01 |
| litmus-iriw-dmb | 00/00, 00/10, 01/00, 01/01, 01/10, 10/00, 10/01, 11/01, 11/10 | 00/00, 00/01, 00/10, 01/00, 01/01, 01/10, 10/00, 10/01, 11/10 | 00/10, 01/00, 01/01, 10/00 | 00/01, 01/01, 10/00, 10/01 |
| litmus-iriw-ldar-stlr | 00/00, 00/01, 01/00, 01/01, 01/10, 01/11, 10/00, 10/01, 10/11, 11/01 | 00/10, 00/11, 01/01, 10/11, 11/00, 11/01, 11/10 | 01/01, 10/00, 10/11 | 00/01, 01/01, 10/11, 11/10 |
| litmus-iriw-ldxr-stxr | 00/00, 00/01, 00/10, 01/00, 01/01, 10/00, 10/01, 10/10, 10/11, 11/10 | 00/01, 00/10, 01/01, 10/00, 10/01, 10/10, 11/10 | 00/10, 01/00, 01/01, 01/10, 10/00, 10/10, 10/11, 11/00, 11/10 | 00/00, 00/01, 01/01, 10/00, 10/01, 10/10, 10/11 |
| litmus-iriw-lse | 00/00, 00/01, 00/10, 01/00, 01/01, 01/10, 10/00, 10/10, 11/10 | 00/10, 01/00, 01/01, 10/00, 10/10, 10/11, 11/00, 11/01, 11/10 | 00/00, 00/10, 01/00, 01/01, 01/10, 10/00, 10/01, 10/10, 11/10 | 00/10, 01/01, 10/00, 10/10 |
| litmus-iriw-plain | 00/00, 00/01, 00/10, 01/00, 01/01, 01/10, 10/00, 10/01, 10/10, 10/11, 11/01 | 00/00, 00/10, 01/00, 01/01, 01/10, 10/00, 10/10, 10/11, 11/00, 11/01, 11/10 | 00/10, 01/00, 01/01, 01/10, 10/10, 10/11, 11/00, 11/01, 11/10 | 01/01, 01/11, 10/10 |
| litmus-lb-dmb | 01, 10 | 01, 10 | 10 | none |
| litmus-lb-ldar-stlr | 10 | none | 10 | 10 |
| litmus-lb-ldxr-stxr | 01, 10, 11 | 01, 10, 11 | 11 | 11 |
| litmus-lb-lse | 01, 11 | 11 | 10, 11 | 11 |
| litmus-lb-plain | 01, 10, 11 | 10, 11 | 11 | 11 |
| litmus-mp-ldxr-stxr | 00, 10 | 00, 10, 11 | 10 | 10 |
| litmus-mp-lse | 00, 10 | 00, 10 | 10 | 10 |
| litmus-mp-plain | 11 | 10 | 10 | 10 |
| litmus-sb-ldar-stlr | 10 | none | 10 | none |
| litmus-sb-ldxr-stxr | 00, 01, 10 | 00, 01 | 00, 10 | 00 |
| litmus-sb-lse | 00, 10 | 00, 10 | 00, 10 | 00 |
| litmus-sb-plain | 11 | 00, 01 | none | 00 |

For relaxed SB in that run, (0,0) was observed 35 native, 0 interpret-only, 27 lite and 0 two-gear times out of 128. Interpret-only and two-gear therefore had low finite-sample sensitivity in that control. Lack of a weak outcome in a permitted set is not evidence of stronger ordering or a fault. The full actual distributions and per-round values remain in the exact CI receipt.

## Batch 6: independently warmed access kernels

This next set adds eight warmed ordered SB/MP/LB/IRIW variants (DMB and LDAR/STLR) and one warmed plain SB sensitivity control. The original B5 x/y/results/epoch and the new B6 layout use separate 128-byte alignment (distinct 64- or 128-byte cache lines), independently checked from the probe's own ELF symbols. New B6 per-worker result slots also have 128-byte strides.

The scored branch-free memory access sequences have separate ELF begin/end-of-memory-operations symbols. Each raw worker actually executes its own selected kernel 32,768 times on ordinary private scratch words, reporting the real warm-call count, full return sum and final words. The same function pointer and same immutable instruction bytes are invoked for scoring on the shared owned probe words. Only after every worker's warmup finishes does the guest publish its marker and wait for a host score-release byte. In two-gear, the hosted harness must read a fresh regular profiling map from its own Popen process, proving that a single installed heavy region covers *every* instruction in each required memory-operation span (including DMB, LDAR/STLR); IRIW and MP require both writer and reader kernels. Process identity, layout and exact kernel requirements are revalidated in the comparator and aggregate. Only then is scoring released. Native ARM, lite and interpret warm the same kernels and use the same release handshake, but never claim installed-heavy evidence. Missing any required span fails, and the negative control removes one line from a copy of each actual two-gear receipt to verify this. The earlier SVC-region requirements and all existing observations remain intact.

Non-SB ordered cases score 128 rounds; ordered SB now scores 16,384 and plain SB 2,048. All original 512 ordered SB records remain and the compact additional-round declaration expands into the same three exact per-round records through round 16,384; comparison, summary and future baseline snapshots check every expanded record. The earlier finite-sample distributions below refer to the earlier 512-round gate. The completed larger gate in CI 52455682675 measured zero forbidden outcomes in each ordered variant and 15/0/4/62 relaxed (0,0) outcomes in ARM/interpret-only/lite/two-gear respectively (2,048 rounds each); the interpret-only relaxed sample still has low finite-sample sensitivity. A fixed small alternating pre-access delay in the SB workers varies relative starts before each kernel, equally across modes; it is bounded independently of observed outcomes. Score records preserve all raw read pairs, high halves for single-word returns, writer returns where applicable, final words, actual worker identities/readiness/termination and the warmup receipts. Full raw values and every round's finite distribution are gated. No equality of legitimate outcome frequencies is required. The exact CI coverage artifact labels each mode with zero observed (0,0) in the plain SB control as low finite-sample sensitivity. It remains a sample, not a proof of barriers, architecture correctness or statistical equivalence. No product implementation, source-layout assumption or protected-address behavior is modified or investigated.

### Ordinary owned process and signal cases

The fork-style raw clone uses SIGCHLD with the original stack and no shared
VM, namespace, or privilege flags. The parent and its actual child record
both raw clone returns, original/current stack positions, process identity,
actual child gettid and getppid, private-word values before/after the child
write, and wait4's actual returned child ID and termination status. The
child exits 42 and the parent retains its original private word. This is
basic clone/fork semantics, not all clone flags, libc fork or every wait4
operation. The latter remains on the appropriate pending list.

The hosted fixture copies only the exact current compiled guest ELF into
its case directory. Ordinary self-exec uses the actual initial argc, argv0
length/leading bytes/equality, selector length/bytes, same process PID and
an ordinary literal environment marker (or the null envp variant). Only the
replacement image yields the specified exit 53. Invalid ELF format and an
ordinary file without execute permission have their own actual errno gates.
No external executable, LD injection, malformed pointer or protected
resource is tested. Remaining process flags and environment variants stay
pending.

The extended ordinary self-signal cases test a high mask bit, nonzero mask
replacement, old/new alias, null set/query forms, blocked-and-unblocked
pending delivery and its actual saved mask. The alternate-stack case
observes actual initial/cleared pointer/size, alias old state, query without
output, both nested handlers' SP on the same owned alternate stack, actual
SS_ONSTACK flags, entry/resume order and saved/restored signal masks. The
signal frame is observed and never modified by these cases. A separate
SA_RESTART case uses the existing independently attested real blocked pipe
read before sending SIGUSR1 to the actual spawned child; the handler writes
one byte to its own pipe and the original read must return that byte with
count one. The prior EINTR case and its criteria remain untouched.

The literal real-time queue uses only the independently verified self PID
and TID, blocks one ordinary real-time signal, queues two tgkill deliveries
and three legitimate own rt_tgsigqueueinfo payloads, and unblocks. All five
actual deliveries, codes, sender identities, attached FIFO values, and
pending-mask/count transitions have explicit criteria. The queue marker is a
new program feature, not a claim that every rt_tgsigqueueinfo/rt_sigpending
path is covered. No other process or signal policy is manipulated.

The first B6 portion schedules 19 named cases (nine warmed litmus, five
process, five signal including the isolated alternate-stack alias).
The original increase of 12,376 explicit values and 10 compound features
was before the extra alias and ordered SB expansion; the latter adds
95,232 per-mode raw score records. The 32 previously pending ordinary
subitems retain actual fixture criteria. These are scheduled until the independent hosted run completes.
Later thread/process flag variants, signal cases, ordinary installed-code
rewrite, remaining futex and file/mapping cases are expressly not counted.


### Queued futex fixture: wait for the real waiter and bound the retry

The native reference and every translated mode use the same test. REQUEUE,
CMP_REQUEUE and WAKE_OP first require the owned worker to be sleeping in its
own WAIT (state S, recorded as raw value 83). In the earlier completed run the queue operation was issued once.
The original operation arguments and exact final values stay unchanged.
See the bounded in-process pre-call handling below. The Linux futex wait path
can retry internally after a spurious wake, restoring the original
wait address; see [Linux waitwake.c, __futex_wait](https://github.com/torvalds/linux/blob/master/kernel/futex/waitwake.c).
This is a possible explanation for the native CMP_REQUEUE result in
[CI 52399132814](https://github.com/ModAVD/ModAVDDigitalis/actions/runs/52399132814),
not a demonstrated kernel defect or translation failure.

Only REQUEUE/CMP_REQUEUE, only an otherwise complete successful probe with
the exact operation/source-wake/destination-wake triple (1,1,0), can start
a fresh probe with fresh owned worker/words. At most three attempts in
total; the final attempt must yield (1,0,1), and all other per-attempt
observations and exit status must satisfy their exact original criteria.
No fresh-process retry for WAKE_OP, final zero moved, wrong wait result,
other wrong values, missing records or an abnormal exit. The new
in-process handling below does not broaden this outer gate. The numbered binary and stderr files,
raw observations and attempt count are retained. The final scored binary
is an unmodified copy of the last attempt. Both comparison and aggregation
verify history and the final values. A hosted summary negative control
substitutes three transient receipts and requires a nonzero result with
"no clean final queue attempt" even if the scored report originally passed.
This adds three real sleep-state observations, not synthetic measured
values or any change to the known-error list.


### Batch 6 first actual run and isolated re-exec/altstack revision

[Run 52405165907](https://github.com/ModAVD/ModAVDDigitalis/actions/runs/52405165907)
at the earlier exact head f040db7 measured the three thread/process-memory
shards successfully. Each of the three queued futex cases was clean on
attempt 1, all actual sleeping measurements 83; REQUEUE/CMP_REQUEUE returned
(1,0,1), and WAKE_OP (1,0,0), for native and all translated modes. All nine
warmed groups included the required installed-heavy proof before scoring
(13 required access spans in that run). The warmed plain SB 2,048-round
control observed (0,0) native / interpret-only / lite / two-gear = 3 / 0 /
11 / 7 respectively. Interpret-only therefore still has **low finite-sample
sensitivity** to that outcome. Ordered SB yielded no forbidden (0,0).
These are the earlier run's observed ordinary values, not the revised
head's full-CI verdict. The earlier full coverage receipt had 19,700
scheduled observations per mode: 19,653 correct, 22 older exact known
wrong, 9 unexpectedly wrong and 16 missing; 476 measured subitems, 456
correct in all modes and 685 pending/failed. Other jobs were stopped.

The two owned ELF replacement probes returned ENOEXEC on the translated
host because its disposable Linux job had no product ARM ELF binfmt entry.
Native was correct. The hosted-only fixture now copies the actual product
ARM executable definition from the same built source tree into the hashed
host-runner artifact, uses its unchanged exact magic, mask and preserve-
argv0 flag, verifies the single registration, and removes only what it
created at the end. The interpreter is restricted to the two disposable
probe paths. The test-specific entry point invokes the same normal product
Run() and runtime without changing product sources or patches; it lives
only in the ephemeral test build tree. Its native adapter forwards the
actual original argv and the full original environment unchanged, then
appends the two host-only configuration entries separately. The runner
copies only the original entries to the normal guest loader. This avoids
a shell adding variables to an originally empty environment, and retains
the original argc, argv0, selector, marker, empty environment and PID
criteria. No registration on ARM native or other Linux categories, no alternate
interpreter on setup failure and no skip. The Linux CI entry is explicitly
test-only. The Android program shard exercises the actual installed
component's normal system registration, with its ordinary shell identity.

The ordinary alternate-stack alias test is now separate and never sends a
signal. In all three translated modes the earlier installed pointer was
zero (native the independently resolved owned ELF symbol, then 4983872)
and size was zero (native 65536). These two measured differences have
exact entries; the pointer expects only the independent ELF symbol and
allows only actual zero, not other addresses. The direct alias flags
query is a strictly checked raw field (expected zero). Hosted run
52416855399 confirmed the beforehand source-derived exact actual value of
2 in all three modes; the independent ARM reference was 0. Any value
other than the measured 2, including an unexpected pass of 0, remains a
failing gate. Separate input/output
in the nested test allows it to exercise the actual enabled stack. Its
old raw stack, order, signal and mask criteria remain; the observed
ordinary inner saved mask 512 -> 0 is separately registered. The earlier
dependent on-stack and pointer failures are not suppressed or given
variable-value exemptions. Known unexpected passes and other values
still fail. A report-only negative mutation rejects a different pointer
value. All previous 66 exact known errors stay unchanged.

## Batch 6 remainder (stacked on the first Batch 6 PR)

This second piece adds 46 ordinary named probes and 883 explicit exact or
independently resolved observations per mode. The comparison and summary
completed in CI 52455682675, including all six initially omitted cases.
Before the coverage-only correction, each translated mode measured 115,816
correct returned values plus 29 exact established known errors, with zero
unexpected or missing values (115,845 scheduled observations, plus 159
named-case exits for the combined batch). Another 36 previously unsplit
pending syscall parents gained 44 independently checked, named ordinary
subitems; their other forms and errors remain pending. No parent is
pretended complete simply by making one successful call, and a measured
known error is not counted as correct. The catalog is not complete.

- The ordinary self-owned return function is warmed with 65,536 real calls
  returning 17. A fresh own-work-directory marker identifies its exact
  eight-byte instruction span; two-gear must produce a fresh installed
  heavy region covering the complete span before the host releases the
  rewrite gate. Native and the other two modes use the same release
  handshake. The mapping is RW for changes and RX for execution, never
  writable and executable at once. The existing ordinary instruction-cache
  maintenance is used; after the gate the return must change to 29, and all
  128 subsequent calls, sum, errors and unmap results are checked. The
  comparator and aggregate require the actual receipt; the aggregate
  rejects a copy with the installed proof removed. The completed run
  52455682675 verified this warmed rewrite feature, not the independent
  effect of cache maintenance, which remains pending. Reviewed BASE
  requirements cannot be removed.
- Owned futex WAIT interruption and correctly paired PI wait/requeue use
  a single worker, seen asleep in that very call, exact waiter result, signal/owner
  identity, PI unlock and final words. The blocking-write signal case fills
  one private pipe, checks the worker actually sleeps, interrupts the owned
  worker once, then verifies every remaining byte and length. No retries
  for these new cases. Sixteen ordinary thread lifecycles verify actual
  clone return, worker ID, parent/clear-TID words and execution count.
  Shared-file/current-directory/handler effects and independent worker
  signal masks are tested with the same ordinary CLONE_THREAD flags.
  Own-signal cases check SA_NODEFER, reset-on-delivery, query-only actions,
  disabled alternate-stack fallback, and a real owned child's reported
  exit under SA_NOCLDWAIT. No third-party process is involved.
- Ordinary disposable file coverage includes seven 16-field stat cases:
  directory, nofollow symlink descriptor, sparse high-offset inode,
  empty path, nofollow, no-automount, relative directory FD. Every
  returned field is compared with an independently obtained host stat of
  that very object; both surrounding guard words are checked. The sparse
  file writes only two short actual extents, not a large allocation; exact
  64-bit seek/read/write and host-derived SEEK_DATA/HOLE are checked.
  Directory enumerations compare actual inode, opaque offset, record
  length, type and full names with an independent Linux host descriptor;
  cwd paths are compared as all zero-initialized 256-byte words and exact
  length. A normal file path's inode, hardlink counts, symlink target,
  rename/unlink, ordinary mode, create-mask, access, size, sync return
  and data are checked. Successful sync is not claimed to prove durability
  after a physical power loss.
- Returned flags and actual data are checked for ordinary open/descriptor
  forms, no-atime, O_PATH, unnamed temporary file, descriptor duplication
  and owned file/pipe notification configuration. Partial/zero-length,
  full/closed pipe, local socketpair, vector and positioned vector I/O,
  memfd and eventfd cases compare actual values, bytes, lengths, offsets
  and ordinary counter/seal state. No network connection.
- Own mappings check file offset, read-only mapping data, shared write
  and readback after msync, partial munmap and its actual mincore result,
  remap growth and retained/zero-extended words, standard advice return
  and data (MADV_FREE explicitly permits old or reclaimed zero), ordinary
  fork inheritance or wipe, and shared anonymous child/parent data.
  Advisory return/data tests do not claim a particular physical memory
  reclamation, hugepage allocation or kernel performance characteristic.

All of these use an owned temporary working directory/process and no product
or patch changes. The first Batch 6 PR was merged before the full run
52455682675; this measured the remaining ordinary cases and retains exact
known-error records separately from correct values. The third-review
coverage correction changes only what is claimed by the coverage catalog,
not any observation, expected value or existing gate.


### NEXT-b7: extended ordered SB, pre-call queue receipt, ordinary self-exec

The ordered warmed SB variants now schedule 16,384 real rounds each while
the relaxed sensitivity control stays at 2,048. The same warmed kernels,
full raw read values, upper halves and final words are retained for all
rounds. The compact spec extends the original round-512 criteria into
rounds 513–16,384 in the exact comparison, coverage aggregate and BASE
protection. The four worker completion observations now require the real
16,384 final epoch (reviewed old/new entries); ordinary score timeout is
120 seconds for only these longer variants. Original 128/512/2,048-round
historical distributions remain in the earlier reports. The first full run (52443642176, head c6c400610358c8e5aaa829c16294a4d220da4948)
measured all three translation modes and the ARM native reference. Both
ordered variants had zero (0,0) outcomes in 16,384 rounds on each side.
The 2,048-round relaxed control yielded 99 (native), 0 (interpret-only),
2 (lite-translate-or-interpret) and 125 (two-gear) in that first run.
Completed CI 52455682675 again found zero forbidden outcomes in each ordered
variant and 15/0/4/62 in the relaxed control. Thus the relaxed control
demonstrated sensitivity on native, lite and two-gear in these runs, not on
interpret-only. A finite sample with zero relaxed outcomes does not prove
that a particular outcome is impossible.

For kind-7 REQUEUE/CMP_REQUEUE, a zero with **still-unset immediately
before-call marker**, unfinished worker and both owned words unchanged
may be followed by a five-millisecond wait and new sleep check, at most
three operations. A zero after the marker is not evidence that waiting
had not started: ambiguous/internal-sleep zeros remain failures, as do
all-zero runs. WAKE_OP is never replayed, since it modifies the second
word even on a zero result. The number of actual operations, each raw
result and the pre-call proof are independently retained in each numbered
probe and its coverage receipt; the comparison and summary require
exact zero/proof pairs followed by one successful count, and sentinel
slots only for operations not called. The previous narrow whole-process
requeue retry, actual worker exit, source/destination wake and all
other exact predicates remain intact. No new known-error allowance.

The three new ordinary self-exec cases run the same owned ARM ELF with
a basename, an ordinary display label and a path-like display name that
is only a non-executable text fixture. The executed file supplied by the
caller is always the single owned test image. No alternative executable,
protected process or privilege-related path is exercised. Native ARM
receipts include the actual raw argc/name bytes, name match, preserved PID,
own /proc/self/exe readlink bytes and actual exit; the Linux three modes
compare each raw receipt and normalized result against that independently
verified run. The Linux entry is a test-only adapter, scoped to fixed
fixture filenames and display names; it does not substitute a different
executable or change product Run(). The Android program matrix shard
uses the existing exact installed-component and system-registration checks,
then the ordinary shell identity, with the same verified ARM ELF and native
receipts. Each failure or missing field is retained independently, and
the real CI matrix is a hard gate. The first full runs (52455682675 and
52520811650) verified the native results and measured all three names as wrong
in each translated mode and on Android: the runner looked for the program under
its argv[0]. It now uses the path that the kernel gives it, and there is no list
of known errors for these cases any more: each one has to match the native
receipt. The generic table rechecks the raw native and actual receipts for the
three names. The replaced-image identity and distinct executable-name items
remain listed as untested.

A fourth case gives argv[0] the name of a second executable copy of the same ELF in
the working directory. The kernel starts the file it was asked for, so
/proc/self/exe has to be that file and not the copy. Its Linux receipts are in the
same reports, but no item of the syscall catalog stands on them yet. The Android
item is `program:exec-argv0-distinct-executable-name`.

The same run measured the ordinary self-signal reset query retaining the
old test handler, and the owned symlink stat returning the observed run-time
access timestamp in place of its preset time. The exact classes preserve
raw receipts and compare against an independent ELF symbol or independently
observed case start/end plus preset stat. Any other class fails. Both errors
have been fixed since, and their entries are gone. Six ordinary memory/file cases had never run in a
matrix shard (84 missing values); they were assigned to existing syscalls
or threads shards and the spec/matrix category sets are checked in quick
CI. Their first translated measurements and the completed CI 52455682675
were all correct, with no unexpected or missing values in the combined
program suite. The warmed rewrite observation supports its named rewrite
feature, but standalone cache-maintenance coverage remains pending. No
full-catalog success is inferred from this revision.


## Main source changes after #1018 (previous run counts are historical)

The three modes now check the native results for packet-mode pipes, OFD
locks, four invalid file and epoll pointers, saved signal state, synchronous
SIGILL and alternate stack aliasing. These 16 observations per mode retain
their original criteria. The ten epoll_pwait discrepancies per mode are fixed
too, so main resets its earlier active list. The batch counts above describe historical runs, before the current source tree was measured.

The interpret-only negative control copies the real syscall transcripts
and checker into separate directories. Only that copy receives four
historical exceptions. It must reject a now-correct result, a changed
errno, a fault at another address and an exit without signal evidence.

## Source-tree integration (main 8e8d19db)

The product sources now live under `src/binary_translation/` and
`src/native_bridge_support/`; the source component list is
`component-files.txt`. Prior program numbers in this document and in the
PR are observations from their exact earlier CI heads, not current
measurements on the new source tree. Main's earlier known-error list was
reset for the merged fixes; this branch preserves only its nine additional
ordinary B observations and its separate 12 measured display-name
registrations. The ordinary one-shot signal flag is now explicitly
referenced by the new source; the result needs fresh independent measured
confirmation. The retained metadata and display-name observations also
require fresh evidence. No registration is retired by a source assumption.
The explicit label negative controls and main's independent historical-copy
negative control both remain. CI and all product changes are inherited from
main; full CI remains a maintainer decision after main's first full run.

## Batch 8: ordinary read-only state, local I/O and signal delivery

This batch adds seven independent ordinary cases with 1,063 planned
value observations per mode. The same freestanding AArch64 reference and
three mode comparisons remain the gate; this section describes planned
coverage, not a measured result until the exact hosted CI succeeds.

- Ordinary realtime, raw/coarse monotonic and boottime queries use
  independently read host clock bounds and exact ordinary resolution
  fields. Raw times, structure guards and combined timestamps are checked.
  Read-only own UID/GID/group list, inherited NOFILE/STACK limits, scheduler
  policy/priority range and normal yield use independent host baselines.
  No credential, limit, scheduling policy or system clock is changed.
- Zero-timeout pipe readiness before a write, after the exact eight-byte
  write, and after the matching read checks both ready count and mask with
  ppoll and pselect6. The ordinary local socket type/error, file advice with
  data readback, and disarmed nonblocking timer descriptor check actual
  flags, lengths, bytes and time fields. Other forms and errors remain
  explicitly cataloged; a normal success is not claimed to cover every
  supported syscall variant.
- One ordinary signal sender in the same process sends a single SIGUSR1
  per epoch while the main thread performs integer, owned data, atomic
  counter, exact FP and ordinary self-syscall calculations. One hundred
  epochs, twenty per category, require actual delivery count/signum,
  recipient identity, phase progress, every checked computation result,
  zero incorrect chunks and normal worker termination. It does not depend
  on delivery at any specific machine instruction, read or alter saved
  signal context, or exercise protection mechanisms. The observed progress
  is evidence of an active calculation phase, not proof of interruption
  at every instruction or in an exact optimization tier.
- The aggregate now imports the three previously separate ordinary Linux
  display-name receipts and independently rechecks their raw native and
  actual records. A missing, changed or wrong raw receipt fails, without
  erasing other cases. The replaced-image identity and distinct
  executable-name items remain pending.

The actual comparison has new ordinary pipe and signal-number mutations
in existing category-specific negative controls. Synthetic quick checks
also prove a changed raw receipt is rejected while other values remain
available, and an absent shard cannot supply inferred evidence. All
values are conditional on hosted CI execution; no local builds or tests.

Standalone cache-maintenance isolation, concurrent executable-code
rewriting, and detailed localization of the previously reported
executable-rewrite hang are not claimed covered by these ordinary
functional fixtures. The existing pending entries remain pending; this
batch does not add executable mappings or targeted runtime-weakness
probes, investigate protected paths, or modify product sources. The next
section schedules the first and the last of these three.

## Code rewriting without mprotect

Applications with a just-in-time compiler (browser engines, Mono, LuaJIT)
rewrite code in their own memory and make it visible with `dc cvau`, `dsb`,
`ic ivau`, `dsb`, `isb`. A translator has to drop what it translated from the
old code at `ic ivau`. The earlier rewrite cases call `mprotect` before and
after the change, and the product already drops the whole page there: with an
`ic ivau` that does nothing they would still pass.

The eight cases in `smc_cases.h` (228 observations per mode) use one page that
is readable, writable and executable from the start. In hosted run
[52520811650](https://github.com/ModAVD/ModAVDDigitalis/actions/runs/52520811650)
all of them had the right value in all three modes. `smc-munmap-remap` was
changed after that run, see below. They are in the
`threads-process-memory-order` shard.

| Case | Records | What it measures |
|---|---|---|
| `smc-ic-ivau-only` | 10 | A hot function is replaced in place. The next call returns the new value, and so do 128 more. |
| `smc-ic-ivau-cross-line` | 17 | The function lies across two cache lines, with the line size read from `CTR_EL0`. Both lines change; then only the second; then only the first. Every changed line is maintained. |
| `smc-ic-ivau-one-immediate` | 10 | One immediate changes, the other instructions stay. |
| `smc-ic-ivau-hot-loop` | 15 | The changed instruction is in the body of a hot loop. The loop gets hot again and is changed once more. |
| `smc-ic-ivau-other-thread` | 107 | Thread A rewrites and publishes with store-release. Thread B, which has run the function hot, sees that with load-acquire, does its own `isb` and calls. 32 rounds. |
| `smc-worker-rewrite` | 20 | A worker from raw `clone` rewrites what the main thread has run hot. Every step has its own record. |
| `smc-worker-rewrite-clone3` | 20 | The same worker from raw `clone3`, with the thread ID flags of glibc's `pthread_create`. |
| `smc-munmap-remap` | 29 | Other code at an address that was unmapped in between: anonymous memory, then at another address two pages of an own memfd. |

**No system call hides the effect.** In the first five cases there is none
between a rewrite and the calls that follow it. In the worker cases the steps
are recorded with `write`, which changes no mapping; of all system
calls the product drops translations in `mmap`, `munmap`, `mprotect` and
`mremap` only. Entering the
kernel also synchronizes a real ARM CPU, so these two cases say nothing about
`isb`. In `smc-munmap-remap` the system calls are the subject. Its last two
rounds map file pages as read-only code and do no cache maintenance in the
probe, as with `dlclose` and `dlopen`: Linux does that for a new executable
file mapping, and in the product only `munmap`/`mmap` can drop the old
translation. These two rounds have an address of their own. In the first version
they shared the one of the first two rounds, and in lite mode the line of the map
taken as proof at the second gate belonged to the code of round 2, which was
already unmapped. `distinct_addresses` in `expectations.json` refuses that.

**The old code really was translated.** The probe stops before each rewrite
until the harness has found the mode's own tier in the runtime's map: an
installed `heavy` region over every named instruction for two-gear, a `lite`
region for lite-translate-or-interpret. At a second gate the map line has to be
newer than the first gate; for the loop that is the proof that it was
translated again. interpret-only keeps no translation of the code, so it
checks the values there but cannot notice an `ic ivau` that does nothing.

**An `ic ivau` that does nothing is red.** `required_smc_proofs` in
`expectations.json` gives, for each rewrite, the record that sees it and the
value from before it. A case whose expectation would accept that value is
refused when the file is loaded. `scripts/test_programs_smc.py` puts each old
value into an otherwise complete made-up receipt and requires exactly that
mismatch; the coverage job does the same with a copy of every real row. By hand,
on the results of a run:

```sh
python3 -I -B tests/programs/check.py compare tests/programs/expectations.json \
    programs-inventory.json reference/native actual --mode two-gear \
    --category threads-process-memory-order \
    --mutate-label smc-ic-ivau-only/mmap/520/t0/r0 --mutate-value=17
```

**A stopped worker is located.** `cache-rewrite` case 2 in `tests/insn` used to hit
its 120-second deadline in every mode, because `clone3` did not pass `child_tid`
for `CLONE_CHILD_CLEARTID` alone. The two worker cases have a deadline of 20
seconds (`timeout` in their case entry). If one stops, all records before that
are kept, and each missing one is reported as
`stalled:20s@<syscall number>.<case>.<thread>.<round>`, the last completed
record. This needs complete records that are an exact beginning of the scheduled
order and a process that was still alive; any other timeout stays an ordinary
failure. The text can be registered in `known-failures.txt` once measured, for
exactly that place; none is registered now. The wait for the worker's exit has
no timeout of its own, as in `pthread_join`, so that a lost wake-up shows.

Not measured:

- Running code while another thread changes it, without synchronization, is only
  defined for a few instructions (such as `b`, `bl`, `nop`). It has a case of its
  own, `last-patch-while-running` (`smc/concurrent-patch-execute`).
- Changing two cache lines and maintaining one: the architecture does not say
  which code runs then.
- A missing `isb` or `dsb`. Removing one would not have to change a value.
- `clone3` is split into named child forms. The ordinary thread-created/parent-TID
  subitem points at existing value receipts; the others have cases of their own.

## D13 application syscall inventory

Each scheduled ordinary case retains independent ARM-native and guest value
receipts; plans are not measurements. Output fields are poisoned before
kernel writes, and the negative copy includes the real D13 comparator;
an unsuccessful or incomplete receipt cannot establish coverage.

The aggregate reconciles three disjoint sets: measured (including exact
known-wrong observations), pending/failed, and explicitly excluded. Their
union must equal the supported syscall parents, declared subitems and
program features. `not-yet-tested.txt` lists pending entries, and
`pending-forms.tsv` states the exact forms behind the retained umbrella rows. `out-of-scope.tsv` documents inapplicable entries, not passes.
The ownership fixture starts at the invocation's effective group. With a
distinct supplementary group, the fd call changes the ordinary owned
file to that group and the pathname call restores the original group;
both read back the actual metadata against the host-selected IDs. If no
distinct supplementary group exists, the recorded oracle explicitly
reports a same-group return/readback check, not a measured group change.

The checker rejects overlapping or omitted inventory entries instead of
crediting a parent merely for its first child.

## S2: remaining ordinary forms

The cases are in `s2_cases.h`. They use the same native control as D13: the ARM
job runs each of them once more with a wrong input, and the normal comparison
has to refuse that receipt.

- `s2-openat2-flags`: `O_DIRECTORY` on a file, `O_NOFOLLOW` on a symbolic link,
  and a directory and a file below it that do open. These two flags have other
  values on AArch64 than on x86-64.
- `s2-prctl-null-filter`: `PR_SET_SECCOMP` with `SECCOMP_MODE_FILTER` and no
  filter is `EFAULT`. It installs nothing. The case has one record, so a process
  that dies in the call is registered by its exact exit.
- `s2-self-exe-open`, `s2-self-exe-stat`: `/proc/self/exe` and the same link
  under the own number, with and without following it. The opened file is
  recognized by the machine and the entry point in its ELF header, the other one
  by the inode and size that the host sees for the probe.
- `s2-self-maps-flags`: `/proc/self/maps` through an own link, and `O_NOFOLLOW`
  on that link and on the file itself.
- `s2-main-exits`: the main thread exits first. Another thread waits until proc
  shows it as a zombie, goes on, and ends the process with a status of its own.
  It also checks that the registered thread word was cleared and that the first
  stack of the process is still there.
- `s2-main-exits-last-thread`: the same, but the other thread only ends itself.
  On Linux 6 the status of the process is then the one of the last thread. The
  translator runs it without its own optimizer thread, which would otherwise be
  the last one whenever it had been started within the second before.
- `s2-worker-exit-group`: `exit_group` from a thread, once the main thread is
  asleep in a futex and a third one is running.
- `s2-thread-churn`: 2,000 threads, four at a time, with all counts and results.
- `s2-zero-filesz-elf`: a second small program, `s2_zero_filesz.c`, whose
  writable `PT_LOAD` has no bytes in the file. The build puts the unused file
  offset of that segment behind the end of the file, where `ld` had put it in the
  first run, so that the case does not depend on the version of `ld`.
- `s2-elf-file-map`, `s2-elf-container-map`: the file page at the end of a
  writable segment, in an ELF and in an ELF inside another file. Linux maps the
  page as it is in the file. The zeros behind the segment come from the loader.
- `s2-handler-jump-out`: one signal handler is left 3,000 times with a jump of
  the probe's own. The number of the round is in a file and in the log of the
  run. If the process stops or a signal ends it, each missing record is reported
  as `stalled:60s@` or `crashed:<signal>@` and the last completed record, which
  comes every 500 rounds. The stack limit is 16 MiB in every run.
- `s2-syscall-jump-out`: the same, but another thread sends the signal while the
  main thread waits in one of seven system calls: `rt_sigsuspend`, `ppoll`,
  `epoll_pwait`, `rt_sigtimedwait`, `nanosleep`, `futex` or `read`. Every eighth
  signal comes without a pause, so some arrive just before the thread waits. A
  lost one ends the case with `stalled:60s@`. The second half has `SA_RESTART`.
- `s2-fault-jump-out`: the same for the `SIGSEGV` of a jump to data and to an
  address where nothing is mapped.
- `s2-altered-signature`: a pointer is signed and authenticated, then one bit of
  the signature is changed. Physical ARM has to refuse that one, with `SIGILL`
  or with another pointer. The guest declares no pointer signatures, so its
  result is only written down: `pac/altered-signature-refused` is in
  `out-of-scope.tsv` and does not count as measured.

## The rest of the list

With this batch every entry of `not-yet-tested.txt` has a test, and the entries
that cannot have one are in `out-of-scope.tsv` with the reason.

### Candidates

`candidates.txt` names the pending entries that have a test which no run of the
full CI has measured yet. The summary recomputes them from the receipts of the
run at hand, like everything else, and lists what it measured under "Candidates
measured in this run". Only then take them out of `candidates.txt`,
`not-yet-tested.txt` and `pending-forms.tsv`, in one change. A candidate that was
measured and still waits is no error. A pending entry with a test that is not a
candidate is one, and so is a candidate without a test. A wrong value fails the
run in either case.

Run [52676873004](https://github.com/ModAVD/ModAVDDigitalis/actions/runs/52676873004)
measured 339 of the 346 candidates: 298 with the right value in every mode, 41 with
exact known errors, which are measured but no passes. They have left the lists. The
other seven stand on `d12:ndk:D12.*` cases that were registered in
`tests/android/checked.txt` from that same run, so run
[52688410941](https://github.com/ModAVD/ModAVDDigitalis/actions/runs/52688410941) was
the first that could list them.

Two entries came later, `syscall/rt_sigaction/SA_SIGINFO-SIG_IGN` and
`syscall/rt_sigaction/SIGABRT-ignored`. Run [52742310348](https://github.com/ModAVD/ModAVDDigitalis/actions/runs/52742310348)
measured them, the second one with a known error that is corrected since.
`SIGABRT-from-other-thread`, `SIGABRT-from-other-process` and `SIGABRT-blocked` came with the
correction, and `syscall/rt_sigsuspend/two-signals-together` with the one after it.

### Cases

The `last-*` cases are in the `last_*_cases.h` files. They follow S2: physical ARM
is the reference, and it runs each case once more with one wrong input, which the
comparison has to refuse (`d13_negative.py`). `last_fixture.py` prepares files, and
values that differ from machine to machine: whether the machine has a clock that
can wake it, what the file system says to an unaligned `O_DIRECT` request, limits,
swap and processors.

| File | Subject |
|---|---|
| `last_file_cases.h` | Paths, permissions, names, extended attributes, open flags, the names that the translator treats in a special way |
| `last_io_cases.h` | Positioned and vectored I/O, file ranges, pipes, epoll, readiness, inotify, descriptor limits, `fcntl` |
| `last_socket_cases.h` | UDP, TCP, datagram and stream pairs, all on this machine |
| `last_process_cases.h` | `clone` flags and errors, own children and their memory, descriptors, limits and registers, orphans, accounting |
| `last_query_cases.h` | Identity, limits, scheduling, clocks and timers, `seccomp` queries |
| `last_signal_cases.h` | Actions, restorers, the signal frame, queues, the alternate stack |
| `last_memory_cases.h` | `brk`, advice, locking, mapping forms and errors, the addresses that the translator keeps, executable pages, `/proc/self/maps`, code patched while it runs, `execve` with linker variables |

A bad pointer that ends the process has a case of its own with a single record, so
that the exact end can be registered. Nothing is judged by how long it took. Waits
end with an event and have a limit, and times are only compared with "not before".

- `kill(-1, 0)` asks for permission only. A real signal to every process of the
  user would end the CI runner, and a PID namespace needs privileges.
- `clock_gettime` with a descriptor as the clock is measured with a file that is no
  clock. A right answer needs a hardware clock in `/dev`, which apps cannot open.
- `getresuid` and `getresgid` are measured with one bad pointer of the three. Three
  different IDs need `CAP_SETUID`.
- `mlockall` is measured for one page mapped after the call, not for everything
  that is mapped already: that would be the whole translator.
- `last-patch-while-running` changes one instruction between `nop` and `b` while
  another thread runs it. Arm allows that for these two. Every call has to give the
  old or the new value, and after both threads have met only the new one.
- `last-siginfo-without-handler` sets `SIG_IGN` and `SIG_DFL` together with
  `SA_SIGINFO`. The process goes on after the ignored signal and reads the action and
  its flags back. The default action ends a child by that signal.
- `last-abort-ignored`: a child ignores `SIGABRT`, sends it to itself and has to go
  on. `last-abort-from-thread` and `last-abort-from-process`: the handler of
  `SIGABRT` runs in the thread that another thread or a child sends it to, and gets
  the right `si_code` and sender. `last-abort-blocked`: `SIGABRT` waits while the
  action changes. A new handler gets it, but ignoring the signal drops it.
- `last-two-signals`: two signals end the same `rt_sigsuspend`. Each record is the
  order of the handlers as decimal digits, or a result. The first handler returns,
  waits for the second signal as a garbage collector does, or leaves by a jump.

The other known errors of these cases are in `known-failures.txt` with the run that
measured them. They came from trial runs on a fork with the component of the base
commit, not from a full CI run, and were the same in every repeated run. `last-exec-environment` needs the test runner that is
built from `binfmt-runner-main.cc` of the same commit.

### Tests outside this suite

`elsewhere.tsv` names entries that another test establishes, with the assertion that
does it. `elsewhere.py` checks in every run that the assertion is still in that test,
for a GoogleTest case between its own braces.
For a unit test of the translator it reads the report of the component job of the
same run. For an Android item it wants the item in `tests/android/checked.txt`; the
Android summary measures each of those again in the same run, and `all-checks` needs
both. An entry that is a whole upstream file needs every test in it.

### Whole programs

`programs-whole-build` compiles static ARM64 programs with the NDK, and
`programs-whole` runs them on physical ARM and in the three modes. The summary judges
what they left behind (`upstream_programs.py`).

- Upstream's `ndk_program_tests_static` with the files that `Android.bp` names,
  plus `file_test.cc` and `futex_test.cc`, which it builds for 32-bit ARM only. Two
  functions of bionic that `futex_test.cc` calls exist on 32-bit ARM only;
  `upstream_support.cc` has them. Each test has a process of its own. Four files are
  measured on Android instead, see `elsewhere.tsv`. Left out are the tests of
  `tests/android/upstream/deferred.tsv` and `File.Getdents` and `File.FdPrintf`,
  which are about 32-bit system calls and symbols.
- Upstream's `inline_asm_tests`, 860 tests with their own expected values, and a few
  with parameters. Each of the two programs runs all its tests in one process, and
  only that run counts. A test that fails there is run once more in a process of its
  own. The message shows that result too, but it changes nothing. A program that
  crashes, runs out of time or exits with another status than its results call for is
  an error of its own, `inline_asm_tests.all`.
- CoreMark, unchanged, from https://github.com/eembc/coremark at the commit in
  `build-upstream.sh` (Apache-2.0, with its own terms for published scores). Its four
  documented checksums have to be right and the final one has to be the one of the ARM
  run. No score is read or published.
- `zlib_filter.c` with the NDK's zlib. Python's zlib reads what the guest compressed
  at three levels and writes what it decompresses, and compares both checksums.

Each kind has a control that has to be refused: a changed byte in a test, other seeds
for CoreMark, a changed byte in the compressed data. `upstream-known.tsv` holds exact
results: where a test expects something else than physical ARM does, and where the
translator differs from ARM.
