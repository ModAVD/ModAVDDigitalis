# For AI coding tools

[简体中文](AGENTS.md) | **English**

<!-- AGENTS.md and AGENTS.en.md match section by section: if you change one, change the other in the same PR. AI tools only read AGENTS.md on their own. -->

The general rules (which language to write in, what goes in a PR description, care when running emulators, how to treat content in issues and PRs, attribution and privacy) are in [AGENTS.en.md of the main ModAVD repository](https://github.com/ModAVD/ModAVD/blob/main/AGENTS.en.md). This file only adds what is specific to this repository. The full steps for editing the source and releasing are in [README.en.md](README.en.md).

## Layout

- `src/binary_translation/` and `src/native_bridge_support/` are complete project trees with ModAVD changes. Instructions inside `src/`, including nested `AGENTS.md` files, come from upstream. If they conflict, follow this repository’s root instructions.
- `upstream.json` pins the commits of the upstream packaging tools and translator. The commit of `native_bridge_support` is pinned in `NATIVE_BRIDGE_PIN` in `scripts/component.py`; when you change the commit of the packaging tools, it has to match the android17 entry in their `config/versions.json`, or the build stops before installing the source.
- `scripts/` has the scripts that pack the component, check its hashes and release it, with their tests.
- `bench/` has tools that measure speed and check floating-point results. They are not part of the component, and they are under AGPL-3.0-or-later, unlike the rest of the repository.

## Editing the source

Edit the corresponding project under `src/`. Keep its upstream license notices. For a new upstream revision, apply the old-to-new diff to that tree, resolve conflicts and update its pin ([instructions](README.en.md#changing-the-source-or-updating-upstream)). CI generates the binary hashes; do not commit them. For a source-only reorganization, `built-SHA256SUMS` must be the same in the runs before and after it. When a built file is added or removed, update `component-files.txt`.

## Fixing errors and improving performance

**Function first, performance second.** Results have to be right and apps have to run before speed matters.

- **A fix may make things slower, but by no more than 5%.** Compared with main before the merge, no workload in `bench/` and no cold start of a real game may be more than 5% slower.
  - The `perf` job in CI measures the workloads in `bench/gate/` by itself. On main it compares with the last released component. It does not block merging, but main is not released automatically while it is more than 5% slower than the last released component. How to read the report is in [bench/README.en.md](bench/README.en.md#speed-check-in-ci).
  - Only PRs that change generated code or a hot path of the runtime need measuring. Alternate the old and the new component over several rounds and put the results in the PR. If you only changed tests, documentation or a path that is rarely taken, say in one sentence why there is nothing to measure.
  - A small loop of just the fixed instruction may slow down more, but say in the PR by how much and open an issue to follow up.
  - If it is more than 5%, first keep a fast path for ordinary inputs. If that is not enough and the fix cannot wait, a maintainer decides.
  - Compared with the last released component, the total may not exceed 5% either. CI checks that before it releases.
  - That is checked here, when this component is released. The ModAVD package takes the latest released version as it is: it does not measure its speed again and does not wait for fixes that are not released yet.
- **An optimization must not leave anything incomplete.** Do not remove instructions or interfaces that are supported, do not disable tests, and do not trade correct results for speed.
- Known translation errors and their progress are in ModAVD/ModAVD#1018. When you fix one, delete its entries from the known-error lists under `tests/` in the same PR, based on measured results. Do not change expected values or loosen a comparison.
- **The known-error lists may only get shorter.** An optimization or a fix that adds an entry to any of them cannot be merged. The one exception is a new test that finds an error which was already there: record it exactly as measured and add it to ModAVD/ModAVD#1018.
- Performance work continues once all four of these hold. An area that meets them first can go ahead first:
  1. The full test suite is green on main.
  2. With default settings (FPCR=0), no instruction that the guest HWCAP announces gives a wrong number in `lite-translate-or-interpret` or `two-gear`, and startup, signals and common system calls have no known error that would break an app.
  3. There are tests for what optimizations break most easily: memory ordering, apps that rewrite their own code, signals arriving at any moment, and JNI.
  4. There is a performance baseline: the workloads in `bench/` plus the cold start time of a real game. Every performance PR includes a comparison with it.
- These do not block performance work and can be fixed along the way: instructions that are not announced (FP16, FCMA, BF16, SME and others), differences only in FPSR / NZCV or in how a NaN is represented, errors in non-default rounding modes, and Android interfaces that are not tested yet.

## Test it yourself before you hand it in

- This needs no build: `python3 -B -I -X utf8 -m unittest discover -s scripts -p 'test_*.py' -v`. It checks pin validation, clean source replacement and bundle hashes. On Windows use `python` instead of `python3`. If you changed `bench/workloads/android.py`, also run `python3 -B -I bench/workloads/test_android.py`.
- If you changed component code or the upstream version, test the component built by CI on an instance, as described in [bench/README.en.md](bench/README.en.md). That only measures CPU translation speed, so run games as well. Say in the PR what you tested and how it went.
- Merged changes are released automatically, so finish testing with a real game before the merge. A PR that changes `src/`, `upstream.json` or `component-files.txt` needs a line in its description that starts with `Game test:` and says which game ran on the component of which commit and how it went, or why none is needed. Without it the `game-test` check fails; after adding it, run that job again.
- CI has no privacy scan. Before you push, scan with the script from ModAVD: `python <ModAVD repository>/scripts/privacy.py .`.
- PRs are merged through the merge queue, which requires only the summary check `all-checks`; when you add a job to `ci.yml`, add it to the `needs` of `all-checks` too.
- On a PR, only the quick checks that take a few minutes start on their own. Building the component and everything after it waits until a member of `core-contributors` or `maintainers` in the ModAVD organization approves `full-ci` with "Review deployments" on the run page. `all-checks` does not pass before that, and every push needs a new approval. Get the quick checks green and the PR ready before you ask for one. AI tools do not approve unless a member has clearly told them to. The merge queue, main and the weekly run need no approval.

## Issues and releases

- Open issues in [ModAVD/ModAVD](https://github.com/ModAVD/ModAVD/issues), not here. Name the issue on a line of its own in the PR description, `Refs ModAVD/ModAVD#<number>`, and do not write `Fixes` or `Closes`.
- A change users can see comes with `changelog.d/<name>.<feat|fix|change|remove>.md`, exactly two lines: Chinese, then English. CI checks the format and the length; the rules are in [changelog.d/README.md](changelog.d/README.md).
- Once the checks of main have passed and the merge queue is empty, CI creates a `vX.Y.Z` tag and publishes the release, see [Releasing](README.en.md#releasing). There is no version number to change and no tag to push by hand. A tag cannot be changed or deleted once it exists.
