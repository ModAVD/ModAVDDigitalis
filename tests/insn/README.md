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
An encoding counts as tested when every mode either returned compared values or
raised a confirmed undefined exception; missing support is listed, never a pass. An additional deferred-encodings.txt inventories scalar decoder-accepted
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

**Known translation errors (not passes).** Physical Arm and QEMU agree, the
three guest modes (`interpret-only`, `lite-translate-or-interpret`,
`two-gear`) all give the same other result, and the error is listed in
`tests/known-failures.txt`, run every time and compared exactly:

- SHA512H, SHA512H2, SM3PARTW2, SM3TT1A and SM3TT1B: 66 encodings, 2,980
  fixed inputs per mode return a wrong Vd. `a7-known-values.tsv` binds each
  input by SHA-256 and gives the expected and actual bytes.
- IRG with every tag excluded (`9ac21020`): the source register comes back
  unchanged instead of with tag 0. `a7-known-mte-frames.tsv` holds the
  complete frame.

Wrong guest results were also seen for RMIF, the UMAX/UMIN immediate forms and
DC ZVA. They lack a second executing reference or the per-field differences,
so they are not listed as known errors yet: see `a7-pending.tsv`.

A new, changed or vanished error turns the job red. The whole-block AES
examples pass; SHA and SM3 are compared per instruction here, which says
nothing about how any application is affected.

**Random inputs of these value probes.** A weekly run appends 16 inputs, a
custom seed 2, after the fixed ones, which stay exact. A wrong random input
fails when that test has no listed error in that mode, or when it gets a
register wrong that the listed records never show. Other wrong bytes in a
listed register are recorded only: `random_mismatches` in the shard JSON
(case, full input, expected and actual bytes, tier) and a count of their own
in the summary.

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
compared across hosts. The guest modes that completed report DCZID_EL0 as
prohibiting DC ZVA, so that probe skips it there: DC ZVA is **not tested** on
the translator side. Reports are named native-, qemu-, or MODE-supplement.json.

The coverage artifact includes `system-registers.tsv`, a row per original
MRS/MSR/SYS operand (including unmeasured, immediate and double-register
forms), with the per-word decoder/lite/heavy classification separated from
all three actual result statuses. The table itself does not execute registers.
Raw random bits, private authentication keys and host addresses are not
included in that inventory. Optional matrices report bad signal metadata
separately instead of hiding a feature-advertisement mismatch.

The scheduled cache cases rewrite one constant-return leaf on one page and across two
pages. The worker-thread case remains in the fixture but is explicitly pending:
physical Arm and QEMU complete it, while all three guest modes hit its 120 s
deadline after the rewrite in runs 52250665066 and 52259342933. Each mapping follows write then execute;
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

The MTE probes are register-only; they do not dereference a tagged pointer or
change any tag protection. Only IRG (with all tags excluded, a deterministic
input) is run, and its error is listed. SUBP, SUBPS and GMI are **not run**:
`a7-pending.tsv` records what was seen and what is missing for each. PACGA checks the architecturally zero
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

### Scalar floating point / 标量浮点

The scalar descriptors cover binary16/32/64 arithmetic, fused operations, conditional comparison/selection, FP/integer and fixed-point conversions, and the FP forms in the scalar AdvSIMD encodings. Sources are the actual register fields, including FMA's accumulator, the selected indexed lane, both lanes of pairwise reductions, FMOV's upper D lane and the old destination of indexed FMLA/FMLS. The native ARM64 and independent QEMU runs generate complete state snapshots. Random guest register contents and fixed guest canaries are synthetic; no game or third-party dump is used.

Each real source receives signed zeros, subnormals, minimum normals and maximum finite magnitudes, infinities and two payloads each of quiet and signaling NaNs. Pairwise input combinations are generated on distinct source lanes, with separate precision/rounding and integer-conversion boundaries. FPCR covers all combinations of RMode/FZ/DN/FZ16; the full FPSR includes QC, IDC and the five cumulative IEEE exceptions. Plain entries and adjacent dependent instructions are reported separately.

For FP descriptors only, the independently built **Linux test runner** records executed regions, not merely installed mappings. The native/Android product still compiles the original files: only the linux_glibc source selection uses the three observed copies. During an observed input, an executed lite/heavy entry makes two equal stores to its own host-side mailbox; no guest register, flags, stack slot, or guest address is used as a destination. The interpreter counts the actual target PC immediately before it is decoded, including the batch loop. Warm-up writes are erased before each formal input. Each position of `executed_paths` in the shard JSON corresponds to the same input/result position: **H/L** direct heavy/lite, **I** interpreted, **h/l** actual heavy/lite entry followed by an interpreter side exit at the tested instruction. Missing/ambiguous receipts fail. FMAX with ordinary inputs and distinct NaN payloads must show both paths and their values must match the independent oracle. These instrumented Linux measurements are for semantics, not performance or Android device acceptance.

