# SPDX-License-Identifier: Apache-2.0
"""Prove the production backlog gate rejects even one missing entry."""
import argparse
import sys
from pathlib import Path
sys.path.insert(0,str(Path(__file__).resolve().parent))
import oracle, word_lists
from tempfile import TemporaryDirectory
import shutil

# This runs only inside GitHub's disposable job checkout. Keep the actual lists
# in memory and restore them even on failure. The ordinary gate is called.
parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument("corpus", type=Path)
args = parser.parse_args()
corpus=oracle.read_corpus(args.corpus)
def rejected(name,change):
    path=oracle.HERE/name
    prior=path.read_bytes()
    try:
        path.write_bytes(change(prior.splitlines(keepends=True)))
        try:
            oracle.inventory_check(corpus,None)
        except ValueError as exc:
            return str(exc)
        raise RuntimeError(f"changed {name} unexpectedly passed")
    finally:
        path.write_bytes(prior)


def without_first(lines):
    rows=[i for i,line in enumerate(lines) if not line.startswith(b"#")]
    if len(rows)<2: raise ValueError("negative control needs an entry")
    return b"".join(lines[:rows[0]]+lines[rows[0]+1:])


pending=oracle.read_corpus(oracle.HERE/"not-yet-tested.txt",allow_empty=True)
for name in (*(["not-yet-tested.txt"] if len(pending)>1 else []),"not-tested.tsv","covered-elsewhere.tsv"):
    # The last list has one word, so it needs no second one to stay readable.
    change=without_first if name!="covered-elsewhere.tsv" else lambda lines:b"".join(l for l in lines if l.startswith(b"#"))
    message=rejected(name,change)
    if "missing-not-listed=['" not in message: raise ValueError(f"{name}: {message}")
    print(f"negative control: word dropped from {name} rejected")
word,mnemonic=next(iter(word_lists.scope(word_lists.not_tested(),"corpus").items()))
message=rejected("not-yet-tested.txt",lambda lines:b"".join(lines)+f"{word} {mnemonic}\n".encode())
if "listed as pending and as not tested" not in message: raise ValueError(message)
print("negative control: word listed as pending and as not tested rejected")
