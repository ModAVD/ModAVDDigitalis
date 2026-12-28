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

Edit the corresponding project under `src/`. Keep its upstream license notices. For a new upstream revision, apply the old-to-new diff to that tree, resolve conflicts and update its pin ([instructions](README.en.md#changing-the-source-or-updating-upstream)). Only take new binary hashes from the same CI run’s `built-SHA256SUMS`; never assemble them by hand. A source-only reorganization must match the existing hashes.

## Test it yourself before you hand it in

- This needs no build: `python3 -B -I -X utf8 -m unittest discover -s scripts -p 'test_*.py' -v`. It checks pin validation, clean source replacement and bundle hashes. On Windows use `python` instead of `python3`. If you changed `bench/workloads/android.py`, also run `python3 -B -I bench/workloads/test_android.py`.
- If you changed component code or the upstream version, test the component built by CI on an instance, as described in [bench/README.en.md](bench/README.en.md). That only measures CPU translation speed, so run games as well. Say in the PR what you tested and how it went.
- CI has no privacy scan. Before you push, scan with the script from ModAVD: `python <ModAVD repository>/scripts/privacy.py .`.
- Once `SHA256SUMS` is replaced, the `component` check must pass before the PR is merged. PRs are merged through the merge queue, which requires only the summary check `all-checks`; when you add a job to `ci.yml`, add it to the `needs` of `all-checks` too.
- On a PR, only the quick checks that take a few minutes start on their own. Building the component and everything after it waits until a member of `core-contributors` or `maintainers` in the ModAVD organization approves `full-ci` with "Review deployments" on the run page. `all-checks` does not pass before that, and every push needs a new approval. Get the quick checks green and the PR ready before you ask for one. AI tools do not approve unless a member has clearly told them to. The merge queue, main and the weekly run need no approval.

## Issues and releases

- Open issues in [ModAVD/ModAVD](https://github.com/ModAVD/ModAVD/issues), not here. Name the issue on a line of its own in the PR description, `Refs ModAVD/ModAVD#<number>`, and do not write `Fixes` or `Closes`.
- A change users can see comes with `changelog.d/<name>.<feat|fix|change|remove>.md`, exactly two lines: Chinese, then English. CI does not check these files; the length limits are in [changelog.d/README.md](changelog.d/README.md).
- Only the maintainer pushes `vX.Y.Z` tags, never an AI tool: pushing one publishes a release, and a tag cannot be changed or deleted.
