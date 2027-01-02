# ModAVDDigitalis

[简体中文](README.md)

The [Digitalis](https://github.com/DigitalisX64) ARM64 translator as used by ModAVD. It runs arm64-only apps on x86_64 Android 17. This repository contains the two modified source trees, the build tools and their upstream revisions.

The ModAVD package for Windows includes this component, and Google Play instances of the new engine use it by default.

## What is in here

| File | Purpose |
|---|---|
| `upstream.json` | The pinned commits of the upstream packaging tools and translator |
| `src/binary_translation/`, `src/native_bridge_support/` | Complete modified source trees; [pre-migration changes](docs/changes.md) |
| `component-files.txt` | The files the component must have under `system/`. A build with a missing or extra file fails |
| `changelog.d/` | Release notes |
| [`bench/`](bench/README.en.md) | Tools that measure translation speed and check floating-point results. Not part of the component |

## Changing the source or updating upstream

Edit the appropriate tree under `src/` directly. There are no patch numbers to maintain.

To update the translator, fetch both revisions in its upstream checkout and export their difference with `git diff --binary --full-index <old> <new> > upstream.diff`. From this repository's root, import the new upstream objects and apply that difference:

```sh
git fetch <upstream-checkout> <new>
git apply --3way --directory=src/binary_translation upstream.diff
```

Resolve conflicts, review the result and update the translator pin in `upstream.json`. For native bridge support use its directory and update `NATIVE_BRIDGE_PIN` to match the packaging tools' Android 17 pin. Open a PR; a maintainer must approve the full CI for each new head. CI generates the hash of every file into the component's own `SHA256SUMS`; they are not committed. When a change must not alter the binaries, compare `built-SHA256SUMS` from the runs before and after it. They must be the same.

## Releasing

CI releases by itself ([auto-release.yml](.github/workflows/auto-release.yml)). It looks when the checks of main have finished and once an hour after that, and releases when all of these hold:

- The merge queue is empty and every check of the newest commit on main has passed.
- The built component differs from the last release. Changes to tests, CI or documentation alone release nothing.
- No workload in the [speed check](bench/README.en.md#speed-check-in-ci) is more than 5% slower than in the last release.

The version follows from the last tag: something added (`feat`) or removed (`remove`) in `changelog.d/` raises the second number, anything else the third. CI then creates the tag, builds again, runs the tests, checks the hashes and publishes. A tag cannot be changed or deleted once it exists.

The summary of each run says why nothing was released. The run fails when a check failed or something is more than 5% slower; once a fix is merged, it looks again by itself. To pause automatic releases, disable Auto release on the Actions page. A maintainer can also release by pushing a `vX.Y.Z` tag on a commit of main.

## The component

`modavd-digitalis-<version>.zip` in a Release unpacks to the contents of `sdk\emulator\engine-next\digitalis\` in the ModAVD package. At boot the manager checks every file against `SHA256SUMS`, then uses the package manifest to confirm that this `SHA256SUMS` is the one that came with the package. A new component version needs no change in the manager.

To use a component you built yourself:

1. Shut down the instance and replace the contents of `sdk\emulator\engine-next\digitalis\` with those of the ZIP.
2. Choose Digitalis under "ARM64 translator" in the instance settings, or run `modavd set <index> --next-translator digitalis`. On automatic, the manager only uses the version from the package and otherwise falls back to Google's translator.
3. Cold boot. If the instance already has an older version, the first cold boot still uses it and the second one switches to the new version.

In the ZIP's `MANIFEST.txt`, `modavd-version` is the released version, or `0.0.0` in any other build. Compare `SHA256SUMS` to tell builds of the same version apart.

## Troubleshooting logs

If an app stalls at startup or an instruction fails to translate, you can temporarily enable detailed logs on an instance using Digitalis. In an Android shell with permission to set system properties, run `getprop | grep -F 'berberis.flags]'` and note the original value of `berberis.flags`. Use the value of `ro.berberis.flags` only if the list has no entry for `berberis.flags`.

Append `runtime-diagnostics` to the existing comma-separated list and write the full list with `setprop berberis.flags`. For example, if the only flag was `accurate-sigsegv`, run `setprop berberis.flags accurate-sigsegv,runtime-diagnostics`. If no flags were set, run `setprop berberis.flags runtime-diagnostics`.

Fully stop and restart the app, reproduce the problem and collect logcat. Look for `JIT break` (the first 20 and every 50,000th occurrence), `DlOpen ENTER` and `DlOpen EXIT` (the start and end of guest library loading), and `interp #` (samples from the first 25 interpreter entries).

Afterwards, restore the original value of `berberis.flags` and restart the app. If the property was originally unset, cold boot the instance to clear the temporary setting.

## Contributing

Report problems in [ModAVD's Issues](https://github.com/ModAVD/ModAVD/issues). [Contributing](https://modavd.github.io/en/develop/) explains how to open a PR and how it is reviewed. The rules for fixes and performance work (function first, a fix costs at most 5%) and the notes for AI tools are in [AGENTS.en.md](AGENTS.en.md).

## License

The source trees retain their upstream license notices. The build files are under the [Apache License 2.0](LICENSE), `bench/` is under [AGPL-3.0-or-later](bench/LICENSE). See [NOTICE](NOTICE) for where the component comes from.

### ARM64 instruction comparisons

PR Checks also build a separate Linux guest-program runner. Batched integer probes compare independent real ARM and QEMU answers with three Digitalis modes for six categories. See the [test instructions](tests/insn/README.md) for reproduction, remaining encodings, full-state checks and proof of heavy-tier installation. Test artifacts are not release components. Memory shards additionally compare scratch bytes, guards, base/writeback, exclusives, atomics and tag-related register values; the tagged-mapping mte scenario is still pending, and the scenario table distinguishes unavailable hardware from value passes. Fixed inputs must still match each exact reviewed record. Random inputs are appended only in a manual run with another seed; their wrong values within reviewed field classes for the same case and mode are recorded separately and do not alone fail (memory and both guards share one class); a new wrong field still fails.
The [vector oracle](tests/insn/vector.md) checks independent lane boundaries, full-width V registers and FPSR. Floating vector fixtures append at least 32 fixed default-FPCR inputs without changing the historical prefix; default-FPCR random errors use the same gate as scalar FP.

### ARM64 program comparisons

The programs jobs in Checks run the same static ARM64 ELF on native ARM and in all three Digitalis modes, comparing syscall return values, errno and structure data. See [tests/programs/README.md](tests/programs/README.md) for the harness, Linux reproduction and adding cases. Add actual observations and independent expectations, and shorten the pending list only when all three modes have value evidence; pending items are not passes.

Batch 2 uses named cases and category-by-mode shards (one native ARM reference, B max-parallel 3). Each case declares its coverage, expected exit/signal, and independent exact, range, relation or allowed-set criteria; raw thread/round IDs are recorded immediately. See [named cases and shards](tests/programs/README.md#named-cases-categories-and-real-processthread-observations-batch-2) for the Linux `--category` run and compare options; missing shards fail the coverage gate.

Batch 3 protects prior heavy evidence and keeps merged observation exceptions from allowing anything again, pins getcpu to a single nonzero CPU, requires a real futex wait/wake, and checks ordinary signal ABI fields, registers, PC, nesting and interrupted reads. See [batch 3 checks](tests/programs/README.md#batch-3-tighter-observations-actual-signals-and-futex-wake); remaining signal/FP/register subitems stay pending.

## Android translation checks

Checks boots disposable Android 17 x86_64 emulators using the component built in the same workflow. It verifies static ARM64 arithmetic, the actual system-wide bridge mapping and file hashes, ARM64 APK launch, and JNI arguments and returns. All six shards check platform health, including boot history, effective host features and guest extensions. Only the measured scenarios are certified; game compatibility and all library forwarding are not yet covered. See the [Android tests](tests/android/README.md) to run or extend it.

PRs also compare SIMD crypto and EL0 system-register values; see the [shard names and reproduction instructions](tests/insn/README.md#crypto-and-el0-state).

**Scalar floating-point tests.** On pull requests the ARM, QEMU and three Digitalis modes compare individual inputs; Linux host-runner receipts distinguish executed tiers. For single-case reproduction, category selection and adding cases, see the [instruction guide](tests/insn/README.md) and `tests/insn/fp.py`.
