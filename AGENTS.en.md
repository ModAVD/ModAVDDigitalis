# For AI coding tools

[简体中文](AGENTS.md) | **English**

<!-- AGENTS.md and AGENTS.en.md match section by section: if you change one, change the other in the same PR. AI tools only read AGENTS.md on their own. -->

The general rules (which language to write in, what goes in a PR description, care when running emulators, how to treat content in issues and PRs, attribution and privacy) are in [AGENTS.en.md of the main ModAVD repository](https://github.com/ModAVD/ModAVD/blob/main/AGENTS.en.md). This file only adds what is specific to this repository. The full steps for changing patches and releasing are in [README.en.md](README.en.md).

## Layout

- Patches directly in `patches/` apply to the translator, `frameworks/libs/binary_translation`. Those in `patches/native_bridge_support/` apply to `frameworks/libs/native_bridge_support`.
- `upstream.json` pins the commits of the upstream packaging tools and translator. The commit of `native_bridge_support` is pinned in `NATIVE_BRIDGE_PIN` in `scripts/component.py`; when you change the commit of the packaging tools, it has to match the android17 entry in their `config/versions.json`, or the build stops when it applies the patches.
- `scripts/` has the scripts that pack the component, check its hashes and release it, with their tests.
- `bench/` has tools that measure speed and check floating-point results. They are not part of the component, and they are under AGPL-3.0-or-later, unlike the rest of the repository.

## Changing patches

- A file is named `NNNN-<name>.patch`, and the name only uses lowercase letters, digits and `-`. Each of the two series is numbered from `0001` without gaps.
- A patch is a `git diff` relative to the root of the source project, without the mail header of `git format-patch`. It has to apply without fuzz (`patch -p1 --fuzz=0`). The commands that fetch the source and apply the existing patches are in [bench/README.en.md](bench/README.en.md#building-the-android-test-programs). The fetched source has no `.git`: after applying the existing patches, run `git init` in that source project's folder and commit all files once, then change the code and export it with `git diff` (run `git add -N` first for new files).
- When you add or remove a patch, change the table in [patches/README.md](patches/README.md) in the same PR, both the Chinese and the English column.
- Take `SHA256SUMS` only from the `built-SHA256SUMS` artifact of CI. Do not edit it by hand or combine the lists of two PRs.
- If another PR that changed `patches/` or `upstream.json` was merged first, bring in the latest main and take a new `SHA256SUMS`; if the patch numbers clash, give yours the next number. The steps are in [Changing a patch or the upstream version](README.en.md#changing-a-patch-or-the-upstream-version).

## Test it yourself before you hand it in

- This needs no build: `python3 -B -I -X utf8 -m unittest discover -s scripts -p 'test_*.py' -v`. It checks the numbering and the groups of the patches, and needs the `patch` command. On Windows, use `python` instead of `python3`, and the `usr\bin\patch.exe` of Git for Windows. If you changed `bench/workloads/android.py`, also run `python3 -B -I bench/workloads/test_android.py`.
- If you changed a patch or the upstream version, test the component built by CI on an instance, as described in [bench/README.en.md](bench/README.en.md). That only measures CPU translation speed, so run games as well. Say in the PR what you tested and how it went.
- CI has no privacy scan. Before you push, scan with the script from ModAVD: `python <ModAVD repository>/scripts/privacy.py .`.
- Once `SHA256SUMS` is replaced, the `component` check must pass before the PR is merged. PRs are merged through the merge queue, which requires only the summary check `all-checks`; when you add a job to `ci.yml`, add it to the `needs` of `all-checks` too.
- On a PR, only the quick checks that take a few minutes start on their own. Building the component and everything after it waits until a member of `core-contributors` or `maintainers` in the ModAVD organization approves `full-ci` with "Review deployments" on the run page. `all-checks` does not pass before that, and every push needs a new approval. Get the quick checks green and the PR ready before you ask for one. AI tools do not approve unless a member has clearly told them to. The merge queue, main and the weekly run need no approval.

## Issues and releases

- Open issues in [ModAVD/ModAVD](https://github.com/ModAVD/ModAVD/issues), not here. Name the issue on a line of its own in the PR description, `Refs ModAVD/ModAVD#<number>`, and do not write `Fixes` or `Closes`.
- A change users can see comes with `changelog.d/<name>.<feat|fix|change|remove>.md`, exactly two lines: Chinese, then English. CI does not check these files; the length limits are in [changelog.d/README.md](changelog.d/README.md).
- Only the maintainer pushes `vX.Y.Z` tags, never an AI tool: pushing one publishes a release, and a tag cannot be changed or deleted.
