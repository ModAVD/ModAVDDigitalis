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
Each actual source register receives edge values by a 13├ù13 prime-field
pairwise array, with independent random vectors too. Carry-only signed
overflow, register shift amounts including 32 on non-zero operands, every EXTR width/shift and
all 16 conditional-compare fallback NZCV values have explicit cases. A fixed per-input
record contains X0ÔÇôX30, SP, NZCV, FPSR, FPCR, all 32 vector registers and a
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
An encoding counts as tested when every mode either returned compared values or
raised a confirmed undefined exception; missing support is listed, never a pass. An additional deferred-encodings.txt inventories scalar decoder-accepted
but unverified opcodes and PACGA/MTE operations not covered by this batch.
The remaining non-integer families need dedicated
bounded instruction/operand/control-flow templates in subsequent batches.

### Scalar floating point / µáçÚçÅµÁ«þé╣

The scalar descriptors cover binary16/32/64 arithmetic, fused operations, conditional comparison/selection, FP/integer and fixed-point conversions, and the FP forms in the scalar AdvSIMD encodings. Sources are the actual register fields, including FMA's accumulator, the selected indexed lane, both lanes of pairwise reductions, FMOV's upper D lane and the old destination of indexed FMLA/FMLS. The native ARM64 and independent QEMU runs generate complete state snapshots. Random guest register contents and fixed guest canaries are synthetic; no game or third-party dump is used.

Each real source receives signed zeros, subnormals, minimum normals and maximum finite magnitudes, infinities and two payloads each of quiet and signaling NaNs. Pairwise input combinations are generated on distinct source lanes, with separate precision/rounding and integer-conversion boundaries. FPCR covers all combinations of RMode/FZ/DN/FZ16; the full FPSR includes QC, IDC and the five cumulative IEEE exceptions. Plain entries and adjacent dependent instructions are reported separately.

For FP descriptors only, the independently built **Linux test runner** records executed regions, not merely installed mappings. The native/Android product still compiles the original files: only the linux_glibc source selection uses the three observed copies. During an observed input, an executed lite/heavy entry makes two equal stores to its own host-side mailbox; no guest register, flags, stack slot, or guest address is used as a destination. The interpreter counts the actual target PC immediately before it is decoded, including the batch loop. Warm-up writes are erased before each formal input. Each position of `executed_paths` in the shard JSON corresponds to the same input/result position: **H/L** direct heavy/lite, **I** interpreted, **h/l** actual heavy/lite entry followed by an interpreter side exit at the tested instruction. Missing/ambiguous receipts fail. FMAX with ordinary inputs and distinct NaN payloads must show both paths and their values must match the independent oracle. These instrumented Linux measurements are for semantics, not performance or Android device acceptance.

µáçÚçÅµÁ«þé╣µîëÕ«×ÚÖàµôìõ¢£µò░ÕÆîµ»ÅþºìÞêìÕàÑÒÇüÕå▓ÚøÂÒÇüÚ╗ÿÞ«ñ NaN Úàìþ¢«µá©Õ»╣Õ«îµò┤þèÂµÇüÒÇéµ»Åõ©¬µ¡úÕ╝ÅÞ¥ôÕàÑµ£ëõ©ÇµØíÕ«×ÚÖàµëºÞíîÞÀ»Õ¥äµöÂµì«´╝øþöƒµêÉõ║åµ£║ÕÖ¿þáüÒÇüÞÁ░Þ┐çÚóäþâ¡µêûÕÅ¬þ£ïÕê░ perf µÿáÕ░ä´╝îÚâ¢õ©ìþ«ùÞ»ÑÞ¥ôÕàÑÕÀ▓Õ£¿ heavy µëºÞíîÒÇéþ╗ôµ×£õ©ìþ¼ªÕìòÕêù´╝îÞºúÚçèÕø×ÚÇÇõ©ìÕåÆÕààõ╝ÿÕîûÕ▒éþø┤µÄÑµëºÞíîÒÇéµëÇµ£ëÞ┐ÉÞíîÕ£¿ GitHub CIÒÇé


