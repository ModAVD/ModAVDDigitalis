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

A failing remote shard emits a **candidate** `<category>--<mode>.json` next to its result. Only a reviewed file committed under `tests/insn/known-fp/` can register a known result. Its row names the exact instruction/chain, a SHA-256 over ordered (little-endian case number, SHA-256 of normalized input bytes) pairs, and a pattern. Patterns join actual tier (H/L/I/h/l), full observed register differences (field, expected little-endian bytes, actual bytes), and exact inclusive case-number ranges. Dictionary entries are shared for size, not generalized across instructions. The fixed seed and input generator reproduce each full input. Changed input, new/different wrong bytes or tier, a missing probe, or an unexpected pass turn the job red. Weekly and replay runs append inputs from their own seed: those are reported apart for each test and mode. An unreviewed field fails the gate; a new combination of previously reviewed fields alone does not. A default-FPCR numerical error of a kind its fixed inputs do not show still fails: another register, a wrong byte outside a floating lane at a new position, a number where a NaN is due or the reverse, or a wrong sign. The lane does not matter. Vector tests have only 2 to 9 default-FPCR fixed inputs, so there a kind reviewed for the same test under another FPCR is counted in the summary instead of failing. Known wrong inputs and ordinary passes are counted separately.

原生和 QEMU 的结论不一致不能算作 Digitalis 出错。候选表只是当次记录，不会自动变成基准；必须核对后提交审核。表中逐条列出算错的输入编号、执行档位和寄存器期望/实际值，并绑定输入指纹。漏测、意外修复、出现新或不同的偏差都会报红。


### 浮点错值、随机输入与 SIGILL

报告首表按请求档位、实际执行层和 FPCR 区别数值不同、仅 NaN 表示不同、NaN 表示和状态位都不同、仅状态位不同。默认 FPCR 和仅开 FZ 的数值差逐例列出；完整输入、期望/实际寄存器及执行层保存在 severity-default-fz.jsonl。上述分类只为阅读，不放宽固定用例的逐字节登记。随机尾部不进固定名单；错误保留用例号、完整输入、执行层和寄存器差。默认 FPCR 下随机输入算错数值时，只有错法在这条测试的固定输入上登记过才不报错。错法看：哪个寄存器；浮点通道里是「该是 NaN 却得数」、反过来，还是数值错、符号对不对（不管在第几个通道）；浮点通道以外的字节看位置。有一种没登记过就报错。向量每条测试只有 2 到 9 个默认 FPCR 的固定输入，所以同一条测试在别的 FPCR 下登记过的同类错只在汇总里单列计数，不报错。其他随机差按同一用例、同一档已登记字段的并集判断：出现未登记字段才报错，已登记字段的新组合和具体数值不同只记录、不判红。默认 FPCR 的真值错误仍按上面的严格特征判断；固定输入仍逐字节核对。已有错误消失时列出消失的用例号。

程序自身收到 SIGILL 时须核客体故障地址，不能把主机超时当作指令未定义。参考能执行而 Digitalis 发出 SIGILL 的，只能按 known-sigill.txt 登记的指令、档位和参考来源单列：新增或消失都报错，不算数值通过。客体自己的 HWCAP 和 /proc/cpuinfo 声明另列，不能拿原生 ARM 运行器的能力声明代替。
