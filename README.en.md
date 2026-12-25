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
- `0003-lite-fp-estimate.patch`: translated code calls the existing `FRECPE` / `FRSQRTE` (reciprocal and reciprocal square-root estimate) implementation directly instead of leaving for the interpreter each time. The estimate now comes from a table; results are bit-identical.
- `0004-lite-flags-and-fma.patch`: the lite translator keeps the condition flags in the x86 flags register and writes them back only when needed. Single-precision fused multiply-add uses FMA3, checks every result, and takes the software path where it could differ from ARM.
- `0005-crypto-extensions.patch`: SHA-1 and SHA-256 use the x86 SHA instructions, and one AES round becomes one AES-NI instruction. CPUs without them keep the old path.
- `0006-runtime-tiering.patch`: very short hot code also goes to the optimizing translator, and the old code keeps running while it compiles. The optimizing translator compiles faster, and a process fills about 96 MB less of its jump tables at start. Fixes a crash in register allocation.
- `0007-memory-operands.patch`: LDP/STP offsets go straight into the memory operand. A fault in a floating-point or vector access of the lite translator now reaches the app's own signal handler.
- `0008-cheaper-barriers.patch`: STLR, DMB ISH and DMB NSH use a locked instruction instead of MFENCE. Other barriers are unchanged. The property `berberis.mfence_barriers=1` goes back to MFENCE.
- `0009-jni-thread-lookup.patch`: finding the current thread and its JNIEnv no longer takes system calls or a global lock.
- `0010-heavy-integer.patch`: the optimizing translator forwards registers across basic blocks, uses the x86 flags and carry directly, and uses BMI instructions for shifts and bit operations.
- `0011-heavy-fp.patch`: the optimizing translator keeps scalar floating point in registers inside loops, feeds floating-point compares straight into branches and selects, and keeps division, conversions and estimates in line. Fixes double rounding when converting unsigned integers to single precision.
- `0012-fork-while-translating.patch`: when an app forks, it first waits until other threads are out of the translator's locks, so the child no longer hangs on them.
- `0013-atomic-faults.patch`: when an atomic instruction in the optimizing translator hits a bad address, the signal reaches the app's own handler.
- `0014-store-barriers.patch`: store-only barriers and STLR now include an SFENCE, which also orders writes to memory mapped by the graphics driver.
- `0015-fp-environment.patch`: `FRINTX` and `FRINTI` round the way the app has selected, and the optimizing translator no longer loses the Invalid Operation flag of floating-point compares.
- `0016-signal-state.patch`: signal handlers find the condition flags where ARM puts them and can change them, the app's rounding mode is restored after a handler returns, and two deadlocks in signal handling are fixed.
- `0017-icache-clearing.patch`: the lite translator translates `IC IVAU` (instruction cache clearing) itself and cancels only the translations it may affect, so other threads are no longer disturbed.
- `0018-peek-host-code.patch`: looking up which code to run for an address no longer allocates memory for the jump table on the way.
- `0019-signal-fp-state.patch`: changes a signal handler makes to FPCR or FPSR take effect after it returns; if it interrupted x86 code, only what the handler changed is applied.
- `0020-saturating-shift-qc.patch`: saturating shifts by register (`SQSHL`, `UQRSHL` and so on) now set the saturation flag FPSR.QC. The optimizing translator supports the vector shifts of this family; only the saturating ones of 64-bit lanes stay in the lite translator.
- `0021-saturating-add-2d.patch`: saturating additions and subtractions of two 64-bit lanes (`SQADD`, `UQSUB` and so on) no longer fall back to the interpreter, and the 64-bit forms set FPSR.QC.
- `0022-pairwise-min-max.patch`: the lite translator translates pairwise vector maximum and minimum (`FMAXP`, `FMINP` and so on), so loops with them reach the optimizing translator. Fixes the results of maximum and minimum instructions in flush-to-zero mode, and Invalid Operation flags they set without a reason.
- `0023-pair-address-mask.patch`: the optimizing translator removes the address tag of LDP/STP only once.
- `0024-multiply-without-accumulator.patch`: `MUL`, `SMULL` and `UMULL` no longer add a zero.
- `0025-subp.patch`: `SUBP` and `SUBPS` (subtracting addresses without their tags) are translated instead of falling back to the interpreter.
- `0026-sha3-sha512.patch`: `EOR3`, `BCAX`, `RAX1`, `XAR`, `SHA512SU0` and `SHA512SU1` are translated instead of falling back to the interpreter.
- `0027-constant-folding.patch`: the lite translator turns a run of instructions that compute constants into one assignment. The optimizing translator jumps straight to the target of an indirect branch if it is constant.
- `0028-signal-safe-locks.patch`: a signal that arrives while the translation layer holds a lock reaches the app's handler once the lock is released, so stopping threads with signals, as Unity's garbage collector does, no longer hangs because of it. A forked child no longer hangs on locks other threads held, and code pages no longer lose their executable mark when several threads map memory at once.
- `0029-optimizer-thread.patch`: a background thread optimizes hot code while the app's threads keep running the old code instead of waiting. The property `berberis.optimizer_thread=0` switches the background thread off.
- `0030-cheaper-lite-translation.patch`: the lite translator keeps its register state in bit masks and translates faster. The generated code is the same.
- `0031-cheaper-code-installation.patch`: installing translated code takes less memory and fewer page faults, and each process fills about 27 MB less of its jump tables at start.
- `0032-parallel-translation.patch`: several threads can translate at the same time instead of queueing for one lock.
- `0033-cheaper-context-passes.patch`: the optimizing translator walks over the code less often to tidy up accesses to ARM registers, so it compiles faster. The generated code is the same.
- `0034-cheaper-backend-passes.patch`: later steps of the optimizing translator only visit instructions they may change, so it compiles faster. The generated code is the same.
- `0035-cheaper-code-emission.patch`: machine code is written faster, and the translation library is about 10% smaller.
- `0036-cheaper-register-allocation.patch`: a faster way to allocate registers when there are enough of them, with the same result. Fixes a possible crash when a vector lane is copied to itself.
- `0037-later-gear-up.patch`: code is optimized after 8192 runs instead of 1000, which avoids many compilations that never pay off.
- `0038-deferred-stlr-fence.patch`: the full fence behind STLR waits until something needs it, which makes unlocking and the like faster.
- `0039-address-tag-checks.patch`: the optimizing translator checks once whether addresses carry tags instead of clearing the top byte each time. Code that meets a tagged address is translated again.
- `0040-signal-lock-order.patch`: fixes several possible deadlocks when a thread looks itself up as a signal arrives and when a process forks. A child forked by the app does not start the background optimizer thread.
- `0041-fp-rounding-fixes.patch`: the interpreter rounds double-precision scalar `FMLA` and `FMLS` by element only once. If both operands are NaNs, `FADD` and `FMUL` always return the first, as on ARM.
- `0042-scalar-fp-loops.patch`: the optimizing translator clears upper register parts and copies registers less often in floating-point loops.
- `0043-fp-selects-and-steps.patch`: the optimizing translator needs fewer instructions for `FCSEL`, `FRECPS`, `FRSQRTS`, `EXT`, `MOVI` and `FABD`.
- `0044-code-in-execution-order.patch`: the background thread optimizes code in the order it runs, so code that runs one after the other is stored that way, and threads that wake up once per frame are no longer slower. Code that still runs 10 seconds after its translation is optimized after 1024 runs. The app's threads no longer pause when a lot of code gets hot at once.
- `0045-address-bounds-carry.patch`: counts a carry the optimizing translator missed when it works out how large an address can be, so that no check for address tags is left out.
- `0046-new-code-over-old.patch`: when an app maps new code right over old code, the old translation no longer runs. If a signal handler makes a page executable, the app can go on.
- `0047-small-races.patch`: fixes two small issues when several threads read and write at the same time.

