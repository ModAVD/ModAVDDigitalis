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

## Crypto and EL0 state

`system.py` registers three category shards. AES/PMULL and SHA/SM compare full
registers and memory against native ARM and QEMU using pairwise fixed-edge
and seeded random SIMD values. AES-128 and AES-256 additionally run a whole
block and compare V0 to the published [FIPS 197 examples](https://csrc.nist.gov/pubs/fips/197/final).
The EL0 NZCV/FPCR/FPSR/TPIDR_EL0 probes compare exact register values;
an FPCR write is followed immediately by FRINTI on a signed halfway operand.
Use the same reference/check commands above, replacing the category with
`crypto-aes-poly`, `crypto-sha-sm` or `sys-state-hints`. A probe being listed
is not evidence that it passed; read its per-mode result and tier receipt.

`sys-traps` runs each fixed UDF, BRK and ordinary HLT word in its own process.
The signal frame must contain the instruction PC, appropriate si_addr/code,
fixed X0–X30/SP/NZCV and all 32 vector registers plus FPSR/FPCR. The
pinned receipts decide where translated-tier installation needs proving.
The negative control corrupts the expected faulting PC. Application-level
KATs use the same static OpenSSL executable on all five targets; those KATs
do not by themselves prove which CPU backend OpenSSL selected. Individual SIMD
tests independently check exact instruction encodings. EL0 feature probes
compare each process's own advertised AES/PMULL/SHA/SM capability with a real
instruction, check virtual-clock progress/frequency, and verify DC ZVA's
advertised block including both canaries; machine-specific raw values are not
compared across hosts. Reports are named native-, qemu-, or MODE-supplement.json.

The coverage artifact includes `system-registers.tsv`, a row per original
MRS/MSR/SYS operand (including unmeasured, immediate and double-register
forms), with the per-word decoder/lite/heavy classification separated from
all three actual result statuses. The table itself does not execute registers.
Raw random bits, private authentication keys and host addresses are not
included in that inventory. Optional matrices report bad signal metadata
separately instead of hiding a feature-advertisement mismatch.

The cache fixture rewrites one constant-return leaf on one page, across two
pages, and from a second thread. Each mapping follows write then execute;
no mapping is writable and executable at once. The two-gear run must show
a covering installed heavy region before it changes the code. Since mprotect
also participates, a pass demonstrates the complete publication sequence, not
that an individual cache instruction alone invalidates a translation. PAC
HINTs operate only on valid test pointers: sign/authenticate in one process,
compare the recovered value and preserved registers. They never compare raw
signature bits from different keys. WFE consumes a pre-set local event.

The reserved DP1 samples are an explicit finite family (opcodes 9–63, W and
X, Rd=0, Rn=1), not arbitrary instruction streams. They require a signal
frame with exact PC and unchanged state just like the architected UDF cases.
The six CSSC CTZ/CNT/ABS forms are allocated, not reserved. For nine inputs
per W/X form, either a BRK following the successful instruction preserves the
exact computed outcome, or SIGILL is at the original PC with the operand and
other state intact. The max-QEMU reference must execute the word. In a guest,
an advertised CSSC ISA feature that faults fails even if the decoder disagrees;
when the ARM kernel does not expose a Features line, record that as unknown.
System reference jobs use the pinned QEMU 11.1.4 reference, whose A64 decode
table distinguishes those allocated forms.

For register-only SME outer-product encodings that the accepted inventory
marks undefined, the max-QEMU reference must actually execute each word in
streaming mode with ZA enabled. A following deliberate BRK proves retirement;
it is not a numerical ZA result. An unsupported Digitalis word must give
SIGILL at the word with precise address, flags and register frame and must not
be advertised by either HWCAP2 or the guest's ARM Features list. A newly
executing word is red until it has a numerical descriptor. Independent ID
register, cache and clock checks use each target's own reported capabilities.

The additional fixed SME register words are classified by their individual
SME/SME2/FP8/SMOP4 or combined ISA promises, not merely by the broad SME bit.
Only pre-reviewed forms are emitted. For the memory forms each base register
is set to a private 64-KiB arena centre; its scalar index is zero or an
instruction-defined, bounded immediate. SP bases use a separate signal stack;
base/index aliases solve the documented scale expression for an aligned address
strictly within the same private arena. A trap must leave the entire arena unchanged; a reference operation
must preserve both outer guards. These coverage entries are absence/evidence
checks, not a numerical pass for vector data on an executing guest.

For final cross-batch reconciliation, run the summary with --require-closed
on CI only, after both final PRs are integrated. It rejects remaining original
words, deferred words without complete runtime receipts, or partial three-mode
undefined receipts. A decoder report is never a substitute for a guest frame.

Deferred MTE SUBP, SUBPS, GMI and IRG are register-only tests, including
an all-tags-excluded deterministic IRG input. They do not dereference a tagged
pointer or change any tag protection. PACGA checks the architecturally zero
lower half and deterministic output within one process without exporting its
code or key. This is explicitly property-only; a full independent numerical
PACGA expected value remains an open item rather than a false value pass.

Eight register-only FEAT_SME_TMOP cases use the separate SME_STMOP
advertisement and their encoded arithmetic type. Pinned QEMU 11.1.4
does not implement that optional family; two independent precise
unadvertised SIGILLs are labelled reference-unsupported, never as native
support or a value pass. The coverage table names each reference source
and the actual guest HWCAP and ARM cpuinfo claims where observed.

The scalar FEAT_LSFE rows use only an aligned scalar in a private arena.
Both operand orders must return the old scalar bits and leave the exact
new add/min/max value in memory; both outer guards and the rest of the
signal frame are checked. Finite, exactly representable inputs distinguish
the operation families without assuming unimplemented NaN payload rules.
