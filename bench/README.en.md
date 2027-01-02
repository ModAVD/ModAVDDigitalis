# Speed and accuracy checks

[简体中文](README.md)

After changing the source or its upstream version, use these tools to compare translation speed and to check the results of single-precision fused multiply-add. Building, packing and releasing the component do not use this directory.

See the [ARM64 CPU v1 benchmark](arm64-v1/README.en.md) to compare the two latest releases on different hosts or test a local build against the latest release. Each host reruns Google's translator and native x86_64 controls. The report covers 19 workloads, CoreMark and instruction agreement, with an archive for [#105](https://github.com/ModAVD/ModAVDDigitalis/issues/105). Measure game cold starts and frame rates separately.

| File | Purpose |
|---|---|
| `workloads/mix.c`, `workloads/build-android.sh`, `workloads/android.py` | Time five CPU workloads in an Android instance |
| `workloads/test_android.py` | Offline tests of `android.py`, no instance needed |
| `workloads/fma-check.c`, `workloads/check-fma.sh` | Check the results and floating-point status of single-precision fused multiply-add |
| `build.sh`, `pass.bp`, `latency.cc`, `measure.sh` | Build two glibc translators and time one step of the optimizing translator |
| `workloads/cpu.c`, `workloads/build.sh`, `workloads/run.py`, `workloads/reference.txt` | Time six CPU workloads with these two translators |

Building needs Linux x86-64. Run all commands from the repository root. These tools measure how fast the CPU runs translated code. Measure frame rates separately in the game.

## Speed check in CI

Once CI has built the component, the `perf` job compares its speed with a baseline: main before the merge for pull requests and the merge queue, the last release for main. It is skipped when the translator is byte for byte the same. For now it only reports: it does not block merging, and `all-checks` ignores its result. Before a release, read the report of the run on main. To make it block later, add `enforce: true` to `perf` in `ci.yml` and remove `del(.perf)` from `all-checks`.

Three GitHub machines run 15 rounds each. A round runs the baseline, a copy of the baseline and the new component in random order and takes the ratio. For each workload, the result is the median of the 15 rounds on each machine, then the median of the three machines. More than 5% slower is reported. If the copy of the baseline is off by more than 3%, the machines were too busy and the check has to run again.

| File (in `gate/`) | Purpose |
|---|---|
| `game.c`, `real.c`, `mc.c`, `frame.c` | Workloads: small loops common in games, real libraries, threads, and the cold caches of a 60 fps game. `workloads/cpu.c` runs as well |
| `build.sh`, `evp.c`, `sys.h` | Build the workloads statically on ARM64 Linux |
| `baseline.py` | Find the Linux runner CI built for the baseline commit |
| `measure.py`, `judge.py`, `test_judge.py` | Timing, the decision, and tests of its rules |
| `codesize.py` | Bytes of optimized code, listed in the report to help find the cause |
| `count.py` | Count executed instructions with valgrind, run by hand when looking for a cause |
| `waivers.tsv` | Accepted slowdowns |

`frame.c` depends on where code lands in the caches. On AMD machines the same component can differ from itself by 13%, so it is only reported. Processor models react differently to the same change, so the report lists every machine. Measure the cold start of games separately.

When a maintainer accepts a slowdown, add a line to `waivers.tsv` in the same pull request, separated by tabs: workload, highest accepted slowdown in percent, issue URL, reason. Only lines added by the change itself count. The comparison with the last release uses every line added since then.
## Building the Android test programs

The test programs use Bionic and zlib from the AOSP source tree, so build the component once first. The steps below fetch the sources using the pins in `upstream.json`. Like [CI](../.github/actions/build-component/action.yml), they use `scripts/component.py apply` to verify both upstream pins and replace both AOSP projects with the copies in `src/`. Install `binutils`, `e2fsprogs`, `erofs-utils` and `jq` first. This downloads several gigabytes, and paths must not contain spaces.

