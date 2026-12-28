# Known scalar FP discrepancies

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

The 36 "vector-NN--MODE.json" files record the dual-reference fixed-seed matrix in the same schema; see [Advanced SIMD oracle](../vector.md#first-complete-fixed-seed-matrix-2026-12-28) for precise receipt counts and pending cases. Only the indexed "rows" register particular errors. The source artifact's compression dictionaries may contain unreferenced entries after the one-reference-only rows are removed; these confer no accepted error. Newly observed errors must remain exact and separately reviewed.
