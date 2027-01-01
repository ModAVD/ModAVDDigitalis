# Known scalar FP discrepancies

### Floating-point conversions, comparisons and reciprocal steps ([#1018](https://github.com/ModAVD/ModAVD/issues/1018))

The [native ARM and QEMU 11.1.4 answers](https://github.com/ModAVD/ModAVDDigitalis/actions/runs/52946501502)
agree on 962,880 fixed inputs per mode across 2,896 tests and consumer chains
(seed 54017). The [combined runner](https://github.com/ModAVD/ModAVDDigitalis/actions/runs/53066448738)
matched both references for these inputs. The execution tier for each input
stayed the same. A corrected observation counts one input in one mode once,
even if both the register value and FPSR changed.

| Operation | Fixed inputs per mode | Rows removed | Corrected observations |
|---|---:|---:|---:|
| Floating point to integer, nearest even, down, up or toward zero | 181,889 | 2,594 | 199,604 |
| Floating point to fixed point | 18,532 | 243 | 16,134 |
| Half precision to single or double precision, including FCVTL and FCVTL2 | 23,744 | 534 | 22,587 |
| FCMP and FCMPE, including half-precision controls | 135,702 | 633 | 45,603 |
| FCCMP and FCCMPE, including half-precision controls | 160,300 | 591 | 25,800 |
| SIMD mask comparisons with a register | 219,762 | 1,282 | 83,614 |
| SIMD mask comparisons with zero | 48,066 | 970 | 21,981 |
| Single- and double-precision FRECPS | 79,470 | 453 | 189,081 |
| Half-precision mask comparisons and step controls, and FRSQRTS controls | 95,415 | 0 | 0 |
| Total | 962,880 | 7,300 | 604,404 |

The 45 affected files retain 7,135 rows and their original compression
dictionaries. The removals comprise 2,330 interpreter, 2,490 Lite and 2,480
two-gear rows. Counts exclude known SIGILL entries, the seed-dependent
tail and 88 additional inputs covering FPCR.AHP and the sign of the first
NaN operand of FRECPS.

### Integer conversion ([#1018](https://github.com/ModAVD/ModAVD/issues/1018))

For 299 encodings and their consumer chains, the 353 cases contained
55,158 inputs per mode. The [native Arm recordings](https://github.com/ModAVD/ModAVDDigitalis/actions/runs/52443114484)
and QEMU 11.1.4 agreed byte for byte (seed 54017). The table counts an
input in one mode as one observation. Each removed row now passes in its
original execution tier. The other rows retain their original entries.

| Conversion | Rows removed | Corrected observations |
|---|---:|---:|
| FCVTNS and FCVTNU to general or vector registers | 265 | 18,871 |
| Half-precision FCVTMS, FCVTPS, FCVTPU and fixed-point FCVTZS, FCVTZU | 141 | 14,523 |
| Unsigned integer to double, rounding down | 75 | 444 |

### Half-precision comparisons and rounding ([#1018](https://github.com/ModAVD/ModAVD/issues/1018))

With seed 54017, 155 encodings and their consumer chains covered 188 cases
and 81,106 inputs per mode. The regenerated programs used the same input
bytes as the [native Arm run](https://github.com/ModAVD/ModAVDDigitalis/actions/runs/52443114484).
QEMU 11.1.4 reproduced the recorded answers. Each mode cleared all 188
rows, including the two FRINTM cases that only differed in the NaN payload
with DN enabled. The 86,003 corrected observations across the three modes
break down as follows.

| Operation | Rows removed | Corrected observations |
|---|---:|---:|
| FMAX, FMIN, FMAXP, FMINP | 288 | 76,269 |
| FACGE, FACGT | 138 | 4,019 |
| FRINTI, FRINTM, FRINTP, FRINTX | 138 | 5,715 |

### Rounding and flush-to-zero ([#1018](https://github.com/ModAVD/ModAVD/issues/1018))

Relative to `9989d76`, 233 instruction and consumer-chain cases covered
143,032 fixed inputs per mode. The [native Arm recordings](https://github.com/ModAVD/ModAVDDigitalis/actions/runs/52443114484)
and QEMU 11.1.4 agreed byte for byte (seed 54017). The table counts a
test and mode as one row, and a single input in one mode as one observation.

| Operation | Rows removed | Rows reduced | Observations fully corrected | Observations partially corrected |
|---|---:|---:|---:|---:|
| Scalar SIMD FCVTAS and FCVTAU (S, D) | 12 | 0 | 1,103 | 0 |
| FCVTXN and FCVTXN2 | 21 | 0 | 942 | 0 |
| FMLS .4S (including indexed) and FNMSUB (S, D) | 74 | 296 | 8,216 | 378 |
| Total | 107 | 296 | 10,261 | 378 |

All changes to the multiply-subtract results and flags occurred with
FPCR.FZ set. For each partially corrected observation, every changed
32-bit lane now matches the reference and every changed FPSR bit removes
a previous difference. The remaining errors still count as failures.
All earlier dictionary entries kept their indices. The two double-precision
SIMD FCVTAS/FCVTAU cases and scalar FCVTXN now run in Heavy in two-gear
mode. No other execution path changed in these 51 shards.

### ARM64 half-precision arithmetic ([#1018](https://github.com/ModAVD/ModAVD/issues/1018))

Relative to `9989d76`, the following 312 encodings and their instruction
chains matched all 203,641 fixed inputs in each of the three modes. The
same inputs (seed 54017) were checked against the native Arm recordings
from [run 52443114484](https://github.com/ModAVD/ModAVDDigitalis/actions/runs/52443114484)
and a fresh run of QEMU 11.1.4. Both references agreed byte for byte.

| Half-precision operations | Encodings | Variant/mode rows removed | Wrong observations resolved |
|---|---:|---:|---:|
| FADD, FADDP, FSUB, FABD | 36 | 123 | 21,120 |
| FMUL, FMULX, FNMUL, FDIV | 34 | 138 | 31,824 |
| FMADD, FMSUB, FNMADD, FNMSUB, FMLA, FMLS | 94 | 315 | 117,996 |
| FRECPS, FRSQRTS | 27 | 102 | 43,309 |
| FCMLA, including indexed pairs | 97 | 357 | 120,337 |
| FCADD | 17 | 96 | 24,492 |
| FSQRT | 7 | 27 | 2,445 |
| Total | 312 | 1,158 | 361,523 |

In two-gear mode, 245 variants now run in Heavy instead of Lite.
Every retained row kept its exact input fingerprint, failing case numbers,
execution tier and register differences. Half-precision FRINT
operations remain outside this update.

### BF16 accumulation, complex multiply-add and FP16 min/max ([#1018](https://github.com/ModAVD/ModAVD/issues/1018))

The baseline is `8e8d19d`. The three modes ran the same fixed inputs (seed 54017)
against native ARM and QEMU references from [run 52443114484](https://github.com/ModAVD/ModAVDDigitalis/actions/runs/52443114484).
Each removed instruction/mode row matched both references on every input.

| Instruction | Rows removed | Wrong observations resolved |
|---|---:|---:|
| BFDOT | 492 | 270,954 |
| BFMMLA | 429 | 227,835 |
| BFMLALB and BFMLALT | 108 | 46,655 |
| Single- and double-precision FCMLA | 210 | 60,978 |
| Half-precision FMAXNM, FMINNM and their pairwise and reduction forms | 146 | 25,822 |
| Total | 1,385 | 632,244 |

The interpreter also stopped raising spurious FPSR flags for discarded lanes
of double-precision FCADD. All nine rows remain. Of the original 1,777 wrong
observations, 64 now match and 17 still differ in fewer fields or flag bits.
The manifests retain all 1,713 remaining discrepancies, including unchanged
register differences. The lite and two-gear results did not change.
Half-precision FCMLA remains outside this update.

### ARM64 conversion fixes ([#1018](https://github.com/ModAVD/ModAVD/issues/1018))

The fixed inputs for every removed row matched the native ARM and QEMU
answers from [run 52443114484](https://github.com/ModAVD/ModAVDDigitalis/actions/runs/52443114484).
The baseline is `8e8d19d`. All three execution modes used seed 54017.

| Conversion | Instruction/mode rows removed | Wrong observations resolved |
|---|---:|---:|
| FCVT, FCVTN and FCVTN2 to half precision | 519 | 80,262 |
| SCVTF and UCVTF to half precision | 57 | 5,079 |
| BFCVT, BFCVTN and BFCVTN2 to BF16 | 609 | 133,135 |
| FCVTAS and FCVTAU to general registers | 327 | 29,090 |
| Total | 1,512 | 247,566 |

Each retained row has the same input fingerprint, execution tier, failing
cases and register differences as before. FCVTAS and FCVTAU with a SIMD
destination remain outside this update.

### ARM64 SIMD fixes ([#1018](https://github.com/ModAVD/ModAVD/issues/1018))

The three execution modes were checked locally against the fixed native ARM
and QEMU references from [run 52443114484](https://github.com/ModAVD/ModAVDDigitalis/actions/runs/52443114484).
The following removals are relative to `aff3466`. Every removed row now
matches both references on every fixed input. All retained rows keep their
original input fingerprints, execution tiers, case numbers and register differences.

| Instruction | Variant/mode rows removed | Wrong observations resolved |
|---|---:|---:|
| FMOV between H and W/X | 8 | 1,218 |
| SQRDMLAH | 79 | 1,609 |
| SQRDMLSH | 116 | 1,711 |
| FRSQRTS | 177 | 72,448 |
| FRECPE | 465 | 22,749 |
| FRSQRTE | 222 | 10,314 |
| Total | 1,067 | 110,049 |

Four interpreter-only FMOV encodings (`1ee60020`, `1ee70020`, `9ee60020`,
`9ee70020`) also stopped raising SIGILL. Their value checks now pass.
They are removed separately from [known-sigill.txt](../known-sigill.txt)
and excluded from the counts above. Earlier transition tables describe
the measurements at their respective revisions.

### ARM64 comparisons and FJCVTZS ([#1018](https://github.com/ModAVD/ModAVD/issues/1018))

All three modes were tested against `8e8d19d` with seed 54017. The candidate
used the same native ARM observations from [run 52443114484](https://github.com/ModAVD/ModAVDDigitalis/actions/runs/52443114484).
Regenerating the probes with the candidate's tier inventory changed the
layout of 24 ELF files. Their 522,973 inputs were byte-identical to the
originals. Rerunning QEMU 11.1.4 produced the same answers on all 17 shards.

| Instruction | Variant/mode rows removed | Wrong observations resolved |
|---|---:|---:|
| Half-precision FCMP, FCMPE, FCCMP and FCCMPE | 138 | 1,017 |
| Half-precision FCMEQ, FCMGE, FCMGT, FCMLE and FCMLT | 201 | 6,748 |
| FJCVTZS | 6 | 594 |
| Total | 345 | 8,359 |

All fixed inputs for the removed rows matched both references. In Lite
mode, 38 vector comparisons against zero now complete in Lite without
calling the interpreter. Three scalar comparisons now run in Heavy in
two-gear mode. Every retained row kept its input fingerprint, execution
tier, case numbers and register differences.

### Follow-up sampling and receipt format

The FCVT narrowing tests for binary64 to binary32, binary64 to binary16,
and binary32 to binary16 append both signs of values just above unit
magnitude (not exactly representable in the narrower type) under all four
FPCR rounding modes, after the historical fixed inputs and before the
seed-dependent tail. The fixed registry still requires every case's
exact normalized input fingerprint, tier, expected bytes, and observed
bytes, not just its error feature.

CI's `insn-coverage` artifact includes `severity-default-fz.jsonl` with
the actual source operand bits and FPCR for each genuine value error at
default and FZ-only settings. The Markdown preview places the default
index ahead of the FZ index; the full artifact is never truncated.
The `results/fp-known-reference-sources.tsv` ranges identify every
registered case by variant and mode, its independent reference source,
and whether the full fixed registry matched in that run. Native+QEMU and
QEMU-only references are distinguished, and an unavailable or different
reference is not a value pass.

### Narrowing comparison (#61)

[Run 52381770028](https://github.com/ModAVD/ModAVDDigitalis/actions/runs/52381770028)
at `1b8627b2` measured 55 narrowing variants with eight new fixed
inputs each in all three modes (1,320 comparisons). Native ARM and
QEMU agreed for every added case. The three conversion candidate
registries preserve all 167,391 previously recorded wrong inputs,
including their tier and expected/actual bytes. All 2,518 unchanged
variant/mode rows keep their exact input fingerprints.

| Mode | New comparisons | New wrong numerical values | NaN representation only | Flags only |
|---|---:|---:|---:|---:|
| Interpreter | 440 | 40 | 0 | 120 |
| Lite or interpreter | 440 | 40 | 0 | 0 |
| Two-gear | 440 | 40 | 0 | 0 |

All 240 new wrong observations are on the newly appended inputs in
[60 variant/mode rows](transition-fp-narrowing.tsv). For 19 S-to-H
variants and one D-to-H variant, positive round-toward-positive and
negative round-toward-negative inputs return a result one half-precision
ULP toward zero from the reference: expected `0x3c01` or `0xbc01`,
actual `0x3c00` or `0xbc00`. In the interpreter those 40 numerical
differences also miss the inexact flag (IXC), and the other 120 wrong
observations miss IXC alone. All 840 new D-to-S comparisons match.

The transition table records each added case set and the old and new
fingerprints independently from the #41 historical sweep. The CI
comparison reconstructs the old fingerprint from the current real
case IDs and input bytes, while the registry still checks the complete
new tier/byte fingerprint. No change to a previously recorded value
is granted by the transition. These observations are not new passes.

### Scalar FADDP in two-gear mode (#30)

[The reference run](https://github.com/ModAVD/ModAVDDigitalis/actions/runs/52272830968) and [the first run with the scalar FADDP fix](https://github.com/ModAVD/ModAVDDigitalis/actions/runs/52289793169) used the same 697 fixed inputs for each of 72 scalar FADDP encodings. All 50,184 inputs ran in the heavy tier. The probe files and input manifest were identical. Native ARM and QEMU agreed on every reference result in both runs.

The previous code added unused lanes and could set FPSR bits for overflow (OFC) or inexact results (IXC). Evaluating just the selected pair eliminated 9,066 discrepancies. Another 2,835 inputs lost only incorrect FPSR bits and still have discrepancies. No previously correct input became incorrect. All other register differences were identical. [The audit by encoding](transition-30.tsv) records each changed case, the cleared bits and both fingerprints of the failing inputs.

The 72 encodings now have 14,545 wrong observations, down from 23,611. The full fixed corpus has 930,251 mismatches and 4,481,980 matches. The number of two-gear flag-only discrepancies at default FPCR fell from 10,581 to 9,890. All other counts in the previous table below stayed the same. Only `fp-scalar-simd--two-gear.json` changed. Its SHA-256 is `ec298c7b04d914ce7bd493c60cceacffa8f86b2095041542eeb0662bbd415d22`.

### Previous audited transition after #41

These are **wrong bitwise observations**, not independent product bugs or passing tests. [Run 52252739184](https://github.com/ModAVD/ModAVDDigitalis/actions/runs/52252739184) at `9a049eb9`, based on `00371f26` following #26, measured 5,412,231 comparable fixed observations: 939,317 mismatched and 4,472,914 matched. All 919,285 prior mismatches retained their case, tier and register deltas; the 20,032 additions belong exclusively to appended single-source inputs in 2,116 key/mode rows. Nine of fifteen manifests changed. [The per-key audit](transition-41.tsv) lists every added case range and each before/after fingerprint. Applying the new baseline does not change the result of any historical input. The table below records that run. The original category table follows under the historical heading.

| Mode | Default different value | Default NaN representation (with or without wrong flags) | Default flags only | FZ-only different value |
|---|---:|---:|---:|---:|
| Interpreter | 80 | 485 | 31,498 | 87 |
| Lite or interpreter | 123 | 4,181 | 12,019 | 45 |
| Two-gear | 123 | 8,007 | 10,581 | 45 |

Of the two-gear default numerical differences, 99 were on old inputs and 24 on new ones. In `9ee70020` case 25 (`fmov h0,x1`), expected V0 is `ffff0000000000000000000000000000` but actual is `ffffffffffffff7f0000000000000000` (little-endian bytes). The GPR bit transfer must clear the upper bits: guessing a float width from those bits incorrectly labels it a harmless NaN representation. The other 24 are new inputs of the same four FMOV encodings. These payload distinctions are for diagnosis, not a relaxation of the gate. There were 34 exact guest SIGILL variant/mode observations, all with at least one required bit absent in guest HWCAP; guest cpuinfo had no AArch64 Features line, so its claim is unknown. The primary Linux HWCAP definitions and QEMU 11.1.4 decoder/feature checks determine required bits.

### Historical first full run (#41)

These are **wrong numerical results**, not passing tests. The 15 JSON files were reviewed against [the first full reference and result run](https://github.com/ModAVD/ModAVDDigitalis/actions/runs/52195561170) at `85a54e2`. All five independent references used native AArch64 and the pinned QEMU 11.1.4. Every numerical discrepancy below has both references, plus an actual per-input Digitalis execution-tier receipt. One row is one test variant in one mode, not a distinct architecture bug. The interpreter, lite, and two-gear columns below count wrong input observations, not affected users.

| Category | Interpreter | Lite or interpreter | Two-gear |
| --- | ---: | ---: | ---: |
| Arithmetic | 18,146 | 131,564 | 131,564 |
| Compare / select | 24,140 | 24,140 | 24,140 |
| Convert / move | 71,994 | 40,633 | 35,957 |
| Fused | 4,041 | 78,536 | 161,672 |
| Scalar Advanced SIMD FP | 50,645 | 52,589 | 69,524 |

Across 4,060 test variants and three modes: 5,250,329 actual numerical observations, 919,285 wrong observations affecting 9,193 variant/mode rows. Thirty-four other variant/mode results were confirmed guest SIGILL and are **not numerical passes**. For 31 of those, both native ARM and QEMU supported the instruction; for three, only QEMU 11.1.4 did. No timeout or missing tier receipt is registered as a numerical discrepancy.

Examples (seed `54017`):

- `1f40050a` FMADD D10,D8,D0,D1, interpreter, input 166: FPSR `0x18` expected, `0x10` actual (missing UFC).
- `1e200952` FMUL S18,S10,S0, input 5: FPSR `0x80` expected, `0` actual in lite and heavy. At input 215 the interpreter sets an extra IXC (`0x08` expected, `0x18` actual).
- `1e244020` FRINTN S0,S1, interpreter, input 16: expected S0 `0x7fc00000`, actual `0x7fc00001`. Upper 96 bits were zero on both sides.
- `1e224820` FMAX S0,S1,S2 reached heavy directly on 473 formal inputs and heavy then interpreter on 224; the gate separately requires real quiet- and signaling-NaN side exits. Not every path gave the correct number or FPSR.

For an exact fixture, look up its key in `rows` in `<category>--<mode>.json`. Each row stores a digest of case numbers and normalized inputs plus an index into `patterns`; each group there specifies the observed tier, an index into `diffs` (field, expected LE bytes, actual LE bytes) and an index into `indices` (inclusive input-case ranges). Only an exact match is an existing known error. A new difference, altered tier/value/input, disappearance or unexpected improvement fails the check. The CI shard prints its replay command with `--only <key>`; use its `reference/manifest.json`, inventory and runner together. Future results must not automatically replace these tables or silently mask new faults.

## AdvSIMD vector registries

The 36 "vector-NN--MODE.json" files record the dual-reference fixed-seed matrix in the same schema; see [Advanced SIMD oracle](../vector.md#first-complete-fixed-seed-matrix-2026-12-28) for precise receipt counts and pending cases, and [the update after #30](../vector.md#vector-faddp-2s-after-30). Only the indexed "rows" register particular errors. The source artifact's compression dictionaries may contain unreferenced entries after the one-reference-only rows are removed; these confer no accepted error. Newly observed errors must remain exact and separately reviewed.

### Vector default-FPCR fixed-input extension

The exact vector candidate registries from [run 52369048206](https://github.com/ModAVD/ModAVDDigitalis/actions/runs/52369048206), head 607dc341 and baseline e01b60ea after the FADDP fix, contain all 20,702 previously registered vector variant/mode rows. Native ARM and QEMU each passed all twelve reference shards and every value row has matching independent references. Independent table comparison reproduced every prior error's old case index, execution tier, differing field and expected/actual bytes. All 8,395 changed rows append only newly measured wrong fixed default-FPCR cases (922,605 additional wrong bitwise observations); 12,307 prior rows and their fingerprints are unchanged. No prior difference vanished, no old input gained a new error, and there are no new variant/mode keys. The complete [transition audit](transition-vector-default.tsv) names every newly failing case range with its old/new fingerprint; a subsequent CI run recomputes the original digest from the historical inputs. The prior 690 precise guest SIGILL outcomes remain separate from value comparisons.

Together these registries record 2,440,503 wrong observations out of 17,278,440 comparable inputs: 1,517,898 prior wrong values plus 922,605 newly measured wrong default-FPCR results. They are **not passes**. 77,693 of the added discrepancies are genuine numerical differences in the severity classification. See [the detailed vector matrix](../vector.md#default-fpcr-extension-measured-vector-matrix) for the per-mode counts and real timing. The original run deliberately failed on the newly unregistered cases; registration retains them exactly, without weakening any comparison or accepting a missing reference.

### Rounding-boundary follow-up

The fixed inputs are ordered as the historical #41/#59 prefix, then #61's scalar narrowing additions (`narrow_fixed_start`), then the new finite rounding boundaries (`rounding_fixed_start`), with the seed-dependent tail last. `transition-41.tsv` / `transition-vector-default.tsv`, `transition-fp-narrowing.tsv`, and the separately loaded `transition-fp-rounding.tsv` are never merged into one audit. A stage is checked on its own input prefix (excluding later appends), and the combined value/tier registry still requires exact agreement. The rounding transition table gains rows only after independently measured ARM/QEMU values agree and the translated result differs; no values are registered in advance.

#### Measured finite rounding-boundary extension

[Run 52419997672](https://github.com/ModAVD/ModAVDDigitalis/actions/runs/52419997672), head `93c278aeb7a0c0576b1732c497ceea4f72119d30`, baseline `25110a12`: all 17 native ARM and 17 QEMU FP/vector reference jobs passed. The 45 affected guest shards deliberately failed on the newly unregistered inputs (the remaining six FP/vector shards passed). Comparing the 51 exact candidate tables independently against the prior registries retained all 29,895 prior rows: 25,886 unchanged and 4,009 append-only, with no new variant/mode key and no change/disappearance of an old case, actual tier, differing field, expected byte or observed byte. The 45 candidates are retained verbatim; [transition-fp-rounding.tsv](transition-fp-rounding.tsv) records the exact added ranges and original/new input fingerprints for the next CI to verify. All additions use matching independent ARM/QEMU values. No historical transition table is modified.

| Mode | Rows with additions | New wrong fixed inputs | Genuine value differences | NaN only | NaN + flags | Flags only |
|---|---:|---:|---:|---:|---:|---:|
| Interpreter | 1,547 | 23,782 | 120 | 0 | 0 | 23,662 |
| Lite or interpreter | 1,231 | 19,051 | 4 | 0 | 0 | 19,047 |
| Two-gear | 1,231 | 18,955 | 4 | 0 | 0 | 18,951 |
| Total | 4,009 | 61,788 | 128 | 0 | 0 | 61,660 |

The 33,592 additional vector errors are flags only. The 128 real numerical differences are ordinary scalar FCVT narrowing, summarized below; each class includes both signs, with a positive measured example. All FPCRs are zero. Above/below refers to magnitude by one representable source ULP; the displayed expected and actual output are the low FP16 destination bits, while the exact manifests retain the entire register bytes.

| Narrowing and rounding input | Interpreter / lite / two-gear | Encoding | Input bits | Expected → actual |
|---|---:|---|---|---|
| S→H, even lower significand, above tie | 38 / 0 / 0 | `1e23c000` | `3f801001` | `3c01` → `3c00` |
| S→H, odd lower significand, exact tie | 38 / 0 / 0 | `1e23c000` | `3f803000` | `3c02` → `3c01` |
| S→H, odd lower significand, above tie | 38 / 0 / 0 | `1e23c000` | `3f803001` | `3c02` → `3c01` |
| D→H, even lower significand, above tie | 2 / 2 / 2 | `1e63c020` | `3ff0020000000001` | `3c01` → `3c00` |
| D→H, odd lower significand, exact tie | 2 / 0 / 0 | `1e63c020` | `3ff0060000000000` | `3c02` → `3c01` |
| D→H, odd lower significand, above tie | 2 / 0 / 0 | `1e63c020` | `3ff0060000000001` | `3c02` → `3c01` |
| D→H, odd lower significand, below tie | 0 / 2 / 2 | `1e63c020` | `3ff005ffffffffff` | `3c01` → `3c02` |

The added FRINTA/FRINTN (158/68 variants per mode), FCVTAS/AU (158/115), FCVTNS/NU (163/74) probes constitute 39,744 dual-reference comparisons across all three modes. Every variant received eighteen new finite inputs (both signs of 0.5, 1.5, 2.5 and their immediate source neighbors). None was missing and no numerical error was observed on those new inputs; these measurements do not show away-vs-even tie confusion. This is not a claim that all flags agree. The measured run uses fixed seed 54017; weekly-tail FPCR balancing is covered by the quick protocol, not a claim of a completed weekly matrix.
