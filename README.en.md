# ModAVDDigitalis

[简体中文](README.md)

The [Digitalis](https://github.com/DigitalisX64) ARM64 translator as used by ModAVD. It runs arm64-only apps on x86_64 Android 17. This repository holds the build, our patches and the pinned upstream versions. It does not copy the upstream sources.

## What is in here

| File | Purpose |
|---|---|
| `upstream.json` | The pinned commits of the upstream packaging tools and translator |
| `patches/` | Our patches, applied to the translator repository in numeric order |
| `SHA256SUMS` | The hashes of the component's 74 files. A build must match them |
| `VERSION`, `changelog.d/` | The component version and release notes |

Current patches:

- `0001-lite-fp32.patch`: single-precision fused multiply-add in the lite translator uses the existing software path, so results match ARM.
- `0002-vk-layer-enumeration.patch`: when the system enumerates an app's bundled Vulkan layer before the app loads libvulkan, call it with the right arguments instead of treating it as a NativeActivity entry point.
- `0003-neon-fp32-estimate-jit.patch`: keep ARM64 NEON FP32 vector reciprocal and reciprocal-square-root estimates inside JIT regions, sharing the interpreter’s integer estimate algorithm, results and cumulative exception flags rather than x86 approximations. FP16, FP64 and scalar JIT coverage is unchanged; the interpreter’s existing FZ and directed overflow rounding limitations are outside this patch.

## The component

`modavd-digitalis-<version>.zip` in a Release unpacks to the contents of `engine-next/digitalis/` in the ModAVD package. The manager checks every file against `SHA256SUMS` before a boot.

## Changing a patch or the upstream version

1. Change `patches/` or `upstream.json` and open a PR.
2. The checks build the new component and fail when comparing it with `SHA256SUMS`. Take the new list from that run's `built-SHA256SUMS` artifact and replace the one in the repository.
3. Push again. The build must now match the new list.

The ModAVD manager also pins the hash of `SHA256SUMS`, so it has to change together with the component. Please send general fixes upstream as well. Once upstream has a fix, it is removed here.

## Releasing

Update `VERSION`, merge, then push a `vX.Y.Z` tag on that commit of main. CI builds again, runs the tests, checks the hashes and publishes.

## License

The build files and patches are under the [Apache License 2.0](LICENSE). See [NOTICE](NOTICE) for where the component comes from.
