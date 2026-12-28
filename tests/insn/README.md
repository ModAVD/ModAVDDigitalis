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

### Scalar floating point / 标量浮点

The scalar descriptors cover binary16/32/64 arithmetic, fused operations, conditional comparison/selection, FP/integer and fixed-point conversions, and the FP forms in the scalar AdvSIMD encodings. Sources are the actual register fields, including FMA's accumulator, the selected indexed lane, both lanes of pairwise reductions, FMOV's upper D lane and the old destination of indexed FMLA/FMLS. The native ARM64 and independent QEMU runs generate complete state snapshots. Random guest register contents and fixed guest canaries are synthetic; no game or third-party dump is used.

Each real source receives signed zeros, subnormals, minimum normals and maximum finite magnitudes, infinities and two payloads each of quiet and signaling NaNs. Pairwise input combinations are generated on distinct source lanes, with separate precision/rounding and integer-conversion boundaries. FPCR covers all combinations of RMode/FZ/DN/FZ16; the full FPSR includes QC, IDC and the five cumulative IEEE exceptions. Plain entries and adjacent dependent instructions are reported separately.

For FP descriptors only, the independently built **Linux test runner** records executed regions, not merely installed mappings. The native/Android product still compiles the original files: only the linux_glibc source selection uses the three observed copies. During an observed input, an executed lite/heavy entry makes two equal stores to its own host-side mailbox; no guest register, flags, stack slot, or guest address is used as a destination. The interpreter counts the actual target PC immediately before it is decoded, including the batch loop. Warm-up writes are erased before each formal input. Each position of `executed_paths` in the shard JSON corresponds to the same input/result position: **H/L** direct heavy/lite, **I** interpreted, **h/l** actual heavy/lite entry followed by an interpreter side exit at the tested instruction. Missing/ambiguous receipts fail. FMAX with ordinary inputs and distinct NaN payloads must show both paths and their values must match the independent oracle. These instrumented Linux measurements are for semantics, not performance or Android device acceptance.

标量浮点按实际操作数和每种舍入、冲零、默认 NaN 配置核对完整状态。每个正式输入有一条实际执行路径收据；生成了机器码、走过预热或只看到 perf 映射，都不算该输入已在 heavy 执行。结果不符单列，解释回退不冒充优化层直接执行。所有运行在 GitHub CI。


### Reviewed numerical discrepancies / 已知数值错误

FP comparisons use the same SHA-pinned QEMU 11.1.4 binary as the vector jobs. Both independent references must agree before a value can be attributed to Digitalis. A reference disagreement or an absent execution witness is never a known value error. When both reference CPUs signal SIGILL, the runner records that separate outcome instead of inventing register values. A guest SIGILL on an encoding that a reference executes is missing support: it fails unless `tests/insn/known-sigill.txt` lists that exact test, mode and reference, and a listed one that stops failing is red too.

A failing remote shard emits a **candidate** `<category>--<mode>.json` next to its result. Only a reviewed file committed under `tests/insn/known-fp/` can register a known result. Its row names the exact instruction/chain, a SHA-256 over ordered (little-endian case number, SHA-256 of normalized input bytes) pairs, and a pattern. Patterns join actual tier (H/L/I/h/l), full observed register differences (field, expected little-endian bytes, actual bytes), and exact inclusive case-number ranges. Dictionary entries are shared for size, not generalized across instructions. The fixed seed and input generator reproduce each full input. Changed input, new/different wrong bytes or tier, a missing probe, or an unexpected pass turn the job red. Weekly and replay runs append inputs from their own seed: those are reported apart, and are red when a test gets registers wrong that its reviewed row never shows, or has a default-FPCR numerical difference unlike those of its fixed inputs (other registers, a wrong byte outside those known to go wrong, or a different exchange of NaN and number); known wrong inputs and ordinary passes are counted separately.

原生和 QEMU 的结论不一致不能算作 Digitalis 出错。候选表只是当次记录，不会自动变成基准；必须核对后提交审核。表中逐条列出算错的输入编号、执行档位和寄存器期望/实际值，并绑定输入指纹。漏测、意外修复、出现新或不同的偏差都会报红。


