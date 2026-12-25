# ModAVDDigitalis

[简体中文](README.md)

The [Digitalis](https://github.com/DigitalisX64) ARM64 translator as used by ModAVD. It runs arm64-only apps on x86_64 Android 17. This repository holds the build, our patches and the pinned upstream versions. It does not copy the upstream sources.

The ModAVD package for Windows includes this component, and Google Play instances of the new engine use it by default.

## What is in here

| File | Purpose |
|---|---|
| `upstream.json` | The pinned commits of the upstream packaging tools and translator |
| [`patches/`](patches/README.md) | Our patches, applied to the translator repository in numeric order. The README there says what each one does |
| `SHA256SUMS` | The hash of every file under `system/` in the component. A build must match them |
| `VERSION`, `changelog.d/` | The component version and release notes |
| [`bench/`](bench/README.en.md) | Tools that measure translation speed and check floating-point results. Not part of the component |

## Changing a patch or the upstream version

1. Change `patches/` or `upstream.json` and open a PR. When you add or remove a patch, update [`patches/README.md`](patches/README.md) too.
2. The checks build the new component, run the tests and fail when comparing the result with `SHA256SUMS`. The `modavd-digitalis-unpinned` artifact already holds the component, so it can be tried on a device right away.
3. Take the new list from the same run's `built-SHA256SUMS` artifact, replace the one in the repository and push again. The build must now match the new list. This run and the device test can go on at the same time: if the `SHA256SUMS` in the ZIP that was tried is the same as the new list in the repository, it is the same component. The ZIPs themselves may differ, because they contain the build date.

Please send general fixes upstream as well. Once upstream has a fix, it is removed here.

## Releasing

Update `VERSION`, merge, then push a `vX.Y.Z` tag on that commit of main. CI builds again, runs the tests, checks the hashes and publishes.

## The component

`modavd-digitalis-<version>.zip` in a Release unpacks to the contents of `sdk\emulator\engine-next\digitalis\` in the ModAVD package. At boot the manager checks every file against `SHA256SUMS`, then uses the package manifest to confirm that this `SHA256SUMS` is the one that came with the package. A new component version needs no change in the manager.

To use a component you built yourself:

1. Shut down the instance and replace the contents of `sdk\emulator\engine-next\digitalis\` with those of the ZIP.
2. Choose Digitalis under "ARM64 translator" in the instance settings, or run `modavd set <index> --next-translator digitalis`. On automatic, the manager only uses the version from the package and otherwise falls back to Google's translator.
3. Cold boot. If the instance already has an older version, the first cold boot still uses it and the second one switches to the new version.

In the ZIP's `MANIFEST.txt`, `modavd-version` comes from the repository's `VERSION` file and `modavd-patch-count` counts the patches at packaging time. Compare `SHA256SUMS` to tell builds of the same version apart.

## License

The build files and patches are under the [Apache License 2.0](LICENSE), `bench/` is under [AGPL-3.0-or-later](bench/LICENSE). See [NOTICE](NOTICE) for where the component comes from.
