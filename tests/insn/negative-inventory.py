# SPDX-License-Identifier: Apache-2.0
"""Prove the production backlog gate rejects even one missing entry."""
import argparse
import sys
from pathlib import Path
sys.path.insert(0,str(Path(__file__).resolve().parent))
import oracle
from tempfile import TemporaryDirectory
import shutil

# This runs only inside GitHub's disposable job checkout. Keep the actual list
# in memory and restore it even on failure. The ordinary gate is called.
parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument("corpus", type=Path)
args = parser.parse_args()
corpus=oracle.read_corpus(args.corpus)
path=oracle.HERE/"not-yet-tested.txt"
prior=path.read_bytes()
lines=prior.splitlines(keepends=True)
if len(lines)<2: raise ValueError("negative control needs a pending entry")
try:
    path.write_bytes(b"".join(lines[1:]))
    try:
        oracle.inventory_check(corpus,None)
    except ValueError as exc:
        if "missing-not-listed=" not in str(exc):raise
        print("negative control: dropped pending word rejected")
    else:
        raise RuntimeError("backlog omission unexpectedly passed")
finally:
    path.write_bytes(prior)
