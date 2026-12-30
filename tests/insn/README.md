# ARM64 instruction comparisons (Apache-2.0)

CI builds the Linux program runner once with the official component. It also
copies exact decoder and two-tier code-generation receipts out of the existing
upstream test binary (test-only instrumentation); the published Android
component and its hashes must remain identical. Code generation is not execution
coverage. The native ARM job runs the same static ELFs that the QEMU job and
the Digitalis jobs consume. Native and QEMU compare bit-for-bit when both
succeed. A native SIGILL is eligible for QEMU fallback; other native failures
are not silently accepted.

## How CI runs the categories

`shard.py` divides the categories of `descriptors.py` among 4 ARM jobs (native records) and 8 x86-64 jobs (QEMU, then
all three modes) and runs those of one job one after another, each in a new directory. A failed category does not stop
the others; the table in the job summary shows which category and stage failed, and the log has a group for every
command. A new category is included without a CI edit. The artifact `insn-answers-<job>` contains
`insn-answers-<category>/answers.tar.gz` for every category of that job, `insn-results-<job>` the results by category
and mode.

## The Arm machines

GitHub gives every `ubuntu-24.04-arm` job one of several machines, so the shards of one
run have different ones. Two kinds were seen in 957 jobs of 79 runs from 27 to 29 December 2026:

| CPU part | Core | HWCAP | HWCAP2 | Share of the jobs |
|---|---|---|---|---:|
| 0xd49 | Neoverse N2 | 0xeeffffff | 0x73f7 | about 3 in 4 |
| 0xd84 | Neoverse V3 | 0xeeffffff | 0x1973f7: also RNG, ECV and AFP | about 1 in 4 |

The native answers of both were compared for every scheduled test. They differ in two places:

- 45 ADDG and SUBG words with bits [15:14] not zero. 0xd49 raises SIGILL, 0xd84 ignores
  the bits. The architecture allows both, so the words are in `not-tested.tsv`.
- The five RNDR and RNDRRS words. Only 0xd84 has them. There Arm and QEMU are both
  references, on 0xd49 only QEMU is. The guest has to pass the same status check either way.

Everything else has the same values, or SIGILL on both. CHKFEAT, PACM, WFI and the read of
CNTPCT_EL0 have no 0xd84 run yet, and the read of TPIDRRO_EL0 has no run at all. The
older reports of `sys-traps` and `sys-isolated` do not name their machine, but all 73 and
53 of them agree. The program references do not name it either: 114 of 115 passed every check, and
one lost a race between two threads in a futex test that has been corrected since.

A test must not depend on the machine that a run happens to get:

- Every native report has the CPU part and the HWCAP words of its machine. The summary
  starts with the machine of each category. The program tests keep theirs in
  `machine.json` of the `programs-reference` artifact and in the step summary.
- `native-sigill.tsv` lists the tests where Arm raises SIGILL: always, or only on a
  machine that does not declare a named feature. The summary compares it with the native
  reports. A machine that disagrees fails the summary, which names the test, the CPU part
  and both results. A new test that Arm refuses needs a row there.
- A word belongs in `not-tested.tsv` if the architecture leaves its result open. If it
  depends on a feature, its row names the feature. Running the job again until it gets the
  other machine is not a fix.

