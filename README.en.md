# ModAVDDigitalis

[简体中文](README.md)

The [Digitalis](https://github.com/DigitalisX64) ARM64 translator as used by ModAVD. It runs arm64-only apps on x86_64 Android 17. This repository holds the build, our patches and the pinned upstream versions. It does not copy the upstream sources.

The ModAVD package for Windows includes this component, and Google Play instances of the new engine use it by default.

## What is in here

| File | Purpose |
|---|---|
| `upstream.json` | The pinned commits of the upstream packaging tools and translator |
| [`patches/`](patches/README.md) | Patches for the translator and `native_bridge_support`, numbered separately in each directory. The index describes each patch |
| `SHA256SUMS` | The hash of every file under `system/` in the component. A build must match them |
| `VERSION`, `changelog.d/` | The component version and release notes |
| [`bench/`](bench/README.en.md) | Tools that measure translation speed and check floating-point results. Not part of the component |

## Changing a patch or the upstream version

1. Change `patches/` or `upstream.json` and open a PR. When you add or remove a patch, update [`patches/README.md`](patches/README.md) too.
2. The quick checks start on their own. Building the component and running all the tests waits until an organization member approves `full-ci` on the run page, once for every push. The checks then build the new component, run the tests and fail when comparing the result with `SHA256SUMS`. The `modavd-digitalis-unpinned` artifact already holds the component, so it can be tried on a device right away.
3. Take the new list from the same run's `built-SHA256SUMS` artifact, replace the one in the repository and push again. The build must now match the new list. This run and the device test can go on at the same time: if the `SHA256SUMS` in the ZIP that was tried is the same as the new list in the repository, it is the same component. The ZIPs themselves may differ, because they contain the build date.

When several PRs change `patches/` or `upstream.json`, the one merged later has to repeat this:

1. Bring in the latest main. If `SHA256SUMS` conflicts, take main's copy as it is for now.
2. If the numbers of your new patches clash with main, give yours the next numbers and update `patches/README.md`.
3. Push, take `built-SHA256SUMS` from the new run, replace the file and push again. Two lists cannot be combined by hand.

Please send general fixes upstream as well. Once upstream has a fix, it is removed here.

## Releasing

The maintainer releases. Update `VERSION`, merge, then push a `vX.Y.Z` tag on that commit of main. CI builds again, runs the tests, checks the hashes and publishes. Something added or removed raises the second number; fixes and changes alone raise the third. A pushed tag cannot be changed or deleted, so first make sure that every new file in `changelog.d/` has exactly two lines.

## The component

`modavd-digitalis-<version>.zip` in a Release unpacks to the contents of `sdk\emulator\engine-next\digitalis\` in the ModAVD package. At boot the manager checks every file against `SHA256SUMS`, then uses the package manifest to confirm that this `SHA256SUMS` is the one that came with the package. A new component version needs no change in the manager.

To use a component you built yourself:

1. Shut down the instance and replace the contents of `sdk\emulator\engine-next\digitalis\` with those of the ZIP.
2. Choose Digitalis under "ARM64 translator" in the instance settings, or run `modavd set <index> --next-translator digitalis`. On automatic, the manager only uses the version from the package and otherwise falls back to Google's translator.
3. Cold boot. If the instance already has an older version, the first cold boot still uses it and the second one switches to the new version.

In the ZIP's `MANIFEST.txt`, `modavd-version` comes from the repository's `VERSION` file and `modavd-patch-count` counts the patches at packaging time. Compare `SHA256SUMS` to tell builds of the same version apart.

## Troubleshooting logs

If an app stalls at startup or an instruction fails to translate, you can temporarily enable detailed logs on an instance using Digitalis. In an Android shell with permission to set system properties, run `getprop | grep -F 'berberis.flags]'` and note the original value of `berberis.flags`. Use the value of `ro.berberis.flags` only if the list has no entry for `berberis.flags`.

Append `runtime-diagnostics` to the existing comma-separated list and write the full list with `setprop berberis.flags`. For example, if the only flag was `accurate-sigsegv`, run `setprop berberis.flags accurate-sigsegv,runtime-diagnostics`. If no flags were set, run `setprop berberis.flags runtime-diagnostics`.

Fully stop and restart the app, reproduce the problem and collect logcat. Look for `JIT break` (the first 20 and every 50,000th occurrence), `DlOpen ENTER` and `DlOpen EXIT` (the start and end of guest library loading), and `interp #` (samples from the first 25 interpreter entries).

Afterwards, restore the original value of `berberis.flags` and restart the app. If the property was originally unset, cold boot the instance to clear the temporary setting.

## Contributing

Report problems in [ModAVD's Issues](https://github.com/ModAVD/ModAVD/issues). [Contributing](https://modavd.github.io/en/develop/) explains how to open a PR and how it is reviewed. The rules for AI tools are in [AGENTS.en.md](AGENTS.en.md).

## License

The build files and patches are under the [Apache License 2.0](LICENSE), `bench/` is under [AGPL-3.0-or-later](bench/LICENSE). See [NOTICE](NOTICE) for where the component comes from.

### ARM64 instruction comparisons

PR Checks also build a separate Linux guest-program runner. Batched integer probes compare independent real ARM and QEMU answers with three Digitalis modes for six categories. See the [test instructions](tests/insn/README.md) for reproduction, remaining encodings, full-state checks and proof of heavy-tier installation. Test artifacts are not release components. Memory shards additionally compare scratch bytes, guards, base/writeback, exclusives, atomics and tag-related register values; the tagged-mapping mte scenario is still pending, and the scenario table distinguishes unavailable hardware from value passes. Fixed inputs must still match each exact reviewed record. Weekly random wrong values within reviewed field classes for the same case and mode are recorded separately and do not alone fail (memory and both guards share one class); a new wrong field still fails.
The [vector oracle](tests/insn/vector.md) checks independent lane boundaries, full-width V registers and FPSR. Floating vector fixtures append at least 32 fixed default-FPCR inputs without changing the historical prefix; default-FPCR random errors use the same gate as scalar FP.

### ARM64 program comparisons

The programs jobs in Checks run the same static ARM64 ELF on native ARM and in all three Digitalis modes, comparing syscall return values, errno and structure data. See [tests/programs/README.md](tests/programs/README.md) for the harness, Linux reproduction and adding cases. Add actual observations and independent expectations, and shorten the pending list only when all three modes have value evidence; pending items are not passes.

Batch 2 uses named cases and category-by-mode shards (one native ARM reference, B max-parallel 3). Each case declares its coverage, expected exit/signal, and independent exact, range, relation or allowed-set criteria; raw thread/round IDs are recorded immediately. See [named cases and shards](tests/programs/README.md#named-cases-categories-and-real-processthread-observations-batch-2) for the Linux `--category` run and compare options; missing shards fail the coverage gate.

Batch 3 protects prior heavy evidence and keeps merged observation exceptions from allowing anything again, pins getcpu to a single nonzero CPU, requires a real futex wait/wake, and checks ordinary signal ABI fields, registers, PC, nesting and interrupted reads. See [batch 3 checks](tests/programs/README.md#batch-3-tighter-observations-actual-signals-and-futex-wake); remaining signal/FP/register subitems stay pending.

## Android translation checks

Checks boots disposable Android 17 x86_64 emulators using the component built in the same workflow. It verifies static ARM64 arithmetic, the actual system-wide bridge mapping and file hashes, ARM64 APK launch, and JNI arguments and returns. All six shards check platform health, including boot history, effective host features and guest extensions. Only the measured scenarios are certified; game compatibility and all library forwarding are not yet covered. See the [Android tests](tests/android/README.md) to run or extend it.

PRs also compare SIMD crypto and EL0 system-register values; see the [shard names and reproduction instructions](tests/insn/README.md#crypto-and-el0-state).

**Scalar floating-point tests.** On pull requests the ARM, QEMU and three Digitalis modes compare individual inputs; Linux host-runner receipts distinguish executed tiers. For single-case reproduction, category selection and adding cases, see the [instruction guide](tests/insn/README.md) and `tests/insn/fp.py`.
