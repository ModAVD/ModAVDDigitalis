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
but unverified opcodes and PACGA not covered by this batch.
The remaining non-integer families need dedicated
bounded instruction/operand/control-flow templates in subsequent batches.

## Memory batches

`memory.py` selects individual corpus encodings, not only mnemonics. The
registry in `descriptors.py` owns the native, QEMU, and three-mode CI matrix.
The guarded data area straddles a 64 KiB boundary (also a boundary on 4 or 16 KiB Linux pages). Cases vary effective
offsets across byte, 16-byte and page boundaries, preserve base/SP and
writeback, and seed extended W/X indices (including conflicting high W/X halves).
Literal PCs and signed offsets remain unchanged in a padded ELF with address-specific data.
All data bytes, guard bytes, registers and flags are compared to an independent
execution; a memory access that did nothing is not by itself a success.
Explicit exclusive-store pairs compare matched, cleared, and different-page
reservations. Baseline LSE covers ADD/CLR/EOR/SET, signed/unsigned MIN/MAX, SWP and CAS for every width and acquire/release variant. Recent LSUI/LSE128 encodings run on the same owned user pages and on a pinned QEMU 11.1.4 Linux-user reference (the Debian amd64 package is checked by SHA-256; see `qemu-reference.sh`). Either native or QEMU must produce a value for a numerical pass. For a decoder-negative word, dual independent reference SIGILL plus exact terminal guest SIGILL for the tested word, PC and fault address in **all three** modes confirms lack of support (a separate count, not a value pass). A decoder-negative word with a valid independent architectural value can separately complete all three exact guest rejections as product-decoder unsupported; the original oracle value is retained and its digest recorded. An actual SIGILL for a decoder-positive word is a failure, even with perfectly matching terminal diagnostics. A decoder-positive word with two unsupported references remains an incomplete numerical test. A companion instruction causing SIGILL, host SIGKILL without the guest evidence, a timeout and a missing record never count. When the program runner logs a terminal guest SIGILL and fails to exit, the reader saves the raw guest diagnostic promptly and terminates only its own failed worker; the host exit status is recorded separately. Same-block consumers also use the loaded value, writeback base or result of an atomic operation.
For MOPS, each selected CPY/CPYF/SET word is measured at its exact PC inside
its architecturally required adjacent prologue/main/epilogue group. The
destination overlaps below the source to specify forward copying; a snapshot
of the original source bytes supplies a separate value check. For every input,
the harness checks all bytes, end pointers, zero remaining count, flags, and
guards. Only the implementation's valid algorithm selector (PSTATE.C) is
normalized for cross-CPU comparisons; its original A/B choice is recorded.
The two SETG corpus words stay pending until allocation tags are compared on
a tagged mapping, and the R31 copy is reported as an operand constraint.
Negative controls for ordinary transfers flip one memory byte, each guard and
the writeback base independently; SIMD structure loads additionally corrupt
the high lane. An expected failure must name the exact field and input.

Instructions whose register overlap makes writeback architecturally
CONSTRAINED UNPREDICTABLE stay listed at their exact encodings. Unscheduled
address forms likewise remain in the monotonic inventory, not counted as passes.
In particular, remaining LDTP operand-overlap encodings (ldtp, seven
encodings), stgp (five), and stxp (four) have duplicate destinations,
writeback/base overlap or store-status overlap. Other non-overlapping
encodings of these mnemonics are scheduled. Five additional SIMD LDTP/LDTNP
words have duplicate vector destinations, and RCW/THE and RCWS forms need
the architectural checked-memory-domain result (Arm DDI0487 C3.2.17);
neither ordinary CAS/SWP nor a guessed ordinary-memory check establishes
the required behavior. These exact words remain in the outstanding table.

The PR's `mem-pair`, `mem-lse`, and `mem-order` shards also run
`memory-aux.py` in separate Linux processes. Results are in
`memory-scenarios.tsv`: SIGSEGV signal/code/address at a private guard page,
a matched/cleared/different-address exclusive sequence, two four-thread LSE
histories (including every individual returned value), and tagged anonymous
memory with nonzero allocation tags and unchanged adjacent granules. Each
successful scenario is checked against deliberately corrupted measured data.
A missing MTE HWCAP is explicitly unavailable, **not** a successful tagged
memory run. The ordinary MTE instruction probes on a normal mapping cover a
different condition. The same static Linux executable is used everywhere.
These process-level scenarios do not assert which execution tier was installed;
per-word JIT installation evidence is captured by the instruction probes.

On Linux, use the reference and host-runner artifacts described above.
For example, from a native `mem-lse` artifact and its unpacked QEMU/host
receipts: `python3 -I -B tests/insn/memory-aux.py reference two-gear --root arm64-host-runner`.
To add an ISA case, add its encoding and operand role to `memory.py`,
delete only its matching backlog row and run the complete CI matrix.
To add a system scenario, declare the independent value predicate and negative
mutation in `memory-aux.py` alongside its fixture in `memory-system.c`.

