# ARM64 instruction comparisons (Apache-2.0)

CI builds the Linux program runner once with the official component. It also
copies exact decoder and two-tier code-generation receipts out of the existing
upstream test binary (test-only instrumentation); the published Android
component and its hashes must remain identical. Code generation is not execution
coverage. The native ARM job runs the same static ELFs that the QEMU job and
the Digitalis jobs consume. Native and QEMU compare bit-for-bit when both
succeed. A native SIGILL is eligible for QEMU fallback; other native failures
are not silently accepted.

## Integer batches

The first batch covered unshifted register ADD. The second introduces a
data-driven layout, persistent multi-entry ELFs and explicit operand families:
add/subtract, carry, logical, shifts, bitfield, extract, multiplication/division,
conditional select/compare, move/extend, CRC, reverse/count. See integer.py
for encoding masks, source operand roles, and generated field representatives.
Each actual source register receives edge values by a 13×13 prime-field
pairwise array, with independent random vectors too. Carry-only signed
overflow, register shift amounts including 32 on non-zero operands, every EXTR width/shift and
all 16 conditional-compare fallback NZCV values have explicit cases. A fixed per-input
record contains X0–X30, SP, NZCV, FPSR, FPCR, all 32 vector registers and a
guarded 256-byte data arena. The stack is independent of the capture frame.
A target may modify SP without breaking result capture. Every form also retains
a simple result-dependency chain. Separate explicit flag-producing forms
(ADDS/SUBS for immediate, shifted and extended, ADCS/SBCS, ANDS/BICS,
CCMP/CCMN) use both operand widths and place ADC, SBC, ADCS, SBCS, CSEL, CSINC or CCMP
immediately after the producer or after either a flag-neutral MOV or a
flag-writeback EOR. All 16 conditions appear. Result-dependent operations
follow the consumer, rather than forcing flag writeback before it. ADC and SBC
also run with NZCV overwritten afterwards: only then, or when the consumer sets
flags itself, does the lite translator use the host carry without storing it.

The independently generated expected bytes must agree with the actual bytes.
An interrupted test is recorded once; later encoding entries restart a
worker if necessary, never retrying the failed sample to make it pass.
Each ELF contains many target entry addresses and communicates input batches
over its stdin/stdout protocol. We use a per-word decoder and tier receipt
from existing host compiler tests; the corpus-level tier table is still
gated by the existing upstream suite. Runtime profiling checks the tested
region's exact guest starting address and ELF name. These runs set
BERBERIS_OPTIMIZER_THREAD=0, so a region is published before the warm batch that
triggered it returns; the background optimizer thread itself is not under test here.
Two-gear pauses before
formal measurement for installed heavy evidence and an extra warm iteration
batch, and validates the newest mapped tier. A heavy-only word (CLS is an
example) uses a state-neutral lite-capable predecessor and requires a heavy
region starting there and covering the actual tested instruction; it cannot
be claimed as heavy-covered on the basis of interpreter execution. Probe
entry follows the tested block, and jumps backward, to keep its own hot
region boundary. The known-value input fingerprint normalizes the relocated
harness stack address, not actual arithmetic operands.

## Run locally (on a suitable isolated Linux test machine) or reproduce a CI case

Install GNU binutils for AArch64, Python 3 and QEMU where appropriate. Fetch
the arm64-host-runner and native and answers artifacts from the same commit.

```sh
python3 -I -B tests/insn/oracle.py --category add-sub --output reference --seed 54017 \
  --base-list tests/insn/not-yet-tested.txt \
  --inventory arm64-host-runner/inventory \
  --corpus arm64-host-runner/inventory/arm64_decoder_encodings.txt
python3 -I -B tests/insn/check.py --reference reference \
  --inventory arm64-host-runner/inventory --mode native --results reference/native.json
python3 -I -B tests/insn/check.py --reference reference \
  --inventory arm64-host-runner/inventory --mode qemu --results reference/qemu.json
python3 -I -B tests/insn/check.py --reference reference --root arm64-host-runner \
  --inventory arm64-host-runner/inventory --mode two-gear --only 0b000000 --results repro.json
```

The first two commands run on an AArch64 machine; QEMU and Digitalis comparisons
run on x86-64. The runtime profiler needs a private writable /data/local/tmp on
that disposable Linux test environment. Never change a real device's directory
for this check. Manual dispatch accepts a numeric seed. Scheduled runs log a
fresh seed and use extra random inputs. Build/test failure, omitted encoding,
missing reference, timeout, absent required proof and unexpected pass of a
known error all fail the corresponding shard. Negative controls exercise actual
wrong values, missing heavy evidence and a missing backlog entry.

The coverage artifact includes a per-mode table, source, tier and timing
receipts and an exact pending.tsv. not-yet-tested.txt is a monotonically
shrinking inventory of corpus encodings left to measure. Decoder reports allow
separating supported-pending from decoder-undefined-but-not-execution-tested.
Only an observed undefined exception in every mode can count as a tested
unsupported encoding. An additional deferred-encodings.txt inventories scalar decoder-accepted
but unverified opcodes and PACGA/MTE operations not covered by this batch.
The remaining non-integer families need dedicated
bounded instruction/operand/control-flow templates in subsequent batches.

## Control flow: exact guest addresses

The branch shards execute the *original word*. Fixed-address static ELFs use
sparse, read/execute-only sections for branch sites and landing markers; the
signed displacement bits are never rewritten to a local label. A marker is
recorded in a nonarchitectural slot after preserving X0 and X30. For indirect
branches, two real destinations alternate. All actual registers, including the
link after BL or BLR X30, are retained in the comparison. A second check on
native and QEMU validates each landing, ADR/ADRP result and link against the
linked PC and also verifies the unchanged remainder of the record. The fast
protocol job intentionally corrupts a landing marker and requires rejection.

This draft covers nonzero immediate B/BL, B.cond/BC.cond, CBZ/CBNZ,
TBZ/TBNZ, register BR/BLR/RET, and ADR/ADRP. The CMPBR shards additionally compare signed/unsigned register, byte, halfword
and immediate operands. Conditional branches also consume adjacent flag producers
in both widths, with all sixteen condition fields. Authenticated branches and returns use genuine PACIA/PACIB on one of two
hard-coded local destinations; keys are never read. Any unchanged source is
checked bit-for-bit inside that worker before the input address is restored for
cross-process comparison. The numeric return link produced by BL/BLR is never masked. Zero-distance branches execute their raw instruction: a taken self-loop is
observed only when a POSIX timer interrupts that fixture at its measured PC.
The handler reads its own registers from the signal frame, never edits it,
and returns to its own checkpoint. Fall-through uses ordinary independent
assembly capture. BLR XZR is not redirected to a mapped test label: the same
signal fixture requires SEGV_MAPERR, si_addr=0, PC=0 and the unmasked PC+4
link from the actual instruction. For FEAT_PAuth_LR the test makes a normal direct call, signs its own return
address at function entry and returns to the caller with the unchanged raw
corpus instruction. Both key variants are included. Process-local signatures
are checked privately before the successful return record is normalized. Additional fixed-label
programs exercise loop promotion, an inner conditional, a second entry inside
the same guest block, multiple predecessors, a nine-way indirect branch
(the polymorphic call specialization stores two targets per site), a modified
but valid local return continuation, up to 255 nested calls, a 64 KiB page
crossing and two mutually branching blocks. All compare the full record;
the promotion case additionally compares the long call immediately after
the measured lite-to-heavy transition.
