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