```sh
set -eu
eval "$(python3 -I -B scripts/component.py env)"
work=$(mktemp -d "$HOME/digitalis.XXXXXX")
tools="$work/packaging/scripts"
git clone "$packaging_url" "$work/packaging"
git -C "$work/packaging" checkout --detach "$packaging"
python3 "$tools/fetch_aosp_libs.py" --android "$android" --work-dir "$work" \
    --framework-out "$work/framework-libs" --guest-out "$work/guest-libs"
python3 "$tools/fetch_source.py" --android "$android" --top "$work/aosp" --jobs 4 --bt-ref "$translator"
python3 -I -B scripts/component.py apply "$work/aosp"
"$tools/build.sh" "$work/aosp" "$work/framework-libs"
bash bench/workloads/build-android.sh "$work/aosp" "$work/cpu"
```

`$work/cpu` now holds `mix-aarch64` and `mix-x86_64`. Build them once: runs that are compared must use the same programs.

## Measuring speed in an Android instance

Use an API 37 Google Play x86_64 instance without the execution bridge. Use the same instance for both runs and leave its CPU, memory, resolution and graphics settings alone.

1. Switch to Google's translator with `modavd set <number> --next-translator google`, cold boot and measure the baseline. `PRIVATE_ADB_PORT` is `scriptAdbServerPort` in `mas-avd.json`, and `SERIAL` is the device listed on that port. The script does not accept the default port 5037.

   ```sh
   python3 -I bench/workloads/android.py --bin-dir "$work/cpu" --processes 7 \
       -P "$PRIVATE_ADB_PORT" -s "$SERIAL" --translator google --output "$work/base.json"
   ```