## The component

`modavd-digitalis-<version>.zip` in a Release unpacks to the contents of `engine-next/digitalis/` in the ModAVD package. The manager checks every file against `SHA256SUMS` before a boot.

In the ZIP's `MANIFEST.txt`, `modavd-version` comes from the repository's `VERSION` file and `modavd-patch-count` counts the patches at packaging time. Test builds include both fields. Compare `SHA256SUMS` to distinguish builds of the same version.

## Changing a patch or the upstream version

1. Change `patches/` or `upstream.json` and open a PR.
2. The checks build the new component, run the tests and fail when comparing the result with `SHA256SUMS`. The `modavd-digitalis-unpinned` artifact already holds the component, so it can be tried on a device right away.
3. Take the new list from the same run's `built-SHA256SUMS` artifact, replace the one in the repository and push again. The build must now match the new list. This run and the device test can go on at the same time: if the `SHA256SUMS` in the ZIP that was tried is the same as the new list in the repository, it is the same component. The ZIPs themselves may differ, because they contain the build date.

The ModAVD manager also pins the hash of `SHA256SUMS`, so it has to change together with the component. Please send general fixes upstream as well. Once upstream has a fix, it is removed here.

## Releasing

Update `VERSION`, merge, then push a `vX.Y.Z` tag on that commit of main. CI builds again, runs the tests, checks the hashes and publishes.

## License

The build files and patches are under the [Apache License 2.0](LICENSE). See [NOTICE](NOTICE) for where the component comes from.
