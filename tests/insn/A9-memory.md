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

No performance result is implied. Local execution is not required: hosted quick checks exercise witness and capability rejection. The approved full run is required for actual native, QEMU and all three Digitalis observations and any subsequent exact reviewed registration.
