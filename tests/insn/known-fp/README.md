# Known scalar FP discrepancies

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

#### Integer and double-rounding follow-up boundary

The next append starts at `double_fixed_start` and retains every previous fixed byte. Its future measured transition is `transition-fp-double-rounding.tsv`; the independent stage audit checks each earlier stage on its own prefix before this append. The ordinary finite arithmetic hypotheses are descriptive receipts from actual independent reference/guest outputs, not accepted values or a translated implementation diagnosis. The new registry contains no predicted or unmeasured errors.

#### Measured integer and double-rounding boundaries

[Run 52445003070](https://github.com/ModAVD/ModAVDDigitalis/actions/runs/52445003070), head `2a89664191c2cf7cbea64eee2ed2f810bbae0eea`, actual CI merge base `aff3466642a569eb263a30ecfa0e01e88604367a`: all 17 native ARM and 17 QEMU FP/vector references passed. The fixed-seed extension contains 2,317 variant rows and 31,767 additional inputs per mode (95,301 independent numerical observations in total); these include plain and chained fixtures. Of 51 retrieved FP/vector candidate registries, 46 differ and are copied verbatim. Independent comparison of all 29,895 historical registered rows retained 27,914 unchanged and 1,981 append-only, with zero new keys, vanished errors, historical case/tier/field/expected/actual changes or audit exceptions. All 1,981 failed variant/mode results contain only `new-input errors`, and every addition is within `double_fixed_start` with matching native ARM/QEMU results. The older transition tables remain byte-for-byte identical; [the new transition](transition-fp-double-rounding.tsv) records exact case ranges and earlier/later fingerprints.

| Mode | Variants / added fixed inputs | Rows with additions | New wrong fixed inputs | Genuine value differences | NaN only | NaN + flags | Flags only |
|---|---:|---:|---:|---:|---:|---:|---:|
| Interpreter | 2,317 / 31,767 | 809 | 12,777 | 2,218 | 0 | 0 | 10,559 |
| Lite or interpreter | 2,317 / 31,767 | 707 | 6,236 | 856 | 0 | 0 | 5,380 |
| Two-gear | 2,317 / 31,767 | 465 | 5,853 | 647 | 0 | 0 | 5,206 |
| Total | 6,951 / 95,301 | 1,981 | 24,866 | 3,721 | 0 | 0 | 21,145 |

70,435 new observations match the complete reference result; every mismatch, including flags-only differences, remains an exact wrong observation, not a pass. Numerical cases include wrong values with or without flag differences. All of these appended cases use FPCR=0. The mode rows count input states; the following diagnostic counts instead count distinguishable **lanes** and must not be added to the wrong-input count. A match to a staged mathematical candidate means the measured result is **consistent with that algorithm's result**, not that the implementation route has been established. The dual-reference full-state comparison remains unchanged.

**FP16 fused operations.** All of the distinguishable `via-FP32` lanes for these seven operations in lite/two-gear equal the result of rounding the exact fused value to FP32 and then to FP16; the same candidates in interpreter mode equal the direct result. The counts below are per mode (direct or matching that alternative, respectively).

| Instruction | Interpreter: direct | Lite: consistent with FP32 then FP16 | Two-gear: consistent with FP32 then FP16 |
|---|---:|---:|---:|
| FMLA | 246 | 246 | 246 |
| FMLS | 186 | 186 | 186 |
| FMADD | 1 | 1 | 1 |
| FMSUB | 1 | 1 | 1 |
| FNMADD | 2 | 2 | 2 |
| FNMSUB | 2 | 2 | 2 |
| FCMLA | 360 | 360 | 360 |
| Total | 798 | 798 | 798 |

Measured example: `1fc20c20`, `fmadd h0,h1,h2,h3`, input case 731, FPCR=0, H1=`3e00`, H2=`3c01`, H3=`8001`; native/QEMU H0=`3e01`, two-gear actual heavy H0=`3e02` (the FP32-then-FP16 candidate). These are full actual register receipts, not predicted failures.

**Integer conversion.** Each mode has 36 SCVTF and 18 UCVTF distinguishable half-precision lanes consistent with the FP32-then-FP16 result. Those matches are in `#fbits` forms. Unscaled integers within the finite FP16 range are exactly representable in FP32, so that comparison cannot exhibit this particular intermediate-rounding effect. Other observed integer conversion differences do not thereby demonstrate double rounding. Of the 180 distinguishable `via-FP64` conversion lanes per mode (120 SCVTF, 60 UCVTF, integer-to-single), all match the direct result, not the staged candidate. For the measured fixed-point example `1ec28020` `scvtf h0,w1,#32`, interpreter case 179, W1=`02004001`, expected H0=`2001`, actual `2000`, consistent with the FP32 intermediary candidate.

**Rounded-product hypotheses.** The independent reference remains fused. In interpreter mode, the measured lanes consistent with a separately rounded product are FMLA 310/3,269, FMADD 1/634, FNMADD 3/608 and FRECPS 49/1,683; another 49 FRECPS lanes match neither candidate, and 1,585 match the direct value. FCMLA also has 1,289/3,633 such lanes in interpreter and 973/3,633 in each of lite/two-gear. The remaining FCMLA lanes match the direct result. These are distinct from the separate FP32-to-FP16 fused-value candidates above. Other interpreter FMLA/FMLS/FMADD/FMSUB/FNMADD/FNMSUB numerical differences on new inputs are separately registered rather than automatically attributed to either hypothesis.

**Repeated and negative findings.** Ordinary FP16 arithmetic in interpreter mode again gives numerical differences consistent with the previously observed truncation pattern; the actual state, including flags, is registered. Plain UCVTF `.2s` and `.4s` produce 39 and 170 wrong numerical input states, respectively, solely in the lite mode; a further 11 UCVTF `.8h` ordinary wrong numerical inputs in each mode are not a distinguishable FP32 intermediary claim. Scalar FCVT D→H has 4/8 distinguishable lanes matching the FP32-then-FP16 algorithm in interpreter mode and 8/8 in both lite and two-gear. The S→H interpreter results also include 76/152 matches to the explicitly hypothetical p16 intermediate precision; this is not evidence that such a format exists in the implementation. For the D→S hypothetical p40 candidate, 272/272 lanes per mode match the direct result.

No staged-match observation was found on the distinguishable FCVTN/FCVTN2 inputs (6,352 direct lanes per mode across the hypothetical p16/p40 candidates), BFCVT/BFCVTN/BFCVTN2 (5,648 direct lanes per mode against the FP16 candidate), or FRSQRTS (520 direct **rounded-product** comparison lanes per mode across scalar/vector; ordinary FP16 numerical discrepancies still exist). FRECPS and FRSQRTS in that first run did not compare wider-rounded fused-value candidates, so these results cannot exclude FP32-then-FP16 or FP64-then-FP32 rounding; the second-round append adds that distinct hypothesis and awaits actual measurement. For FADD, FSUB, FMUL, FDIV, FSQRT (and FMULX), the finite input construction did **not** yield distinguishable direct-vs-FP32-staged values; the actual ordinary boundary tests and wrong results remain, but this is not proof of correct rounding or proof against all double rounding. These measurements do not establish correctness for unexercised input spaces.

The branch-direction summary has no unproved search miss: the 1,116 bidirectional and 180 unconditional AL/NV mode receipts are distinct from the 144 architecturally excluded-direction receipts (72 ANDS/BICS C/V, 60 ANDS #1 N, 12 ADDS #1 C/Z). Three previous unmeasured topology modes remain separate. First full CI returned 46 FP/vector failures and two aggregate failures by design while new errors were unregistered, with 194 successes and two conditionally skipped jobs; another full CI approval is required after exact registration. Weekly random-tail FPCR balancing is a fixture requirement checked by the quick protocol; this fixed matrix is not a weekly execution claim.


#### Supplemental A8 input construction (measurement pending)

The exact first-round registration was remeasured on head 6aabc6d488aa1e933d8d4cd6dd179226132d9109 in [run 52456991329](https://github.com/ModAVD/ModAVDDigitalis/actions/runs/52456991329): 242 successful jobs, two condition skips, all-checks green; all 51 final candidate tables match the independently audited first run and the summary has zero errors or transition drift. The 24,866 recorded input states and their order remain unchanged.

The supplemental finite witnesses are appended at the new sub-boundary `double_refinement_fixed_start` (within `double_fixed_start`). The previous A8 table is independently audited on its exact prefix while the combined exact registry still compares **all** inputs. After actual new independent measurement, the combined fourth transition is regenerated against main, not against an unreviewed output. The new per-mode diagnostic table counts the supplemental probes separately. FRECPS and FRSQRTS distinguish a wider-rounded fused result from a separately destination-rounded product, including both source-sign relations and result midpoint parities/sides. The H and S FMA-family witnesses add both parity/sign sides where distinguishable; no wider binary64-intermediate hypothesis is claimed for D. Integer-to-half boundaries include the overflow thresholds and subnormal midpoints if the integer width and scaling permit their exact source integers. A conflicting pair of physically aliased operands cannot be represented; only real equal-source alternatives are included for those cases. A mathematical candidate with no distinguishable input is not evidence that the actual instruction rounds correctly. No new wrong value or implementation cause is claimed here pending the next full comparison.
