# Digitalis ARM64 CPU benchmark v1

[简体中文](README.md) · [Four measured batches and raw records](https://github.com/ModAVD/ModAVDDigitalis/issues/105) · [Rerun kit](https://raw.githubusercontent.com/3265204/ModAVDDigitalis/fecf3a955d53c0dbb2cb1775afc4d582bdc77724/Digitalis-rerun-v1.zip)

Compare Google's translator with the latest two stable ModAVD releases on one machine. The runner writes an offline report, raw measurements and Markdown drafts locally. It never pushes changes, opens issues or uploads results.

## Choose how to run

- **Run the packaged version**. Extract the rerun kit and open a terminal next to `bench.py`. Add `--reference M1-summary.json` to the commands below to include a comparison with the first Ryzen 9 9950X3D batch and generate `comparison/update.md`.
- **Run from source**. The checkout contains source and manifests. In `bench/arm64-v1`, run `python -B prepare.py "<path-to-kit.zip>"` once using the rerun kit or [benchmark kit](https://raw.githubusercontent.com/3265204/ModAVDDigitalis/fecf3a955d53c0dbb2cb1775afc4d582bdc77724/Digitalis-bench-v1.zip). This checks the ZIP's SHA-256 and copies 14 Android programs and two QEMU outputs. It executes no code from the ZIP. Point `--reference` to the extracted summary if needed. You can also [build from source](provenance/README.md).
- **Check the installation offline**. After preparing the inputs, run `python -B -I -X utf8 -m unittest discover -s . -v`. Neither an SDK nor a running instance is needed. Use `verify` below to check archived measurements.

## Run the two latest releases

Work in a writable directory. Connect the host to power, keep the power plan constant and close other emulators and busy applications. Substitute the path to your ModAVD installation.

Windows x64, in PowerShell

```powershell
python -B bench.py run --root "D:\ModAVD"
```

Linux x86_64

```sh
python3 -B bench.py run --root "/path/to/ModAVD"
```

If `MODAVD_ROOT` already points to the installation, run `python -B bench.py run`. Open `digitalis-<date>-<time>/report.html` to sort versions, inspect the 19 workloads, import another summary or export a table as CSV. Review `comment.md` before posting it with the generated `Digitalis-v1-*.zip`. Use `issue.md` for a new thread.

### Requirements

- Python 3.11+ with the standard library. The packaged version includes the Android binaries and QEMU references. A compiler and QEMU are only needed for rebuilding.
- A virtualized x86_64 host with a working ModAVD CLI, Next engine, guest KernelSU components, platform-tools and the Android 17 Google Play x86_64 image (API 37). Expected SDK paths include `emulator/engine-next` and `system-images/android-37.0/google_apis_playstore/x86_64`. For a separate SDK, add `--sdk "<sdk>"`.
- Select a new output directory outside the SDK. A short ASCII path is preferable. Allow about 25 GiB for the SDK copy, emulator and growing 16 GiB data disk. Actual use depends on copy-on-write and sparse file support.
- Stable versions and archive digests come from [GitHub Releases](https://github.com/ModAVD/ModAVDDigitalis/releases), ordered by numeric version and excluding drafts and prereleases. Direct download can fall back to the GitHub CLI. The default cache is `~/.cache/modavd-bench/releases`.
- The archived runs used Linux and KVM. Windows CLI paths have unit tests. A Windows host and a 10th-generation Core i7 still need hardware validation.
- Each translator has three measured cold boots. The default run takes nine boots. Replaying all twelve translators takes 36. Slower CPUs may take longer on CoreMark.

## Local builds, explicit versions and reproduction

Append the following options to `python -B bench.py run --root "<root>"`. Choose a different `--out` for each run or accept the timestamped default.

| Goal | Extra arguments |
|---|---|
| Local candidate versus latest stable | `--new "<candidate.zip>"` |
| Compare a new batch with an earlier host | `--reference "<previous/summary.json>"` |
| Specify releases, oldest first | `--versions v1.2.4 v1.2.5` |
| Add the published upstream build | `--upstream` |
| Reproduce the original nine releases and both upstream builds | `--locked --all --upstream --pinned "<plain.tar.gz>"` |
| Use cached release archives without downloading | `--offline --cache "<directory>"` |

Google runs in every batch. The final two non-Google entries form the version pair. Only pass trusted local ZIPs with the release or unpinned CI component layout. The manifest identifies a build even if its version string matches a release.

`--all` uses all stable releases. `--locked` uses [versions.json](versions.json). `--offline` implies `--locked`. There was no v1.2.1 stable asset. The published upstream package uses 5d66dd11. The unmodified 29380704 build must match [the pinned manifest](provenance/upstream.sha256). See [rebuilding the inputs](provenance/README.md).

On Linux, `--cpus 8-15,24-31` selects the core group used for the first run. Those numbers are specific to that machine. Omit the option on other hosts unless you have checked their topology.

## Add a Core i7 or another host

1. Run the same kit locally with `--reference "<previous/summary.json>"`. Select explicit versions if releases changed between runs.
2. Open `comparison/report.html` and review `comparison/update.md`. The archive keeps this run independent of the imported history. You can also import another `summary.json` in the browser or run `python -B bench.py compare "<first>" "<second>" --out "<new-directory>"` with result directories or JSON files.
3. Each host sets its own Google throughput to 100%. Translation efficiency compares ARM64 with paired native x86_64. The same-build column compares absolute throughput against the first report, M1, using the geometric mean of M1 time divided by current time for each workload. Two hosts at 140% can still have different absolute throughput.
4. Use `comment.md` for the local run or the combined comment for a comparison. Include the CPU, affinity, power plan, image, emulator and hypervisor. These can all affect the result.

The measurement protocol, executables and references must agree. Absolute same-build comparisons also require the same version, translator, runner and component manifest. Missing or incompatible values display as a dash. Check AVX2 and FMA support before comparing native controls. The summary permits consistency checks. Independent recalculation requires the raw archive.

## Scoring and correctness

- The tool copies the required CLI and SDK files and uses private ADB ports and a fresh instance. It sets four vCPUs, 4 GiB of RAM, a 16 GiB disk, 1280 × 720 at 240 dpi and 60 Hz. It boots headless without snapshots or the execution bridge. Timing starts after a 10-second settling period on guest vCPU 2.
- Each of three rounds uses a different order, interleaving older and newer builds, reversing, then rotating. Each boot runs four pairs of ARM64 and x86_64 processes per binary. Of ten trials per process, two are warmups. Take the median of the other eight, then the median across twelve processes. Each workload has 96 timed trials and 24 warmups.
- Each relative speed is Google's ARM64 time divided by the target time. The total is the equally weighted geometric mean over 19 workloads. Efficiency uses paired native time in the numerator. The native row comes from Google's x86_64 control. Without native FMA, native and efficiency scores use 18 workloads while translator comparisons retain all 19.
- All 2,280 ARM64 workload outputs per translator, including warmups, must match fixed checksums. A failing translator loses its aggregate score. Google or native failures stop the run.
- CoreMark 1.0 is reported separately, with a single thread, 2,000-byte heap working set, three performance runs and one validation run. The seeds are `0,0,0x66` and `0x3415,0x3415,0x66`. ARM64 starts at 400,000 iterations and x86_64 at 640,000. Double short runs up to three attempts. Accept runs of at least ten seconds only after checking the CRCs, flags and self-test. Report the median iterations per second and range divided by the median.
- The [instruction suite](accuracy/README.md) compares 768,000 fixed records against two QEMU AArch64 11.1.4 CPU models. Check 16 result bytes first and include four FPSR bytes for strict agreement. A separate suite checks 65,536 FMA records. Edge cases and random floating-point patterns make up 59.73% of the main set. Repeated boots do not increase the denominator. If outputs vary, the report preserves the individual runs.
- This measures steady-state CPU throughput and agreement on selected inputs. Measure game frame rates, cold starts, power and physical ARM hardware separately. Agreement rates do not predict application failure rates.

## Outputs and verification

| Output | Purpose |
|---|---|
| `report.html` | Offline tables, heat map, cross-host import and CSV export |
| `issue.md` and `comment.md` | Drafts for a post or a follow-up |
| `summary.json` and `summary.csv` | Comparison input and scores |
| `workloads.csv` | Milliseconds, relative speeds, native controls and round timings |
| `coremark.csv` and `coremark.txt` | Iterations, times, CRCs and build flags |
| `accuracy.csv` | Per-boot instruction agreement by input group |
| `instructions.csv` and `changes.csv` | Per-opcode counts and sample changes for the final pair |
| `fpsr.csv` | Matching result bits with different status flags, including missing QC |
| `raw/` and `raw.sha256` | Plans, environment, recorded timings, compressed outputs and integrity manifest |
| `Digitalis-v1-*.zip` | One report and all original data with identical captures stored once |

Use `python -B bench.py verify "<record.zip>" --out "<new-directory>"` to restore a ZIP, check its raw manifest and recompute all tables offline. Passing a result directory directly rewrites its generated views. Compare the restored manifest digest with the digest in the post. Hashes detect changes but do not authenticate the original measurement. Extracted kits also have `KIT.sha256` for their files.

Normal exit syncs the disposable instance, shuts it down and removes the copy. Interruptions or `--keep-lab` can leave a `.private-*` folder containing logs, paths and device images. **Never upload that folder or the entire output directory.** Use the generated ZIP. Stop only the test copy before manually cleaning up its files. The runner retries a stale known translator once and rejects a persistent mismatch.

## Sources and licenses

The tools use the [bench AGPL-3.0-or-later license](../LICENSE). Five workloads and the FMA program reuse [bench/workloads](../workloads). The additional probes and instruction samples come from the project's local ARM64 tests. Third-party licenses remain in effect. See [build provenance](provenance/README.md), the [CoreMark license](https://github.com/eembc/coremark/blob/96a71e474305e2ba177bcc5427a46f5429582bc8/LICENSE.md) and `notices/` in the kit.
