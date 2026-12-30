# SPDX-License-Identifier: Apache-2.0
"""Encodings outside the comparison plan: not tested on purpose, or run by another suite.

Together with the plan and not-yet-tested.txt they must be exactly the corpus, each word once.
"""
from pathlib import Path
import re

HERE = Path(__file__).resolve().parent
SCOPES = {"corpus", "synthetic", "scenario"}


def table(path, columns):
    rows = []
    for line in path.read_text(encoding="utf-8").splitlines():
        if not line or line.startswith("#"):
            continue
        cols = line.split("\t")
        if len(cols) != columns or not all(col.strip() == col and col for col in cols):
            raise ValueError(f"{path.name}: malformed row: {line}")
        rows.append(cols)
    return rows


def not_tested(path=None):
    """word or category/scenario -> (name, scope, reason)."""
    result = {}
    for item, name, scope, reason in table(path or HERE / "not-tested.tsv", 4):
        pattern = r"mem-[a-z]+/[a-z0-9-]+" if scope == "scenario" else r"[0-9a-f]{8}"
        if scope not in SCOPES or item in result or not re.fullmatch(pattern, item):
            raise ValueError(f"not-tested.tsv: invalid or duplicate item: {item}")
        result[item] = (name, scope, reason)
    return result


def elsewhere(path=None):
    """word -> (name, program case that runs it, CI run)."""
    result = {}
    for word, name, case, run, _ in table(path or HERE / "covered-elsewhere.tsv", 5):
        if word in result or not re.fullmatch(r"[0-9a-f]{8}", word) or not re.fullmatch(r"[0-9]{8,}", run):
            raise ValueError(f"covered-elsewhere.tsv: invalid or duplicate word: {word}")
        result[word] = (name, case, run)
    return result


def scope(rows, wanted):
    return {item: name for item, (name, kind, _) in rows.items() if kind == wanted}


def check_partition(untested, pending, excluded, covered):
    """untested: every corpus word the plan does not schedule. All arguments are word -> name."""
    groups = {"pending": pending, "not tested": excluded, "covered elsewhere": covered}
    for left, right in (("pending", "not tested"), ("pending", "covered elsewhere"),
                        ("not tested", "covered elsewhere")):
        if both := groups[left].keys() & groups[right].keys():
            raise ValueError(f"listed as {left} and as {right}: {sorted(both)[:20]}")
    listed = {**pending, **excluded, **covered}
    if listed != untested:
        raise ValueError(f"missing-not-listed={sorted(set(untested)-set(listed))[:20]} "
                         f"tested-but-listed={sorted(set(listed)-set(untested))[:20]} "
                         f"other-name={sorted(w for w in listed.keys() & untested.keys() if listed[w]!=untested[w])[:20]}")


def check_transition(pending, base_pending, excluded, base_excluded, covered=None, base_covered=None):
    """Compared with the baseline, the pending list only shrinks, and only words that were not tested
    before can become excluded or covered elsewhere: a tested word cannot leave the plan this way."""
    covered, base_covered = covered or {}, base_covered or {}
    open_before = {**base_covered, **base_excluded, **base_pending}
    grown = {w: n for w, n in pending.items() if open_before.get(w) != n}
    if grown:
        raise ValueError(f"pending list grew or changed: {sorted(grown)[:20]}")
    dropped = (excluded.keys() | covered.keys()) - open_before.keys()
    if dropped:
        raise ValueError(f"tested before, now not run here: {sorted(dropped)[:20]}")


def deferred(path=None):
    """Generated words (not in the corpus) without a complete result: word -> (name, reason)."""
    result = {}
    for line in (path or HERE / "deferred-encodings.txt").read_text(encoding="utf-8").splitlines():
        if not line or line.startswith("#"):
            continue
        word, name, reason = line.split(maxsplit=2)
        if word in result:
            raise ValueError(f"deferred-encodings.txt: duplicate word {word}")
        result[word] = (name, reason)
    return result


def check_synthetic_transition(excluded, base_excluded, base_deferred):
    dropped = excluded.keys() - base_excluded.keys() - base_deferred.keys()
    if dropped:
        raise ValueError(f"tested before, now not run here: {sorted(dropped)[:20]}")
