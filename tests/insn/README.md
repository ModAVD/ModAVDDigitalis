# ARM64 instruction comparisons (Apache-2.0)

The independent oracle is a real ubuntu-24.04-arm runner. The same static Linux
ELFs and the native records are kept in the insn-reference artifact. Each x86-64
job runs QEMU with its max CPU to cross-check the native answers, then executes
the ELF using the patched Digitalis runner and libraries from the component job.
No interpreter output from Digitalis is used as the expected answer.

## Batch one

The case family is ADD Wd,Wn,Wm / ADD Xd,Xn,Xm without a shift. Match the fixed
encoding fields, not just the objdump spelling. For each matching corpus word,
generate destination/source and source/source overlaps plus zero-register cases.
There are twelve edge-pattern rotations and one PR-seeded random input vector.
The deterministic integer corpus includes 0, all 1s, signed integer boundaries,
and bit patterns for ±0, ±infinity and signaling/quiet NaN. These are bit
patterns in integer operands here; **this batch does not test FP semantics**.

Each ELF writes 816 bytes per input: 31 × X, SP, NZCV, FPSR, 32 × 128-bit V and
32 guarded memory bytes. The fixed, aligned scratch frame in a non-PIE ET_EXEC
keeps SP comparable; host argv, environment and ASLR addresses never enter the
record. No untrusted addresses or computed control targets are executed. This
batch has no architecture-undefined masks, hardware exclusions or valid reason
to ignore a byte. A truncated record, timeout, or missing artifact is a failure.

In two-gear, the ELF first loops at the **same test site**. Before admitting the
fresh seed vectors, the host waits for a Digitalis perf map entry explicitly
marked heavy whose guest address range covers that site; absent evidence fails
the shard. The kernel perf_event API is not needed. The monitor records the
range alongside each comparison. Lite and interpreter do not pay for warmup.

The committed not-yet-tested.txt lists individual corpus words not scheduled by
this batch, conservatively including entries with unresolved support (the
upstream undefined baseline is per mnemonic, not per encoding). This backlog
is intentionally not reported as successfully tested or as known unsupported.
CI checks it against the **post-patch** corpus shipped with the runner. A word
absent from both the test and the list, a now-tested entry still listed, or
growth relative to the PR base fails CI. The coverage artifact includes the
per-word × mode record, outstanding list and heavy proof. The first batch is
not full ISA coverage.

## Running / adding cases

On AArch64 Linux with GNU as, ld, objdump and Python 3, unpack
arm64-host-runner.tar.gz from the same commit, then run:

    python3 -I -B tests/insn/oracle.py build --output reference --seed 54017 --corpus arm64-host-runner/inventory/arm64_decoder_encodings.txt
    python3 -I -B tests/insn/oracle.py reference --output reference

Add --only <hex8> to reconstruct a failing word. The seed and full input are in
the mismatch. The same generator supports --prefix aarch64-linux-gnu- for
cross-assembling; only the real AArch64 machine should record native answers.

On an isolated Ubuntu x86-64 environment, install qemu-user, copy the reference
directory unchanged, extract the runner artifact and verify its SHA256SUMS.
For two-gear create an empty /data/local/tmp writable by your unprivileged test
user (disposable runner only). Example for one mode:

    python3 -I -B tests/insn/check.py --reference reference --root arm64-host-runner --mode two-gear --results two-gear.json

run-guest.sh accepts MODE RUNNER_ROOT STATIC_ARM64_ELF [args...] for other
program tests. smoke.S is a tiny standalone sanity workload that emits the
little-endian integer 42. Add a new deterministic generator and an independent
expected result, narrow the outstanding list by the encodings you measure and
supply its negative control. The integer negative control first verifies an
unmodified word, then flips the expected X0 low bit and requires the ordinary
checker to reject it with a named mismatch. Weekly runs vary and log the seed.
