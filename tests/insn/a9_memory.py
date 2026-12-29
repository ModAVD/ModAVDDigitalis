# SPDX-License-Identifier: Apache-2.0
"""A9 coverage roster. An entry here schedules measurement; it is not an allowance."""
import csv
import hashlib
import re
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


# Current first-round ordinary, full-record return receipts only.
# No wildcard, fault-only, or single-reference allowance.
RETURN_WORDS={w for w in OFFSET if ROSTER[w]["previous_reason"]==
              "both-independent-references-SIGILL-guest-returned-value"}
MODES=("interpret-only","lite-translate-or-interpret","two-gear")
with Path(__file__).with_name("memory-a9-known-returns.tsv").open(encoding="utf-8",newline="") as stream:
    reader=csv.DictReader(stream,delimiter="\t")
    if reader.fieldnames!=["word","mode","input_sha256","return_sha256","run"]:
        raise ValueError("invalid A9 exact return registry")
    reviewed=list(reader)
KNOWN_RETURNS={(r["word"],r["mode"]):r for r in reviewed}
if (len(RETURN_WORDS)!=17 or len(reviewed)!=len(KNOWN_RETURNS) or
        set(KNOWN_RETURNS)!={(w,m) for w in RETURN_WORDS for m in MODES} or
        any(r["run"]!="52516199862" or any(not re.fullmatch(r"[a-f0-9]{64}",r[k])
            for k in ("input_sha256","return_sha256")) for r in reviewed)):
    raise ValueError("invalid A9 exact return inventory")


def matches_return(word,mode,row,record_size,expected=None):
    known=expected if expected is not None else KNOWN_RETURNS.get((word,mode))
    if (known is None or row.get("source")!="native+qemu-undefined" or
            row.get("signal") is not None or row.get("a9_input_sha256")!=known["input_sha256"] or
            row.get("a9_return_sha256")!=known["return_sha256"]):
        return False
    try:
        record=bytes.fromhex(row.get("actual_result",""))
    except (TypeError,ValueError):
        return False
    return len(record)==record_size and hashlib.sha256(record).hexdigest()==known["return_sha256"]


# Current cohort has only distinct 64-bit index operands with the original
# alternating data offsets. Do not silently include other operand classes
# under this measured pattern.
if any((int(w,16)>>13&7) not in (3,7) or
       (int(w,16)>>16&31) in (31,int(w,16)>>5&31) for w in INDEX):
    raise ValueError("A9 index cohort changed; specify its ordinary fixture expectation")


def phase_plan(word,count):
    if word not in INDEX or count<6:
        raise ValueError("unexpected A9 phased input set")
    return [("positive",0,list(range(0,count,2)),("lite","heavy")),
            ("mixed",1,list(range(count)),("lite","heavy","lite","heavy"))]


def matching_regions(records,tiers):
    return (len(records)==len(tiers) and tuple(r.get("tier") for r in records)==tiers and
            all(r.get("published") is True and r.get("covers_target") is True and
                isinstance(r.get("guest_bytes"),int) and r["guest_bytes"]>=12 for r in records))


def complete_phases(word,count,warm_count,phases):
    plan=phase_plan(word,count)
    if len(phases)!=len(plan):
        return False
    for stage,(name,warm_case,indices,tiers) in zip(phases,plan):
        paths=stage.get("paths",[])
        digest=stage.get("expected_sha256","")
        if (stage.get("phase")!=name or stage.get("warm_case")!=warm_case or
                stage.get("indices")!=indices or stage.get("warm_count")!=warm_count or
                stage.get("published_before") is not True or
                not matching_regions(stage.get("before",[]),tiers) or
                not matching_regions(stage.get("after",[]),tiers) or
                len(paths)!=len(indices) or any(p.get("path")!="H" or p.get("error") is not None or
                    p.get("heavy") is not True or p.get("lite") is not False or p.get("interpreted")!=0
                    for p in paths) or stage.get("byte_equal") is not True or
                not re.fullmatch(r"[a-f0-9]{64}",digest) or stage.get("actual_sha256")!=digest):
            return False
    return True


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