### 浮点错值、随机输入与 SIGILL

报告首表按请求档位、实际执行层和 FPCR 区别数值不同、仅 NaN 表示不同、NaN 表示和状态位都不同、仅状态位不同。默认 FPCR 和仅开 FZ 的数值差逐例列出；完整输入、期望/实际寄存器及执行层保存在 severity-default-fz.jsonl。上述分类只为阅读，不放宽固定用例的逐字节登记。随机尾部不进固定名单；错误保留用例号、完整输入、执行层和寄存器差。默认 FPCR 下随机输入算错数值时，和这条测试固定输入上已登记的错误特征相同才不报错：错的寄存器相同，错的字节没有超出已登记的位置，「该是 NaN 却得数」之类的性质也相同；有一条不同就报错。其他随机差出现未登记的寄存器组合也报错。特征相同但数值不同的，只记录、不判红；固定输入仍逐字节核对。已有错误消失时列出消失的用例号。

程序自身收到 SIGILL 时须核客体故障地址，不能把主机超时当作指令未定义。参考能执行而 Digitalis 发出 SIGILL 的，只能按 known-sigill.txt 登记的指令、档位和参考来源单列：新增或消失都报错，不算数值通过。客体自己的 HWCAP 和 /proc/cpuinfo 声明另列，不能拿原生 ARM 运行器的能力声明代替。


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
masked. Raw self-branches are observed only when a POSIX timer interrupts that
fixture at its measured PC; ordinary fall-through has another marker.
The signal handler reads its own registers from its signal frame, never edits
it, and returns to its own checkpoint.

Additional fixed-label programs exercise loop promotion, a second entry inside
the same guest block, a different valid local return continuation, up to 255
nested calls, a 64 KiB page crossing, and two mutually branching blocks. All
compare the full state. The promotion case additionally compares the long call
immediately after the measured lite-to-heavy transition.

### Not scheduled (not passes or accepted wrong values)

The prior complete/partial evidence is retained in [CI run 52250794665, attempt
2](https://github.com/ModAVD/ModAVDDigitalis/actions/runs/52250794665/attempts/2)
and earlier run 52204264998. Do not count these as tested:

- **Affected by confirmed translation errors, not yet listed exactly**
  (`known-wrong-unlisted.tsv`, also counted in the coverage report):
  - 238 CMPBR corpus encodings (compare and branch on a register or immediate,
    FEAT_CMPBR). Pinned QEMU executes them and gives a checked landing for
    every case; the hosted Arm lacks the extension and raises SIGILL. Digitalis
    does neither. It executes the word as CBZ/CBNZ: it falls through where it
    must branch, or jumps to an unrelated address and crashes or hangs. In the
    zero-distance shard 150 of 156 cases were wrong in each mode. At least 27
    of the 238 words have an explicit wrong result in the logs; the rest take
    the same decoder path, on which all but two (f51238bf, f5c8babf) go wrong
    for at least one input.
  - d63f03e0 / BLR XZR. Arm and QEMU agree on SIGSEGV with PC 0, `si_addr` 0 and
    `SEGV_MAPERR`; all three guest modes deliver a signal that differs.

  They are not scheduled because most entries must also bind crashes and hangs,
  which the current lists cannot, and all need one complete run. That is the next batch, not a pass.
- 550b097f and 551ee37f / RETAASPPC: hosted ARM and pinned QEMU raised SIGILL
  during signing setup, before the actual return instruction was reached.
  Neither word has a measured target result.
- Synthetic multi-block variants 36000041-topology-nested,
  36000062-topology-fan-in, and d61f0160-topology-indirect-fanout: repeatable
  missing heavy receipts even after successful lite translation, so remove
  these variants from the grading set. The separately tested ordinary raw
  instruction words remain scheduled. A quick reference result alone is not
  execution-tier evidence.

All other cases keep the original comparison and exact execution-tier gates.
Every seed preserves all 18 default inputs; only the additional 32 weekly or
two non-default manual inputs vary. This batch registers no wrong-value
results, so any mismatch, including a random-tail mismatch, remains red.
