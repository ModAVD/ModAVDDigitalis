#!/usr/bin/env python3
"""Verified CI cache for a pinned Clang input."""
import argparse
from pathlib import Path
import subprocess
import sys

PROJECT = "prebuilts/clang/host/linux-x86"
COMMIT = "29182889399818f97baa65ea238c80e8117981eb"
SPARSE = ("cone", ["soong", "clang-r584948b", "clang-stable", "llvm-binutils-stable"])
# Independent cold fetch from the pinned upstream Git repository:
# https://github.com/ModAVD/ModAVDDigitalis/actions/runs/52527538732
DIGEST = "da92fb52591edd8491e970d7c161181a80e0469c6bee1c91dca29eab23e41d3f"


def verify(tree):
    if tree.is_symlink() or not tree.is_dir():
        raise SystemExit("Clang cache directory missing or invalid")
    result = subprocess.run(
        ["bash", "-e", "-o", "pipefail", "-c",
         r"{ LC_ALL=C find . -printf '%y %m %P %l\n' | LC_ALL=C sort; "
         r"find . -type f -print0 | LC_ALL=C sort -z | xargs -0 sha256sum; } "
         r"| sha256sum | cut -d' ' -f1"],
        cwd=tree, check=True, capture_output=True, text=True,
    ).stdout.strip()
    if result != DIGEST:
        raise SystemExit(f"Clang cache integrity mismatch: {result}; expected {DIGEST}")
    print(f"Verified fixed Clang input: {result}", flush=True)


def fetch_with_cache(packaging, top, android, translator):
    # Retain the pinned upstream fetcher's bootstrap, sparse resolution, parallel
    # scheduling, link materialization and source receipts. Skip just one project.
    sys.path.insert(0, str(packaging / "scripts"))
    import fetch_source
    import lock

    original = fetch_source.fetch_project

    def fetch_project(tree_top, project, clang_versions, rust_versions):
        if project["path"] != PROJECT:
            return original(tree_top, project, clang_versions, rust_versions)
        if (project["commit"] != COMMIT
                or lock.resolve_sparse(project, clang_versions, rust_versions) != SPARSE):
            raise SystemExit("Clang cache does not match the actual upstream inputs")
        tree = tree_top / PROJECT
        try:
            verify(tree)
        except (SystemExit, OSError, subprocess.CalledProcessError):
            print("::warning::Clang cache validation failed; fetching pinned upstream instead.",
                  flush=True)
            if tree.is_symlink() or (tree.exists() and not tree.is_dir()):
                tree.unlink()
            original(tree_top, project, clang_versions, rust_versions)
            verify(tree)

    fetch_source.fetch_project = fetch_project
    fetch_source.main(["--android", android, "--top", str(top), "--jobs", "8",
                       "--bt-ref", translator])


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--top", type=Path, required=True)
    parser.add_argument("--packaging", type=Path)
    parser.add_argument("--android")
    parser.add_argument("--translator")
    args = parser.parse_args()
    if args.packaging is None:
        verify(args.top / PROJECT)
    else:
        if args.android != "android17" or not args.translator:
            parser.error("cached fetch requires the measured Android version and translator pin")
        fetch_with_cache(args.packaging, args.top, args.android, args.translator)
