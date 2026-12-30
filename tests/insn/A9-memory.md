# A9: independent memory measurement

Baseline: source-tree main `8db2eb6`. The table reconciles the 785 **raw encodings** left by [A3 run 52261336787](https://github.com/ModAVD/ModAVDDigitalis/actions/runs/52261336787); these are historical, not observations about the current translator.

| A3 reference / Digitalis result | Raw words | Scheduled here |
|---|---:|---:|
| Native and QEMU both SIGILL, guest returned bytes | 371 | 17 SIMD LDAPUR/STLUR |
| Native and QEMU both SIGILL, guest terminal SIGSEGV without full bytes | 28 | 28 SIMD LDAPUR/STLUR |
| Both independent results available; requested tier not proved | 228 | 228 register-indexed loads/stores |
| Native value, QEMU SIGILL; guest matched native | 124 | 0 |
| QEMU value, native SIGILL, guest differs | 13 | 0 |
| QEMU value, native feature gap/SIGILL, guest terminal SIGSEGV | 9 | 0 |
| QEMU value, native feature gap/SIGILL, guest differs | 12 | 0 |
| **Total** | **785** | **273** |

The 228 (196 corpus, 32 synthetic) all lacked two-gear evidence. The 45 offset rows are corpus words. The 512 other encodings are still in `memory-pending.tsv`: the remaining 354 historical dual-SIGILL / guest-value words are not newly registered in this PR. No changed, missing, or additional result is accepted on the strength of the old run. Single-reference feature gaps are not dual-reference passes.

**How to review.** `memory-a9.tsv` keeps each exact former pending word, provenance and cohort. The dispatched guest entry branches backwards to two state-neutral translated instructions immediately before the exact original indexed word, fitting the previously allocated 16-byte slot. Warming is finite and fixed across these inputs; it is not retried until success. Unrelated addresses, the record layout, and bounds on the owned arena stay unchanged. Catalogue tier support and installed translations alone do not prove execution. The raw per-input mailbox is cleared after warming and immediately before each formal request. Interpret-only requires I; lite requires L; two-gear requires H. Lowercase h/l are measured interpreter side exits, not direct coverage. Tests use exact native/QEMU bytes and every register, flag, and arena/canary byte used by the existing comparator.

The old receipt says **which gate failed**, not why. Inspect the guest JSON fields `a9_warm_count`, `a9_tier_support`, `a9_regions`, and `memory_index_witness` together: a too-short map, null allocation, absent publication after fixed warm-up, or an exact-PC interpreter side exit are distinct observations. None proves an instruction always interprets. Preserve missing/ambiguous evidence as a failure. The default minimum region size on this baseline is one instruction; do not infer an old promotion threshold solely from the old failure.

**Capabilities and offsets.** The 45 raw words are SIMD/FP RCpc3 encodings; do not conflate them with the scalar RCpc2 examples in #75. Recheck all 28 prior terminal outcomes on the current guest. For an unexpected return, the guest JSON retains the first formal input SHA-256, full returned bytes and their SHA-256; a signal without the expected target/exit is not an equivalent result. The ordinary A9 coverage section of `coverage.md` classifies actual guest auxv separately as base, advertised, not advertised, or unknown. Missing auxv is not a zero and feature advertisement is never used to excuse a value/path mismatch.

## First approved run, 52516199862 (64b72af0)

All 228 indexed words had equal complete native/QEMU/guest numerical results in all three modes. Their interpreter and lite receipts passed. Their two-gear receipts are uniformly `H?LLLL`: the first input entered heavy, the second entered both heavy and lite, and the final four entered lite. Every recorded region history is published lite -> published heavy -> published lite (all 16 bytes, all covering the tested instruction); every decode receipt said both tiers support the word and every warm count was 13,312. These observations exclude a region that was too short to publish, an unsuccessful allocation on initial promotion, no warm-up, or an unsupported heavy instruction. The cause is the entry check of the optimizer. To avoid clearing the top byte on every access, a region compares its address registers with 2^48 once, and a 64-bit index (options 3 and 7) is one of them; a 32-bit index is not. The odd inputs set that index to -3. The failed check drops the region, so the word runs in lite until it is hot again, and the next optimized region clears the top byte instead of checking. This is by design and happens once per instruction. The byte results are correct; this is a fixture issue, not a new known numerical error.

## Third-round correction

The isolated-input experiment in the second draft is superseded, before full approval. Each selected word uses one process: warm once with the first original input, compare every even-indexed input in heavy, then warm once with the second original input, and finally compare every original input in heavy. The snapshots before and after each phase must show the precise expected two published regions / four published regions respectively, covering the whole target, and no extra publications. Every actual path must be H; preliminary as well as final full-record bytes must equal the two independent references. The compact phase receipts preserve exact indices, warm counts, region history, direct witnesses and whole-result hashes. No retry or accepted side exit.

The 228 original words have 212 option-3 and 16 option-7 independent index operands. None has the zero index or an index/base alias. This batch's specific region expectations are not a wildcard for any other fixture form. Existing non-A9 cases retain their own normal tests.

This uses 26,624 warm iterations per selected word across two phases and at most two bounded publication waits (three seconds each), even if evidence is missing: at most 1,368 seconds (22.8 minutes) of evidence waiting for the entire 228-word cohort versus the former per-case waits. The initial matrix was 688.6 seconds in total, mostly waiting for the failed post-measure evidence. Actual third-round run time still needs CI confirmation. The translation itself is unchanged; the runtime only gets a function that clears the record of failed checks for its own unit tests. `Arm64ExecuteGuest.OptimizedCodeMeetsNegativeIndex` tests the same transition directly in the host tests.

Both reference jobs supplied exact target SIGILL exits for all 45 offset rows. The guest returned a complete record for 17 of them in all three modes (51 observations); those are frozen as exact first-input and full-return SHA-256 values in `memory-a9-known-returns.tsv`. An unexpected success, missing return, changed bytes, or lost independent SIGILL receipt fails. Each of these words runs in a process of its own: it is decoded as a load from an address that has nothing to do with its operands, and what is there may depend on the words before it (5d1eda30 read zeros in one run and the rest of an earlier input in the next). The other 28 ended without complete values; retain their original pending rows, not a fault-only exception. The 354 other historical dual-reference differences remain pending and are not claimed covered. There are now 245 rows in the active cohort, and 540 original raw words still pending. The 45-row historical roster stays intact so these counts do not confuse omitted faults with measured values. No additional unverified cases or product changes.

Later change: the 28 SIGSEGV words and the 354 other historical words are now scheduled or explained. `memory-known-outcomes.tsv` lists the exact outcomes; see `Undeclared extensions that run instead of raising SIGILL` in README.md.

No performance result is implied. Local execution is not required: hosted quick checks exercise witness and exact registry rejection. The next approved run is still required; no third-round measurement is claimed yet.
