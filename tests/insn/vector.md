# Advanced SIMD oracle

The `vector-00` … `vector-11` PR checks divide the 64-/128-bit AdvSIMD register-data encodings across fixed shards. The decoder inventory, ARM machine, QEMU, and three translator modes are the same as for the other [instruction probes](README.md). A decoder/tier receipt is not a correct-value result. The 46 scalar integer Advanced SIMD corpus words (including SQDMULL, USHL, SQSHRN, MOV lane and scalar ADDP) use the same full-register and QC checks; scalar FP and crypto have separate owners; this register-data matrix is not a claim about all of AArch64.

For an individual failure download the corresponding `insn-answers-vector-NN` and host-runner artifacts, extract them as in the main instructions, and run the `check.py --only KEY` command printed by the failed check. Use the same seed. To extend this group update `vector.py`; keep the independent corpus and pending inventory consistent. The CPU/QEMU, not Python, compute the expected state. The Linux runner records H/L/I (and h/l for interpreter side exits) for each formal input; compilation/tier maps alone do not prove a NaN was handled entirely by the heavy tier.

* Vector lane widths come from the assembled operand (including indexed lanes, reductions, widen/narrow operands, mixed-width aliases, table-register lists, and vector↔GPR copies).
* Distinct sources use a pairwise covering array; different lanes cycle through different boundary patterns instead of all receiving the same splat. FP operands are seeded as raw bits (signed zeros, subnormals, infinities, finite extrema, quiet/signalling NaNs). Flag inputs include the four rounding modes, FZ, DN, FZ16, IDC and both initial QC values.
* Destructive operations such as MLA, BSL, TBX, XTN2 and insert-element treat the old destination as input. For table lookups additional indices exercise end-of-table and out-of-range behavior. Narrow writes are compared as full 128-bit registers. Saturation is compared through FPSR, not inferred from the destination.
* The shared wrong-value control corrupts an upper vector lane and FPSR.QC independently in addition to X0. Each mutation must produce exactly the intended field difference in case zero. Producer/consumer chains also check cross-instruction effects without discarding the producer.
* For newer words not named by the installed objdump, the harness seeds candidate vector registers with mixed lane widths; this is not proof of typed operand coverage or of execution by a particular tier. Consult native/QEMU/mode receipts and failure rows. A hardware exception or missing translation is not a numeric pass.
The vector shards use the pinned Debian QEMU 11.1.4 Linux-user executable, authenticated against the package SHA-256 and extracted once in CI (no system registration). The older Ubuntu reference can raise SIGILL on FP8 FCVTN/FMLALL encodings and can disagree with hardware on indexed FP16 FCMLA's cumulative invalid-operation bit. Do not ignore these differences or claim a translator failure until the independent references agree.


The accepted guest SIGILL wire receipt (INSNILL!, signal, actual guest fault PC, exit 132) distinguishes real unsupported targets from host timeouts or killed processes. Known SIGILL on an independently executable encoding is listed exactly by key/mode/reference and is never a numeric pass. Fixed inputs include the reviewed 54017 random witness, and extra seed/weekly inputs are separately reported. Every wrong value is classified by actual execution tier, FPCR, explicit output lane semantics, and separate FPSR/NZCV/QC markers; this changes reporting, not the byte comparator. The capability probe runs inside each guest runner to report its own HWCAP and /proc/cpuinfo Features, with actual SIGILL receipts sorted by advertised support. Complete high-priority cases, guest HWCAP words and guest-visible Features (not host capabilities) are archived separately. Weekly input differences are separate from fixed comparisons: a new field in this exact key and mode fails, combinations of previously reviewed fields alone do not. A new kind of default-FPCR numerical error remains a hard failure, except when the same test already shows that kind under another FPCR: each test has only 2 to 9 default-FPCR fixed inputs, so those are counted in the summary until more are added.
### Vector FADDP .2S after #30

[Run 52341307367](https://github.com/ModAVD/ModAVDDigitalis/actions/runs/52341307367) at `5e7069b4` is the first vector matrix with the FADDP change of #30. It changed 30 `FADDP .2S` variants in lite and in two-gear: in each mode 170 fixed inputs now match both references, and another 150 lost only extra FPSR bits (IOC, OFC or IXC) and are still wrong. No input became wrong, and no other register, tier or variant changed. [The audit by variant](known-fp/transition-30-vector.tsv) lists every changed input. The same 30 variants still have an error, so the row counts below stay as they are.

| Mode | Wrong fixed inputs before | Wrong fixed inputs now |
|---|---:|---:|
| Interpreter | 400,932 | 400,932 |
| Lite or interpreter | 536,814 | 536,644 |
| Two-gear | 580,492 | 580,322 |

The total is now 1,517,898. The section below records the earlier run.
## First complete fixed-seed matrix, 2026-12-28

[Run 52261284106](https://github.com/ModAVD/ModAVDDigitalis/actions/runs/52261284106) at `d14eab39` has all 12 native ARM and all 12 QEMU reference shards passing. The 36 Digitalis vector shards produced full result artifacts. Exactly 20,702 variant/mode rows with 1,518,238 wrong fixed inputs are registered from that run, only when both reference machines agree. The reference source, input fingerprints, actual execution tiers, expected and actual bytes and case numbers remain in the exact registries. The affected rows are **not value passes**. Each mode also has 230 independently supported variants with precise guest SIGILL at the target, exit 132; these are decoder-rejected instructions, recorded in `known-sigill.txt`, not numerical results.

| Mode | Matching variant rows | Known wrong variant rows | Wrong fixed inputs | Independent guest SIGILL rows |
|---|---:|---:|---:|---:|
| Interpreter | 24,415 | 5,238 | 400,932 | 230 |
| Lite or interpreter | 22,003 | 7,650 | 536,814 | 230 |
| Two-gear | 21,839 | 7,814 | 580,492 | 230 |

There were another 42 wrong variant/mode rows (9,843 input differences) and 522 precise SIGILL rows for which only QEMU 11.1.4 could execute the word; the real ARM runner rejected it. They are **not** registered as dual-reference errors. Their 114 exact encoding words (31 corpus words and 83 generated aliases) are deferred in `deferred-encodings.txt`, including the reason; the corpus words remain in `not-yet-tested.txt`. The original result artifacts retain all of those failures. Removing these exact words is not permission to discard other encodings or to promote a different chain to replace a deferred one. No newly created vector cases are needed to finish this batch.

At that exact historical head, the registered vector errors include 1,148 default-FPCR and 1,573 FZ-only actual value differences, apart from NaN representations and flag-only differences; the complete per-input evidence, separately grouped by mode and actual tier, is in the run's `insn-coverage` artifact. The same report lists QC differences/loss and guest HWCAP/feature receipts. A later run or advertised-feature correction must be reported at its own exact head; the earlier artifact is not silently rewritten.