### Reviewed numerical discrepancies / ÕÀ▓þƒÑµò░ÕÇ╝ÚöÖÞ»»

FP comparisons use the same SHA-pinned QEMU 11.1.4 binary as the vector jobs. Both independent references must agree before a value can be attributed to Digitalis. A reference disagreement or an absent execution witness is never a known value error. When both reference CPUs signal SIGILL, the runner records that separate outcome instead of inventing register values. A guest SIGILL on an encoding that a reference executes is missing support: it fails unless `tests/insn/known-sigill.txt` lists that exact test, mode and reference, and a listed one that stops failing is red too.

A failing remote shard emits a **candidate** `<category>--<mode>.json` next to its result. Only a reviewed file committed under `tests/insn/known-fp/` can register a known result. Its row names the exact instruction/chain, a SHA-256 over ordered (little-endian case number, SHA-256 of normalized input bytes) pairs, and a pattern. Patterns join actual tier (H/L/I/h/l), full observed register differences (field, expected little-endian bytes, actual bytes), and exact inclusive case-number ranges. Dictionary entries are shared for size, not generalized across instructions. The fixed seed and input generator reproduce each full input. Changed input, new/different wrong bytes or tier, a missing probe, or an unexpected pass turn the job red. Weekly and replay runs append inputs from their own seed: those are reported apart, and are red when a test gets registers wrong that its reviewed row never shows, or has a default-FPCR numerical difference unlike those of its fixed inputs (other registers, a wrong byte outside those known to go wrong, or a different exchange of NaN and number); known wrong inputs and ordinary passes are counted separately.

ÕÄƒþöƒÕÆî QEMU þÜäþ╗ôÞ«║õ©ìõ©ÇÞç┤õ©ìÞâ¢þ«ùõ¢£ Digitalis Õç║ÚöÖÒÇéÕÇÖÚÇëÞí¿ÕÅ¬µÿ»Õ¢ôµ¼íÞ«░Õ¢ò´╝îõ©ìõ╝ÜÞç¬Õè¿ÕÅÿµêÉÕƒ║Õçå´╝øÕ┐àÚí╗µá©Õ»╣ÕÉÄµÅÉõ║ñÕ«íµá©ÒÇéÞí¿õ©¡ÚÇÉµØíÕêùÕç║þ«ùÚöÖþÜäÞ¥ôÕàÑþ╝ûÕÅÀÒÇüµëºÞíîµíúõ¢ìÕÆîÕ»äÕ¡ÿÕÖ¿µ£ƒµ£ø/Õ«×ÚÖàÕÇ╝´╝îÕ╣Âþ╗æÕ«ÜÞ¥ôÕàÑµîçþ║╣ÒÇéµ╝ÅµÁïÒÇüµäÅÕñûõ┐«ÕñìÒÇüÕç║þÄ░µû░µêûõ©ìÕÉîþÜäÕüÅÕÀ«Úâ¢õ╝ÜµèÑþ║óÒÇé


### 浮点错值、随机输入与 SIGILL

报告首表按请求档位、实际执行层和 FPCR 区别数值不同、仅 NaN 表示不同、NaN 表示和状态位都不同、仅状态位不同。默认 FPCR 和仅开 FZ 的数值差逐例列出；完整输入、期望/实际寄存器及执行层保存在 severity-default-fz.jsonl。上述分类只为阅读，不放宽固定用例的逐字节登记。随机尾部不进固定名单；错误保留用例号、完整输入、执行层和寄存器差。默认 FPCR 下随机输入算错数值时，和这条测试固定输入上已登记的错误特征相同才不报错：错的寄存器相同，错的字节没有超出已登记的位置，「该是 NaN 却得数」之类的性质也相同；有一条不同就报错。其他随机差出现未登记的寄存器组合也报错。特征相同但数值不同的，只记录、不判红；固定输入仍逐字节核对。已有错误消失时列出消失的用例号。