143 LDXR, LDXP and STXR words have a field that should be one and is not. The architecture
leaves these open too, but both machines and QEMU give the same values, so they stay tested.
Should another machine disagree, they belong in `not-tested.tsv`.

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
for this check. Pull requests, the merge queue, main and the scheduled weekly
run all use seed 54017 and the same fixed inputs, so a run turns red only when
something changed. Random exploration is manual: a dispatched run with another
`insn_seed` passes `--weekly`, which appends the random inputs described below.
Its new wrong values are real errors to list or fix, not instability. The
scheduled run used to do this with a new seed every week; it no longer finds
errors on inputs outside the fixed set. Its last such run, 52512796809, found
wrong vector values that are not listed yet (ModAVD/ModAVD#1018). Each shard
prints its own seed, 1798546733 in vector-02 for example; a manual run with it
repeats that shard's inputs. Build/test failure, omitted encoding,
missing reference, timeout, absent required proof and unexpected pass of a
known error all fail the corresponding shard. Negative controls exercise actual
wrong values, missing heavy evidence and a missing backlog entry.

The coverage artifact includes a per-mode table, source, tier and timing
receipts and an exact pending.tsv. Every corpus encoding is in exactly one place:
the comparison plan, `not-yet-tested.txt`, `not-tested.tsv` or
`covered-elsewhere.tsv`. `word_lists.py` holds the rules, the reference jobs and the
summary apply them, and `negative-inventory.py` shows that a dropped or doubled
word is refused.

- `not-yet-tested.txt` is a monotonically shrinking inventory of corpus encodings
  left to measure. It is empty now: every corpus word is in one of the other places.
- `not-tested.tsv` has the encodings this suite will not test, each with its reason:
  a field that should be one or zero is not, or registers overlap, so the architecture
  leaves the result open; the extension is not declared to the guest; EL0 may not use the
  encoding. A word that was tested before cannot move there. These words are not passes.
- `covered-elsewhere.tsv` has the words that another suite of the same run executes,
  with the item that covers them. It holds `SVC #0`, which every program test uses.

An encoding counts as tested when every mode either returned compared values or
raised a confirmed undefined exception; missing support is listed, never a pass. deferred-encodings.txt
lists the generated words outside the corpus that still lack a complete result, with the
reason for each. It is empty now as well.

## Crypto and EL0 state

`system.py` registers three category shards. AES/PMULL and SHA/SM compare full
registers and memory against native ARM and QEMU using pairwise fixed-edge
and seeded random SIMD values. AES-128 and AES-256 additionally run a whole
block and compare V0 to the published [FIPS 197 examples](https://csrc.nist.gov/pubs/fips/197/final).
The EL0 NZCV/FPCR/FPSR/TPIDR_EL0/TPIDRRO_EL0 probes compare exact register values;
an FPCR write is followed immediately by FRINTI on a signed halfway operand.
Use the same reference/check commands above, replacing the category with
`crypto-aes-poly`, `crypto-sha-sm` or `sys-state-hints`. A probe being listed
is not evidence that it passed; read its per-mode result and tier receipt.

**Known translation errors (not passes).** None is listed for these probes at
the moment. One belongs in `tests/known-failures.txt` when physical Arm and QEMU
agree and the three guest modes (`interpret-only`,
`lite-translate-or-interpret`, `two-gear`) give another result. It is then run
every time and compared exactly.

SHA512H, SHA512H2, SM3PARTW2, SM3TT1A and SM3TT1B (66 encodings) had 2,980
wrong fixed inputs per mode. The interpreter now follows the Arm pseudocode.
The records in `a7-known-values.tsv` and the line enabling them were removed
after an independent model reproduced every recorded wrong value with the old
formulas and every expected value with the new ones.

RMIF (`ba058749`) and the UMAX/UMIN immediate forms (`11c49525`, `11ce0923`)
now match all 18 fixed inputs in each mode. The 54 records in
`known-state-values.tsv` and the line enabling them in
`tests/known-failures.txt` were removed after replaying the references
from [run 52488335078](https://github.com/ModAVD/ModAVDDigitalis/actions/runs/52488335078).
RMIF has both native Arm and QEMU answers. The hosted Arm lacks these
UMAX/UMIN forms. QEMU 11.1.4 supplies their answers, also checked against
the architectural result in `system.py`.

A new, changed or vanished error turns the job red. The whole-block AES
examples pass; SHA and SM3 are compared per instruction here, which says
nothing about how any application is affected.

**Random inputs of these value probes.** `--weekly` appends 16 inputs, another
seed alone 2, after the fixed ones, which stay exact. A wrong random input
fails when that test has no listed error in that mode, or when it gets a
register wrong that the listed records never show. Other wrong bytes in a
listed register are recorded only: `random_mismatches` in the shard JSON
(case, full input, expected and actual bytes, tier) and a count of their own
in the summary.

`sys-traps` runs each fixed UDF, BRK and ordinary HLT word in its own process.
The signal frame must contain the instruction PC, appropriate si_addr/code,
fixed X0–X30/SP/NZCV and all 32 vector registers plus FPSR/FPCR. The
pinned receipts decide where translated-tier installation needs proving.
All 371 fixed trap cases now require the architectural signal and code.
BRK must deliver SIGTRAP with TRAP_BRKPT. UDF, ordinary HLT and the reserved
DP1 samples must deliver SIGILL with ILL_ILLOPC. The negative control
corrupts the expected faulting PC. Application-level
KATs use the same static OpenSSL executable on all five targets; those KATs
do not by themselves prove which CPU backend OpenSSL selected. Individual SIMD
tests independently check exact instruction encodings. EL0 feature probes
compare each process's own advertised AES/PMULL/SHA/SM capability with a real
instruction, check virtual-clock progress/frequency, and verify DC ZVA's
advertised block including both canaries; machine-specific raw values are not
compared across hosts. The guest modes that completed report DCZID_EL0 as
prohibiting DC ZVA, so that probe skips it there. The word itself is measured in
the `sys-isolated` category below. Reports are named native-, qemu-, or
MODE-supplement.json.

The coverage artifact includes `system-registers.tsv`, a row per original
MRS/MSR/SYS operand (including unmeasured, immediate and double-register
forms), with the per-word decoder/lite/heavy classification separated from
all three actual result statuses. The table itself does not execute registers.
Raw random bits, private authentication keys and host addresses are not
included in that inventory. Optional matrices report bad signal metadata
separately instead of hiding a feature-advertisement mismatch.

The scheduled cache cases rewrite one constant-return leaf on one page and across two
pages. In the third case a worker thread does the rewrite. All three guest modes
used to hit its 120 s deadline (runs 52250665066 and 52259342933): the rewrite was
fine, but `clone3` lost `child_tid`, so the join never returned. It is required
since that is fixed. Each mapping follows write then execute;
no mapping is writable and executable at once. The two-gear run must show
a covering installed heavy region before it changes the code. Since mprotect
also participates, a pass demonstrates the complete publication sequence, not
that an individual cache instruction alone invalidates a translation. PAC
HINTs operate only on valid test pointers: sign/authenticate in one process,
compare the recovered value and preserved registers. They never compare raw
signature bits from different keys. WFE consumes a pre-set local event. WFI, CHKFEAT
and PACM must leave the whole state unchanged: Linux lets EL0 run WFI and skips it, and
the other two do nothing without their extension.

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

The 1,164 QEMU-only SME cases still require the complete guest SIGILL
frame, the exact faulting PC and a positive QEMU result. The six CSSC
cases and these SME cases remain in `known-sigill.txt` as missing support.
For CSSC, LSFE and TMOP, `a7-optional-frames.tsv` pins both reference
frames. The guest must match the native fault frame with its own cpuinfo
observation. The 23 LSFE and eight TMOP cases that faulted on both
references are counted as confirmed exceptions.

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

The MTE probes are register-only; they do not dereference a tagged pointer or
change any tag protection. Only IRG (with all tags excluded, a deterministic
input) has a signal frame. SUBP, SUBPS and GMI run in `mem-order`, which compares
all registers, SP, the flags, FPSR and FPCR with Arm and QEMU and requires the
optimized code of SUBP and SUBPS in two-gear mode. Their inputs give a negative, a zero
and a positive difference, different tags, and an address with bit 55 set. In the combined inventory IRG retains the ordinary "9ac21020" key and the existing, separately measured frame uses "9ac21020-mte-frame" (same raw word). The frame ends at the following BRK, at PC + 4 with code 1. The word contributes to decoder/corpus coverage only once. PACGA checks the architecturally zero
lower half and deterministic output within one process without exporting its
code or key. No other value can be checked: the result depends on a key that Linux
draws for each process and EL0 cannot read, and the architecture leaves the
algorithm to the implementation.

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

### Scalar floating point / 标量浮点

The scalar descriptors cover binary16/32/64 arithmetic, fused operations, conditional comparison/selection, FP/integer and fixed-point conversions, and the FP forms in the scalar AdvSIMD encodings. Sources are the actual register fields, including FMA's accumulator, the selected indexed lane, both lanes of pairwise reductions, FMOV's upper D lane and the old destination of indexed FMLA/FMLS. The native ARM64 and independent QEMU runs generate complete state snapshots. Random guest register contents and fixed guest canaries are synthetic; no game or third-party dump is used.

Each real source receives signed zeros, subnormals, minimum normals and maximum finite magnitudes, infinities and two payloads each of quiet and signaling NaNs. Pairwise input combinations are generated on distinct source lanes, with separate precision/rounding and integer-conversion boundaries. FPCR covers all combinations of RMode/FZ/DN/FZ16; the full FPSR includes QC, IDC and the five cumulative IEEE exceptions. Plain entries and adjacent dependent instructions are reported separately.

For FP descriptors only, the independently built **Linux test runner** records executed regions, not merely installed mappings. The native/Android product still compiles the original files: only the linux_glibc source selection uses the three observed copies. During an observed input, an executed lite/heavy entry makes two equal stores to its own host-side mailbox; no guest register, flags, stack slot, or guest address is used as a destination. The interpreter counts the actual target PC immediately before it is decoded, including the batch loop. Warm-up writes are erased before each formal input. Each position of `executed_paths` in the shard JSON corresponds to the same input/result position: **H/L** direct heavy/lite, **I** interpreted, **h/l** actual heavy/lite entry followed by an interpreter side exit at the tested instruction. Missing/ambiguous receipts fail. FMAX with ordinary inputs and distinct NaN payloads must show both paths and their values must match the independent oracle. These instrumented Linux measurements are for semantics, not performance or Android device acceptance.

标量浮点按实际操作数和每种舍入、冲零、默认 NaN 配置核对完整状态。每个正式输入有一条实际执行路径收据；生成了机器码、走过预热或只看到 perf 映射，都不算该输入已在 heavy 执行。结果不符单列，解释回退不冒充优化层直接执行。所有运行在 GitHub CI。


### Reviewed numerical discrepancies / 已知数值错误

FP comparisons use the same SHA-pinned QEMU 11.1.4 binary as the vector jobs. Both independent references must agree before a value can be attributed to Digitalis. A reference disagreement or an absent execution witness is never a known value error. When both reference CPUs signal SIGILL, the runner records that separate outcome instead of inventing register values. A guest SIGILL on an encoding that a reference executes is missing support: it fails unless `tests/insn/known-sigill.txt` lists that exact test, mode and reference, and a listed one that stops failing is red too.

A failing remote shard emits a **candidate** `<category>--<mode>.json` next to its result. Only a reviewed file committed under `tests/insn/known-fp/` can register a known result. Its row names the exact instruction/chain, a SHA-256 over ordered (little-endian case number, SHA-256 of normalized input bytes) pairs, and a pattern. Patterns join actual tier (H/L/I/h/l), full observed register differences (field, expected little-endian bytes, actual bytes), and exact inclusive case-number ranges. Dictionary entries are shared for size, not generalized across instructions. The fixed seed and input generator reproduce each full input. Changed input, new/different wrong bytes or tier, a missing probe, or an unexpected pass turn the job red. Runs with `--weekly` or another seed append inputs from that seed: those are reported apart for each test and mode. An unreviewed field fails the gate; a new combination of previously reviewed fields alone does not. A default-FPCR numerical error of a kind not reviewed on fixed default inputs for this exact test and mode still fails, for scalar and vector alike: another register, a wrong byte outside a floating lane at a new position, a number where a NaN is due or the reverse, or a wrong sign. The lane does not matter: wrong numerical values of the same sign are the same kind of error regardless of their distance from the expected number. Fixed results still compare every exact byte. Vector floating tests append at least 32 default-FPCR fixed inputs before the random suffix, preserving all prior input bytes and case numbers. Known wrong inputs and ordinary passes are counted separately.

原生和 QEMU 的结论不一致不能算作 Digitalis 出错。候选表只是当次记录，不会自动变成基准；必须核对后提交审核。表中逐条列出算错的输入编号、执行档位和寄存器期望/实际值，并绑定输入指纹。漏测、意外修复、出现新或不同的偏差都会报红。

### Half-precision SIGILL checks / 半精度 SIGILL 复测

For [#1018](https://github.com/ModAVD/ModAVD/issues/1018), the baseline
`9989d76` raised SIGILL at the target PC for 186 FHM encodings and
8 scalar SIMD half-precision fixed-point conversion encodings. Including
consumer chains, these accounted for 239 tests per mode. All 130,161
fixed inputs per mode (seed 54017) matched both the
[Arm recordings](https://github.com/ModAVD/ModAVDDigitalis/actions/runs/52443114484)
and QEMU 11.1.4 after the fix. The 717 corresponding rows were removed
from `known-sigill.txt`. No guest HWCAP bits changed.

基线 `9989d76` 在 186 条 FHM 编码和 8 条 SIMD 标量半精度定点转换编码处触发
SIGILL。含消费链在内，每种模式均复测了 239 个用例、130,161 组固定输入
（种子 54017）。修复后，三种模式的输出都与原生 ARM 记录和 QEMU 11.1.4
一致，因此移除对应的 717 条 SIGILL 记录。客体 HWCAP 声明不变。

### Interpreting pending and known results

A reason in `a7-pending.tsv` is unresolved work, not a pass. The list is empty.
SMSTART and SMSTOP were its last corpus words: only QEMU runs them, the guest does not
declare SME, and `sys-traps` requires SIGILL at the word with an unchanged state for all
four starting values of SM and ZA. A timeout, missing tier
receipt or lack of a common reference is not a confirmed implementation bug.
A known discrepancy is keyed by a full observed frame and exact mode. A
changed result or unexpected recovery still fails for review. In particular,
an implementing QEMU paired with a physical Arm that lacks the optional
instruction can establish missing guest support, not a dual-reference fault
ABI discrepancy. See `pending-signal-abi.tsv` for that distinction.


### 浮点错值、随机输入与 SIGILL

报告首表将默认 FPCR 的数值错误按指令名归并，列受影响测试数、执行档和一组实际输入、期望、结果；后面的表按请求档位、实际执行层和 FPCR 区别数值不同、仅 NaN 表示不同、NaN 表示和状态位都不同、仅状态位不同。默认 FPCR 和仅开 FZ 的数值差逐例列出；完整输入、期望/实际寄存器及执行层保存在 severity-default-fz.jsonl。上述分类只为阅读，不放宽固定用例的逐字节登记。随机尾部不进固定名单；错误保留用例号、完整输入、执行层和寄存器差。默认 FPCR 下随机输入算错数值时，标量和向量用同一条规则：只有错法在同一条测试、同一档的固定默认 FPCR 输入上登记过才不报错。错法看：哪个寄存器；浮点通道里是「该是 NaN 却得数」、反过来，还是数值错、符号对不对（不管在第几个通道）；浮点通道以外的字节看位置。同符号的错数不论差多少都算同一类错法。有一种没登记过就报错；别的 FPCR 下的错不例外。浮点向量测试在旧固定输入之后、随机尾部之前补至少 32 个默认 FPCR 固定输入，保留旧用例号和每个字节。其他随机差按同一用例、同一档已登记字段的并集判断：出现未登记字段才报错，已登记字段的新组合和具体数值不同只记录、不判红。默认 FPCR 的真值错误仍按上面的严格特征判断；固定输入仍逐字节核对。已有错误消失时列出消失的用例号。

程序自身收到 SIGILL 时须核客体故障地址，不能把主机超时当作指令未定义。参考能执行而 Digitalis 发出 SIGILL 的，只能按 known-sigill.txt 登记的指令、档位和参考来源单列：新增或消失都报错，不算数值通过。客体自己的 HWCAP 和 /proc/cpuinfo 声明另列，不能拿原生 ARM 运行器的能力声明代替。

## Memory batches

`memory.py` selects individual corpus encodings, not only mnemonics. The
registry in `descriptors.py` owns the categories of the native, QEMU, and three-mode CI jobs.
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
The two SETG corpus words need allocation tags, which the guest does not have, so
they are in `not-tested.tsv`. The R31 copy is reported as an operand constraint.
Negative controls for ordinary transfers flip one memory byte, each guard and
the writeback base independently; SIMD structure loads additionally corrupt
the high lane. An expected failure must name the exact field and input.

Instructions whose register overlap makes writeback architecturally
CONSTRAINED UNPREDICTABLE are in `not-tested.tsv` at their exact encodings. Unscheduled
address forms are listed there likewise, not counted as passes.
In particular, the LDTP operand-overlap encodings (ldtp, seven
encodings), stgp (five), and stxp (four) have duplicate destinations,
writeback/base overlap or store-status overlap. Other non-overlapping
encodings of these mnemonics are scheduled. Five additional SIMD LDTP/LDTNP
words have duplicate vector destinations, and RCW/THE and RCWS forms need
the architectural checked-memory-domain result (Arm DDI0487 C3.2.17);
neither ordinary CAS/SWP nor a guessed ordinary-memory check establishes
the required behavior. These exact words are in `not-tested.tsv`.

The `mem-pair`, `mem-lse`, and `mem-order` shards also run
`memory-aux.py` in separate Linux processes. Active complete results are in
`memory-scenarios.tsv`. Guard-page probes check the signal, code, fault address
and preceding byte for ordinary accesses, `LDARB`/`STLRB` and `LDAPURB`/`STLURB`.
Separate probes check matched, cleared and different-address exclusive stores
and the supplementary value histories below. Each successful scenario must
reject a deliberately corrupted result. The two four-thread LSE histories
(`threads-add`, `threads-swap`) and the full ordering case (`ordering`) also
require successful pthread joins. They timed out in run 52261336787 with all
workers done, because `clone3` lost `child_tid`; they are required since that is
fixed. Tagged anonymous memory is not tested (`not-tested.tsv`) until the translator
declares MTE; its fixture and predicate stay.
A missing MTE HWCAP is explicitly unavailable, **not** a successful tagged
memory run. The ordinary MTE instruction probes on a normal mapping cover a
different condition. The same static Linux executable is used everywhere.
`threads-add-values`, `threads-swap-values` and `ordering-values` independently
capture the same 16,384 operations or 4,096 handoffs after observing each
worker's release/acquire completion flag. They check the complete histories
or error count and the same negative controls. These are supplementary
value-only observations in `memory-supplementary-values.tsv`, **not** pthread
lifecycle success, which only the three cases with joins show.
These process-level scenarios do not assert which execution tier was installed;
per-word JIT installation evidence is captured by the instruction probes.
If a memory instruction returns bytes but the newest mapped range is the wrong
tier, both gates are recorded separately and the row still fails; the bytes
are compared rather than discarded. Each single-target mem-index input also
uses the existing CI-only mailbox to witness actual heavy/lite region entry
and exact-PC interpretation. Missing, ambiguous or wrong executed paths stay
red and appear with the independent numerical status in memory-index-tiers.tsv.

### Memory random tail (`--weekly`) / 访存随机输入（`--weekly`）

The six fixed inputs remain exactly reviewed per variant and mode: input
digest, case number, every expected/actual field byte, and the complete
set of reviewed wrong cases must match. A new, changed or unexpectedly
correct fixed input fails. The `--weekly` tail adds eight separately recorded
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
多、少、变都判红。`--weekly` 在末尾加的八个随机输入单列：无已知错误的用例一错即红；有已知错误的，
若同一用例、同一档新错只在已登记字段类的并集内（内存及前后哨兵合为一类，各寄存器、
SP、状态字段和 V 寄存器分别按名字），只记录不同具体数值、不单独判红。新字段仍报红，
已有随机错并不算数值通过，也不放宽真实执行档的判据。JSON 保存完整输入、期望、实际和档位证据。

### Extensions that the guest does not declare

The guest declares FP, ASIMD, AES, PMULL, SHA1, SHA2, CRC32, LSE and CPUID. An
encoding of any other extension must raise SIGILL, unless the translator implements it
anyway. `memory-known-outcomes.tsv` lists memory encodings where the ordinary comparison is
not enough, and `known_outcomes.py` has the rules:

- **Known errors**, where the word comes back with a value or ends with another signal. There
  are none now. A row gives the outcome exactly, and each mode runs the word once, with the
  first fixed input and without warming up.
- **`undefined`.** 13 FEAT_LSE128 and 21 FEAT_MOPS words that only QEMU runs, because the Arm
  runner lacks both extensions. The run requires SIGILL at the encoding in all three modes and
  a guest that does not declare the extension. This is reported apart, never as a value pass.
  For 15 of the MOPS rows, the main and epilogue instructions, SIGILL may come at the first
  instruction of their group, as on an Arm CPU without the feature; the encoding itself is
  then not reached, and the summary says how many those are.

A different outcome, a missing one or a lost reference turns the job red, and the summary
computes every outcome again from the receipts. Once an error is corrected, the job turns red
once and the row changes in the same pull request: it is removed if both references raise
SIGILL, and becomes `undefined` if only QEMU runs the word.

The decoder used to ignore the bits that tell FEAT_LSUI, FEAT_LRCPC3, FEAT_LSE128 and
FEAT_MOPS from older instructions: `LDAPUR B8,[X3,#-48]` ran as `LDR S8` (literal).
301 rows with both references, the 17 words of `memory-a9-known-returns.tsv` and 36 pending
STTXR/STLTXR words now belong to the ordinary check that Arm, QEMU and the guest all raise SIGILL.

The 10 FCVTN and FMLALLTT words of FEAT_FP8, with four chains, and SMSTART and SMSTOP of
FEAT_SME are in `known-sigill.txt` for the same reason: only QEMU runs them, and the guest has to
raise SIGILL at the word in all three modes. The decoder used to run the FP8 words as FCADD or FCMLA.

45 ADDG and SUBG words were in this list until the Arm runners were found to disagree
about them. Bits [15:14] of both instructions should be zero, and in these words they are
not. The architecture leaves the result open then: CPU part 0xd49 raises SIGILL, 0xd84
ignores the two bits. The guest may do either (its decoder raises SIGILL now), so the words are in `not-tested.tsv`. ADDG and SUBG with the bits at zero stay tested.

### A3 closeout and exact unfinished inventory

The completed run 52261336787 measured 26,901 variant/mode observations.
At that historical commit, memory-pending.tsv listed
785 words (741 corpus, 44 synthetic, 893 original variants per mode).
Reasons distinguish 399 dual-reference SIGILL words (371 guest returns a
value, 28 guest terminal SIGSEGV); 149 single-value-reference words (124
match the native-only value, 25 differ from the QEMU-only value and are
suspected errors); nine MOPS words with a QEMU value but guest SIGSEGV
(suspected errors), and 228 with insufficient execution-tier evidence.
See [the A9 retest](A9-memory.md) for what is scheduled on the current baseline.
These historical results are **not** known-value passes. The corpus words return to
not-yet-tested.txt and synthetic words to deferred-encodings.txt.

Today memory-pending.tsv is history and layout, not a list of open work. It has 169 words: the 124 with
only a native value and 45 ADDG and SUBG words. All of them are in not-tested.tsv with their reason,
and the quick check and the summary fail on a word that is not. The rows only keep the place
of these words in the ELF. memory-aux-pending.tsv is empty. Once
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
Native ARM and QEMU agreed on all 12,042 numerical discrepancies recorded
in that run. The `CLREX` and integer `LDAPUR*`/`STLUR*` fixes removed 7,722 and
1,026 observations respectively. The offsets of authenticated loads, the tag 0 of
ADDG, SUBG and IRG, and the offsets and alignment of STGP and STZ2G removed the rest.

On Linux, use the reference and host-runner artifacts described above.
For example, from a native `mem-lse` artifact and its unpacked QEMU/host
receipts: `python3 -I -B tests/insn/memory-aux.py reference two-gear --root arm64-host-runner`.
To add an ISA case, add its encoding and operand role to `memory.py`,
delete only its matching backlog row and run the complete CI matrix.
To add a system scenario, declare the independent value predicate and negative
mutation in `memory-aux.py` alongside its fixture in `memory-system.c`.

## Words that run alone: CMPBR, BLR XZR, DC ZVA

`sys-isolated` holds the words whose wrong translation can be a wrong jump, a
signal or a hang: the 238 CMPBR words of the corpus (FEAT_CMPBR, compare and
branch), BLR XZR (`d63f03e0`) and DC ZVA (`d50b7420`). The previous decoder treated
CMPBR as CBZ/CBNZ, using the wrong test and a 19-bit displacement in
place of a 9-bit displacement. `isolated.py` has the words, inputs, model and ELF layout,
`isolated.c` the program, `isolated_run.py` the clock, the comparison and the list.

- **Layout.** Every word has a page of its own, filled with BRK. The next segment
  is more than 1 MiB away, the reach of CBZ/CBNZ. A wrong jump therefore ends at
  one exact PC and cannot wander into other code. QEMU and the translator reserve
  these gaps with PROT_NONE when they load the program, so the si_code of a wrong
  jump is the measured one, not a statement about what Linux would report.
- **Inputs.** Eight fixed inputs per CMPBR word (equal, one above, one below,
  sign bit, zero, unrelated bits above the compared width), two for the others.
  Every seed runs the same ones; there is no random tail.
- **Result.** One line per input: `fall`, `taken`, `sig=` with si_code, PC and
  si_addr, `loop` with its PC, `exit=` or `timeout=`, followed by every changed
  X0-X30, SP, NZCV, FPSR, FPCR, V0-V31 and arena byte range, or `state=same`.
  Addresses are relative to the word. The process continues after a signal and is
  replaced after an exit or a hang.
- **Hangs.** The clock of an input starts when the program says it is about to
  run the word. A program that stays at one PC for five timer samples reports
  `loop` itself. Otherwise `timeout=spinning` needs 2 seconds **and** 1.5 seconds
  of the process's own CPU time, so a slow machine only makes the test wait (up
  to 30 seconds, then `timeout=blocked`). The process is killed and reaped, and a
  hang counts only if a new process repeats it. A listed hang accepts neither
  the other kind, nor a loop, nor a signal, nor an exit.
- **References.** The hosted Arm lacks FEAT_CMPBR and raises SIGILL at the word.
  CMPBR thus has **one** executing reference, the pinned QEMU 11.1.4. Its
  result must equal the answer computed from the architecture's definition of
  each condition. BLR XZR has both references. DC ZVA is judged by the
  DCZID_EL0 that the same process reads: a permitted DC ZVA clears exactly that
  block, a prohibited one clears 64 bytes.
- **Deliberate difference from the architecture.** The translator reports DC ZVA as
  prohibited (DCZID_EL0 = 0x10), so that programs use stores it can translate. The
  architecture then makes DC ZVA undefined. It clears a 64-byte block instead: every
  Arm device permits DC ZVA with that size, and some programs do not read DCZID_EL0.
- **Tiers.** Lite and two-gear require a receipt at the measured PC.
  The standard warm-up selects an input that returns on both the old
  and new decoders. It skips BLR XZR and four CMPBR words on XZR
  (`7401fa5f`, `7419f7ff`, `74f0269f`, `f449325f`). In two-gear mode
  the report records Lite for these five words and leaves Heavy unmeasured.
- **List.** `known-isolated.tsv` has one row per wrong input: word, mode, input
  number and digest, expected line, actual line and the CI run that measured it.
  A row matches only as a whole. A new wrong line, a changed one and one that has
  gone are all red, and `summary.py` checks the list against the shards again.

All 238 CMPBR words now match the QEMU and architectural answers on all
1,904 fixed inputs in each mode. Replaying [run 52488335078](https://github.com/ModAVD/ModAVDDigitalis/actions/runs/52488335078)
resolved 1,486 listed errors per mode across 236 words. The regular
two-gear run measured 234 words in Heavy and the four XZR words in Lite.
A separate check warmed each XZR word with its first fixed input and
verified Heavy code at its PC before and after the eight measured inputs.
BLR XZR and DC ZVA are no longer listed either. In the run below they were still wrong.

[CI run 52372231883](https://github.com/ModAVD/ModAVDDigitalis/actions/runs/52372231883)
recorded the same outcomes in all three modes.

- **CMPBR** had 485 missed branches and 1,001 jumps to the wrong address.
  Of the latter, 425 should have jumped to the CMPBR target and 576 should
  have fallen through. All 1,001 raised SIGSEGV at the CBZ/CBNZ target.
  The two passing words, `f51238bf` and `f5c8babf`, tested XZR and never
  branched under either interpretation.
- **BLR XZR**: SIGSEGV with PC 0, si_addr 0 and the right X30, but si_code is
  SEGV_ACCERR (2) instead of SEGV_MAPERR (1).
- **DC ZVA**: the guest reads DCZID_EL0 = 0x10, which prohibits the instruction.
  It did nothing and execution continued. Now it clears 64 bytes, see above.

`test-isolated.py` checks all of this before the component is built: the list
rules, the clock on processes that spin, sleep, answer late or exit, and the real
program on QEMU, including 144 synthetic CMPBR words.

A row may leave `known-wrong-unlisted.tsv` (confirmed errors that are not
scheduled) only if its exact encoding is in the formal comparison plan. The
reference jobs compare that file with the Git baseline.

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

The measured set covers immediate B/BL and B.cond/BC.cond, CBZ/CBNZ,
TBZ/TBNZ, register BR/BLR/RET, and ADR/ADRP. Conditional branches also consume
adjacent flag producers in both widths, with all sixteen condition fields.
Authenticated branches and returns use genuine PACIA/PACIB on one of two
hard-coded local destinations; keys are never read. Any unchanged source is
checked bit-for-bit inside that worker before the input address is restored for
cross-process comparison. The numeric return link produced by BL/BLR is never
masked. Raw self-branches first run an unscored preparation; a permanently
taken self-loop still needs a bounded watchdog during preparation. A genuine
SIGILL at the measured PC returns only to the fixture checkpoint during
discarded preparation, then the formal pass independently reports the
original wire fault; warm-up reports a real target fault without a success
acknowledgement or repeated attempts. Unexpected fault PCs remain errors. Formal
results require two consecutive timer observations at the exact same measured
PC, with a normal signal return between them. An intervening other PC resets
the observation count. The signal handler reads its own registers from its
signal frame, never edits it. Ordinary fall-through is a distinct marker.

Under Digitalis each raw self-branch word gets a process of its own. The fixture
leaves its signal handler with `siglongjmp` twice per taken input, and the
translator probably does not free the host stack of a handler that was left this
way: in run 52512796809 the word `94000000` stopped in all three modes after
about 1,180 such inputs in one process, and every later word passed in a new
one. A new process per word **avoids** this suspected product error, it does not
test it. `s2-handler-jump-out` in `tests/programs` does (ModAVD/ModAVD#1018). A read timeout now
says how many inputs of the request had arrived.

Additional fixed-label programs exercise loop promotion, a second entry inside
the same guest block, a different valid local return continuation, up to 255
nested calls, a 64 KiB page crossing, and two mutually branching blocks. All
compare the full state. The promotion case additionally compares the long call
immediately after the measured lite-to-heavy transition.

### Not scheduled (not passes or accepted wrong values)

The prior complete/partial evidence is retained in [CI run 52250794665, attempt
2](https://github.com/ModAVD/ModAVDDigitalis/actions/runs/52250794665/attempts/2)
and earlier run 52204264998. Do not count these as tested:

- 550b097f and 551ee37f / RETAASPPC: hosted ARM and pinned QEMU raised SIGILL
  during signing setup, before the actual return instruction was reached.
  Neither word has a measured target result.

The multi-block variants `nested`, `fan-in` and `indirect-fanout` had no heavy
region in the two-gear mode until their code moved in front of the entries. It
used to follow them within 800 bytes, and the heavy tier takes code that close
behind a forward jump into the region of the jump. The entry was promoted first
and then ran the flow itself, so the counter of the flow stopped short of the
threshold. The optimizer supports all three. They need the same heavy receipt as
every other word now.

All other cases keep the original comparison and exact execution-tier gates.
Every seed preserves all 18 default inputs; only the additional 32 inputs of
`--weekly`, or two of another seed without it, vary. This batch registers no wrong-value
results, so any mismatch, including a random-tail mismatch, remains red.
For flag producer/conditional pairs, the canonical 18 inputs are unchanged;
we append the minimum missing-outcome samples found by a finite ordinary
arithmetic/NZCV edge search. The actual landing marker is checked separately
for every input. branch-condition-edges.tsv enumerates the observed and missing
sides in each mode, including AL/NV (always takes) and other sides the
finite search did not realize; absence is never called coverage.

An unlisted confirmed-error row may only be removed relative to the actual
Git baseline if its exact raw primary corpus encoding enters the formal
comparison plan. A synthetic variant or reserved slot is insufficient; the
usual full matrix receipt checks still apply. The quick protocol checks the
list deletion gate with synthetic text records, not new guest instructions.

Authentication coverage is limited to positive, legitimately paired local
calls and the existing result/protocol rejection checks. Actual invalid
signature behavior is not measured by this follow-up (`s2-altered-signature` in
`tests/programs` covers one), and the two RETAASPPC
setup-unsupported rows are in `not-tested.tsv`.