标量浮点按实际操作数和每种舍入、冲零、默认 NaN 配置核对完整状态。每个正式输入有一条实际执行路径收据；生成了机器码、走过预热或只看到 perf 映射，都不算该输入已在 heavy 执行。结果不符单列，解释回退不冒充优化层直接执行。所有运行在 GitHub CI。


### Reviewed numerical discrepancies / 已知数值错误

FP comparisons use the same SHA-pinned QEMU 11.1.4 binary as the vector jobs. Both independent references must agree before a value can be attributed to Digitalis. A reference disagreement or an absent execution witness is never a known value error. When both reference CPUs signal SIGILL, the runner records that separate outcome instead of inventing register values. A guest SIGILL on an encoding that a reference executes is missing support: it fails unless `tests/insn/known-sigill.txt` lists that exact test, mode and reference, and a listed one that stops failing is red too.

A failing remote shard emits a **candidate** `<category>--<mode>.json` next to its result. Only a reviewed file committed under `tests/insn/known-fp/` can register a known result. Its row names the exact instruction/chain, a SHA-256 over ordered (little-endian case number, SHA-256 of normalized input bytes) pairs, and a pattern. Patterns join actual tier (H/L/I/h/l), full observed register differences (field, expected little-endian bytes, actual bytes), and exact inclusive case-number ranges. Dictionary entries are shared for size, not generalized across instructions. The fixed seed and input generator reproduce each full input. Changed input, new/different wrong bytes or tier, a missing probe, or an unexpected pass turn the job red. Weekly and replay runs append inputs from their own seed: those are reported apart, and are red when a test gets registers wrong that its reviewed row never shows, or has a default-FPCR numerical difference unlike those of its fixed inputs (other registers, a wrong byte outside those known to go wrong, or a different exchange of NaN and number); known wrong inputs and ordinary passes are counted separately.

原生和 QEMU 的结论不一致不能算作 Digitalis 出错。候选表只是当次记录，不会自动变成基准；必须核对后提交审核。表中逐条列出算错的输入编号、执行档位和寄存器期望/实际值，并绑定输入指纹。漏测、意外修复、出现新或不同的偏差都会报红。

### Interpreting pending and known results

The per-word reasons in `a7-pending.tsv` are unresolved work, not passes.
The original corpus entries also stay in `not-yet-tested.txt`; synthetic
deferred words stay in `deferred-encodings.txt`. A timeout, missing tier
receipt or lack of a common reference is not a confirmed implementation bug.
A known discrepancy is keyed by a full observed frame and exact mode. A
changed result or unexpected recovery still fails for review. In particular,
an implementing QEMU paired with a physical Arm that lacks the optional
instruction can establish missing guest support, not a dual-reference fault
ABI discrepancy. See `pending-signal-abi.tsv` for that distinction.


### 浮点错值、随机输入与 SIGILL

报告首表按请求档位、实际执行层和 FPCR 区别数值不同、仅 NaN 表示不同、NaN 表示和状态位都不同、仅状态位不同。默认 FPCR 和仅开 FZ 的数值差逐例列出；完整输入、期望/实际寄存器及执行层保存在 severity-default-fz.jsonl。上述分类只为阅读，不放宽固定用例的逐字节登记。随机尾部不进固定名单；错误保留用例号、完整输入、执行层和寄存器差。默认 FPCR 下随机输入算错数值时，和这条测试固定输入上已登记的错误特征相同才不报错：错的寄存器相同，错的字节没有超出已登记的位置，「该是 NaN 却得数」之类的性质也相同；有一条不同就报错。其他随机差出现未登记的寄存器组合也报错。特征相同但数值不同的，只记录、不判红；固定输入仍逐字节核对。已有错误消失时列出消失的用例号。

程序自身收到 SIGILL 时须核客体故障地址，不能把主机超时当作指令未定义。参考能执行而 Digitalis 发出 SIGILL 的，只能按 known-sigill.txt 登记的指令、档位和参考来源单列：新增或消失都报错，不算数值通过。客体自己的 HWCAP 和 /proc/cpuinfo 声明另列，不能拿原生 ARM 运行器的能力声明代替。