程序自身收到 SIGILL 时须核客体故障地址，不能把主机超时当作指令未定义。参考能执行而 Digitalis 发出 SIGILL 的，只能按 known-sigill.txt 登记的指令、档位和参考来源单列：新增或消失都报错，不算数值通过。客体自己的 HWCAP 和 /proc/cpuinfo 声明另列，不能拿原生 ARM 运行器的能力声明代替。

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
reservations. Baseline LSE covers ADD/CLR/EOR/SET, signed/unsigned MIN/MAX, SWP and CAS for every width and acquire/release variant. Recent LSUI/LSE128 encodings run on the same owned user pages and on a pinned QEMU 11.1.4 Linux-user reference (the Debian amd64 package is checked by SHA-256; see `qemu-reference.sh`). The active memory comparisons require both native and QEMU to independently return the same complete value. A single-reference result is retained in the outstanding inventory, not counted as coverage. The memory
fixtures use the same actual guest SIGILL wire and exact reference/known-SIGILL
gate as the reviewed FP batch, with a private signal stack separate from the
measured SP. Both independent references must really signal at the target, and
all three guest modes must independently prove matching SIGILL, before the
dual-reference rejection table can count that word (never a value pass). A
decoder-positive rejection is separately reported as a decoder/runtime
discrepancy. If a valid independent oracle value exists, a guest SIGILL is a
real product difference and must match its exact reviewed known-sigill entry;
the original reference value digest is retained. A different fault PC, later
input fault after earlier values, a companion fault, host exit code alone,
terminal no-handler text, a timeout and missing receipts remain failures.
Same-block consumers also use the loaded value, writeback base or result of an atomic operation.
For MOPS, each selected CPY/CPYF/SET word is measured at its exact PC inside
its architecturally required adjacent prologue/main/epilogue group. The
destination overlaps below the source to specify forward copying; a snapshot
of the original source bytes supplies a separate value check. For every input,
the harness checks all bytes, end pointers, zero remaining count, flags, and
guards. On a native CPU lacking Linux HWCAP2_MOPS, an actual SIGILL at the
first verified prerequisite P in a main/epilogue fixture proves only that the
native reference cannot execute the group. The ELF raw prerequisite word, PC,
guest fault and real HWCAP2 are recorded. QEMU must independently return the
complete group values and satisfy all state checks to establish a diagnostic
single reference; this is never a target SIGILL or a dual-reference comparison.
These single-reference words are deferred from this batch. Only the implementation's valid algorithm selector (PSTATE.C) is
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

The `mem-pair`, `mem-lse`, and `mem-order` shards also run
`memory-aux.py` in separate Linux processes. Active complete results are in
`memory-scenarios.tsv`: SIGSEGV signal/code/address at a private guard page
and the supplementary value histories described below. Each successful
scenario is checked against deliberately corrupted measured data.
The full matched/cleared/different-address exclusive sequence, the original
two four-thread LSE histories requiring pthread joins, the full ordering/join
case and tagged anonymous memory are explicitly pending from this batch
(`memory-scenarios-pending.tsv`), with the original fixture and predicates intact.
A missing MTE HWCAP is explicitly unavailable, **not** a successful tagged
memory run. The ordinary MTE instruction probes on a normal mapping cover a
different condition. The same static Linux executable is used everywhere.
`threads-add-values`, `threads-swap-values` and `ordering-values` independently
capture the same 16,384 operations or 4,096 handoffs after observing each
worker's release/acquire completion flag. They check the complete histories
or error count and the same negative controls. These are supplementary
value-only observations in `memory-supplementary-values.tsv`, **not** pthread
lifecycle success. The original pending cases still require successful joins,
full values and negative controls in a future run; their real timeouts in
run 52261336787 were not accepted as passes.
These process-level scenarios do not assert which execution tier was installed;
per-word JIT installation evidence is captured by the instruction probes.
If a memory instruction returns bytes but the newest mapped range is the wrong
tier, both gates are recorded separately and the row still fails; the bytes
are compared rather than discarded. Each single-target mem-index input also
uses the existing CI-only mailbox to witness actual heavy/lite region entry
and exact-PC interpretation. Missing, ambiguous or wrong executed paths stay
red and appear with the independent numerical status in memory-index-tiers.tsv.

