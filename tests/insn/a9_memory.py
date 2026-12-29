# SPDX-License-Identifier: Apache-2.0
"""A9 coverage roster. An entry here schedules measurement; it is not an allowance."""
import csv
from collections import Counter
from pathlib import Path

with Path(__file__).with_name("memory-a9.tsv").open(encoding="utf-8", newline="") as stream:
    reader = csv.DictReader(stream, delimiter="\t")
    if reader.fieldnames != ["word", "name", "category", "previous_reason", "scope"]:
        raise ValueError("invalid A9 roster header")
    rows = list(reader)
ROSTER = {r["word"]: r for r in rows}
INDEX = {w for w, r in ROSTER.items() if r["category"] == "mem-index"}
OFFSET = set(ROSTER) - INDEX
if (len(ROSTER) != len(rows) or len(INDEX) != 228 or len(OFFSET) != 45 or
        Counter(r["scope"] for r in rows) != {"corpus": 241, "synthetic": 32} or
        any((int(w,16) & 0x3b200c00) != 0x38200800 for w in INDEX) or
        any(r["category"] != "mem-offset" or r["name"] not in {"ldapur","stlur"} or
            not (int(w,16) & (1 << 26)) for w,r in ROSTER.items() if w in OFFSET)):
    raise ValueError("unexpected A9 baseline cohort; review rather than silently dropping a row")


def direct_path(mode, path):
    return {"interpret-only": "I", "lite-translate-or-interpret": "L", "two-gear": "H"}[mode] == path


def capability(word, caps):
    # All selected offset words are the SIMD/FP unscaled LRCPC3 forms, not
    # the scalar LRCPC2 forms. They require Linux HWCAP2_LRCPC3 (bit 46).
    # Read actual guest auxv; absent AT_HWCAP2 is unknown, not zero.
    if word in OFFSET:
        required = (("asimd",0,1), ("lrcpc3",1,46))
    elif word in INDEX:
        required = (("asimd",0,1),) if int(word,16) & (1 << 26) else ()
    else:
        raise ValueError("capability requested outside the A9 cohort")
    if not required:
        return "base integer", "base"
    names = "+".join(name for name,_,_ in required)
    if not caps or "error" in caps:
        return names, "unknown"
    if any(caps["presence"] & (1 << index) and not caps["hwcap"][index] & (1 << bit)
           for _,index,bit in required):
        return names, "not advertised"
    if any(not caps["presence"] & (1 << index) for _,index,_ in required):
        return names, "unknown"
    return names, "advertised"