2. Switch to the Digitalis component you want to measure: on Windows see the [repository README](../README.en.md#the-component), on Linux the [manager's documentation](https://github.com/ModAVD/ModAVDManager/blob/main/docs/en/linux.md#trying-digitalis). Cold boot and measure again. `bridge` is the translator library of that component.

   ```sh
   bridge=/path/to/component/system/lib64/libberberis_arm64.so
   python3 -I bench/workloads/android.py --bin-dir "$work/cpu" --processes 7 \
       -P "$PRIVATE_ADB_PORT" -s "$SERIAL" --translator digitalis --bridge "$bridge" \
       --baseline "$work/base.json" --output "$work/candidate.json"
   ```

The script first checks that the instance runs the library given with `--bridge`, then runs the programs of both architectures in turn. The five workloads are zlib compression, zlib decompression, filename matching, varint decoding and grid search. Each process runs ten trials: two to warm up, and the other eight are averaged. The output of every trial must match, or the script fails.

| Column | Meaning |
|---|---|
| `ARM/x64` | Speed of translated code relative to native x86-64 in the same image |
| `ARM gain` | How much faster translated code is than in the baseline |
| `x64 gain` | Drift of the native program between the two runs |

The last line is the geometric mean of the five. To compare two Digitalis components, use `--translator digitalis` for both runs and give each its own `--bridge`.

More rounds are more reliable: alternate cold boots of baseline and candidate, save each run to its own file and merge them at the end. Merging starts from the raw times again. The image, the translator library and the test programs must be the same within a group.

```sh
python3 -I bench/workloads/android.py --merge "$work"/base-[0-9]*.json --output "$work/base-all.json"
python3 -I bench/workloads/android.py --merge "$work"/candidate-[0-9]*.json \
    --baseline "$work/base-all.json" --output "$work/candidate-all.json"
```

Run the offline tests after changing `android.py`:

```sh
python3 -B -I bench/workloads/test_android.py
```

## Checking fused multiply-add

Run this on an instance that is using the Digitalis component. It also needs a static AArch64 user-mode QEMU.

```sh
QEMU_AARCH64=qemu-aarch64-static ADB=adb \
    bash bench/workloads/check-fma.sh "$work/aosp" "$bridge" "$PRIVATE_ADB_PORT" "$SERIAL"
```

The script compares the whole destination register and FPSR for 65,536 inputs and passes only if every byte matches QEMU. It covers the scalar, vector and by-element forms, overlapping source and destination registers, all four rounding modes, flush-to-zero and default NaN mode.

## Comparing two upstream commits on Linux

`build.sh` uses [Droiduin](https://github.com/allenguarnes/droiduin/tree/0c0841ffd1cdd9133c1eb4e3ae12023be3491f6b/bridge) to build two glibc translators. The baseline is the upstream commit before [pull request 20](https://github.com/DigitalisX64/platform_frameworks_libs_binary_translation/pull/20), the candidate the commit in `upstream.json`. Both are upstream builds and neither uses the modified copies under `src/`. To measure our component, use the Android test above.

You need Git, curl, GNU Make, patch, Python 3, Clang, llvm-ar, Zig and static libc++ and libc++abi. Validation used Clang 23.1.7 and Zig 0.13.0. `LIBCXX` is the directory with `include/c++/v1`, `lib/libc++.a` and `lib/libc++abi.a`. Paths must not contain spaces.

```sh
tmp=$(mktemp -d)
git clone https://github.com/allenguarnes/droiduin.git "$tmp/droiduin"
git -C "$tmp/droiduin" checkout --detach 0c0841ffd1cdd9133c1eb4e3ae12023be3491f6b
LIBCXX=/path/to/libcxx bash bench/build.sh "$tmp/droiduin"
work=$(echo "$tmp"/droiduin/target/bridge/compare.*)
bash bench/workloads/build.sh "$work"
python3 -B bench/workloads/run.py "$work" --runs 11
```

- After building, `build.sh` runs the host tests of both translators, checks that the two builds generate byte-identical intermediate code, and times the step of the optimizing translator that tidies up accesses to ARM registers. To measure again without building, run `bash bench/measure.sh "$work"`.
- `run.py` runs native, baseline and candidate in turn. Each process runs 30 trials and takes the median after dropping the first 10. The results go to `$work/comparison.json`.
- If you run all host tests yourself (`bin/berberis_arm64_host_tests`), both builds fail `GuestThreadManager.GlibcHostStaticTlsIsPerThreadTid`. This is a known problem.

### CoreMark

[CoreMark](https://github.com/eembc/coremark#run-rules) covers linked lists, matrices, a state machine and checksums in one program. It continues with `$tmp` and `$work` from the section above:

```sh
git clone https://github.com/eembc/coremark.git "$tmp/coremark"
git -C "$tmp/coremark" checkout --detach 96a71e474305e2ba177bcc5427a46f5429582bc8
(
  set -eu
  cd "$tmp/coremark"
  md5sum -c coremark.md5
  for arch in aarch64 x86_64; do
    opts="-target $arch-linux-musl -O3 -static -fno-pie -no-pie"
    if [ "$arch" = x86_64 ]; then opts="$opts -mcpu=native"; fi
    zig cc $opts -Ilinux -Iposix -I. -DITERATIONS=0 -DPERFORMANCE_RUN=1 \
      "-DFLAGS_STR=\"$opts\"" core_list_join.c core_main.c core_matrix.c core_state.c \
      core_util.c posix/core_portme.c -o "$work/coremark-$arch"
  done
)
for seed in 0 0x3415; do
  "$work/coremark-x86_64" "$seed" "$seed" 0x66 600000 7 1 2000
  for variant in baseline candidate; do
    LD_LIBRARY_PATH="$work/$variant/lib" "$work/$variant/bin/berberis_program_runner_arm64" \
      "$work/coremark-aarch64" "$seed" "$seed" 0x66 240000 7 1 2000
  done
done
```

The two seeds are for performance and validation. Every run must print `Correct operation validated` and last at least 10 seconds. For a comparison, run the performance seed three times in rotating order and take the median of `Iterations/Sec`.

## License

The files outside `gate/` were moved from `scripts/digitalis/` in ModAVDManager. They were written by [3265204](https://github.com/3265204) and are under [AGPL-3.0-or-later](LICENSE).