### Memory weekly tail / 访存每周随机输入

The six fixed inputs remain exactly reviewed per variant and mode: input
digest, case number, every expected/actual field byte, and the complete
set of reviewed wrong cases must match. A new, changed or unexpectedly
correct fixed input fails. The weekly tail adds eight separately recorded
random inputs. If the same variant and mode have no reviewed wrong fields,
any random mismatch fails. Otherwise only a random mismatch outside the
union of its reviewed field classes fails. Memory, pre_guard and post_guard
share a class; every register, SP, flag field and vector register retains
its own name. Different concrete values or combinations **within** the
reviewed field classes are not a new random failure. This does not turn a
wrong result into a value pass or relax the required execution-tier gate.
Each random difference is written to random_mismatches in the shard JSON
with case, input hash, full input/expected/actual bytes, field differences,
tier and its evidence basis; unreviewed fields are reported explicitly.

固定六个输入仍按同一用例及执行档逐个精确核对输入摘要、用例号、字段期望/实际字节、错值名单；
多、少、变都判红。每周末尾八个随机输入单列：无已知错误的用例一错即红；有已知错误的，
若同一用例、同一档新错只在已登记字段类的并集内（内存及前后哨兵合为一类，各寄存器、
SP、状态字段和 V 寄存器分别按名字），只记录不同具体数值、不单独判红。新字段仍报红，
已有随机错并不算数值通过，也不放宽真实执行档的判据。JSON 保存完整输入、期望、实际和档位证据。

### A3 closeout and exact unfinished inventory

The completed run 52261336787 measured 26,901 variant/mode observations.
The exact outstanding raw words after this run are in memory-pending.tsv:
785 words (741 corpus, 44 synthetic, 893 original variants per mode).
Reasons distinguish 399 dual-reference SIGILL words (371 guest returns a
value, 28 guest terminal SIGSEGV); 149 single-value-reference words (124
match the native-only value, 25 differ from the QEMU-only value and are
suspected errors); nine MOPS words with a QEMU value but guest SIGSEGV
(suspected errors), and 228 with insufficient execution-tier evidence.
These are **not** known-value passes. The corpus words return to
not-yet-tested.txt and synthetic words to deferred-encodings.txt. Once
memory-pending.tsv and memory-aux-pending.tsv exist in the actual Git
baseline, the synthetic raw-word identifiers and auxiliary category/case
identifiers may only shrink; changing a recorded reason is allowed, adding
a pending identifier is not.
The original ELF layout slots remain byte-for-byte planned, including their
tier metadata, to avoid changing other probes' addresses and input digests;
the manifest lists them separately as pending_layout_slots, not executable
test entries. The summary checks active and pending layout sets against the
independent descriptor and rejects any missing or extra active results.
Only active values, independently matching native and QEMU, can be compared;
a new missing reference or wrong execution tier remains red.

The whole prior run and comparison artifacts are the original evidence:
https://github.com/ModAVD/ModAVDDigitalis/actions/runs/52261336787 .
The 306 earlier A3-only single-reference known entries are removed from the
active registry; their literal inputs and outputs remain in the previous
commit 25b922ba0d27b501e5cf9fb6c5dcc266e38c49e3 and the run receipts.
The remaining 12,042 exact known numerical observations had both native and
QEMU agreeing; they are not passing numerical results.

On Linux, use the reference and host-runner artifacts described above.
For example, from a native `mem-lse` artifact and its unpacked QEMU/host
receipts: `python3 -I -B tests/insn/memory-aux.py reference two-gear --root arm64-host-runner`.
To add an ISA case, add its encoding and operand role to `memory.py`,
delete only its matching backlog row and run the complete CI matrix.
To add a system scenario, declare the independent value predicate and negative
mutation in `memory-aux.py` alongside its fixture in `memory-system.c`.
