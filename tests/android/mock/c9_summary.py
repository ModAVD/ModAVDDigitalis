#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""CI-only independent aggregation of all C9 ordinary candidate receipts."""
import argparse
import collections
import json
from pathlib import Path
import sys
HERE=Path(__file__).resolve().parent
sys.path.insert(0,str(HERE))
from c9_receipts import GROUPS, read_plan, validate_manifest, parse, negative_ok, d12_verdicts
from d12_known import ACCEPTED


def summarize(root,inventory):
    all_keys=set()
    bad=[]
    total=collections.Counter()
    for group in GROUPS:
        directory=root/f"android-c9-results-{group}"
        try:
            plan=validate_manifest(read_plan(directory/"manifest.json"),group,inventory)
            rows=json.loads((directory/"results.json").read_text())
            by_key={row["entry"]:row for row in rows}
            if len(by_key)!=len(rows) or by_key.keys()!=plan["cases"].keys():
                raise ValueError(f"{group}: missing/extra results")
            if all_keys & set(by_key):
                raise ValueError(f"{group}: cross-group duplicate keys")
            all_keys.update(by_key)
            count=collections.Counter()
            verdicts=d12_verdicts(directory,plan,by_key)
            for key,row in sorted(by_key.items()):
                if verdicts.get(key)=="known-wrong":
                    # The raw output still has exactly the registered error.
                    count["known-wrong"]+=1
                    continue
                if key in verdicts and verdicts[key] not in ACCEPTED:
                    count[verdicts[key]]+=1
                    bad.append(f"{group}:{key}: {verdicts[key]}")
                    continue
                spec=plan["cases"][key]
                raw=(directory/(spec["test"]+".txt")).read_text()
                if row["status"]=="error":
                    count["error"]+=1
                    bad.append(f"{group}:{key}: {row.get('diagnostic','no terminal receipt')}")
                    continue
                try:
                    actual=parse(raw,key,spec,row["exit"])
                    if actual!=row: raise ValueError("stored/raw disagree")
                    count[row["status"]]+=1
                    if row["status"]=="mismatch":
                        print(f"{key}: expected={row['expected']} actual={row['actual']}")
                        bad.append(f"{group}:{key}: exact value mismatch")
                    elif row["status"]=="unsupported":
                        # The actual original wrapper returned null; no
                        # success or error credit. Registry remains pending.
                        print(f"{key}: actual original lookup returned null, calls={row['lookup_counts']}")
                except (ValueError,KeyError) as error:
                    count["error"]+=1;bad.append(f"{group}:{key}: {error}")
            neg=json.loads((directory/"negative.json").read_text())
            by_neg={row["entry"]:row for row in neg}
            if by_neg.keys()!=plan["negative"].keys() or len(by_neg)!=len(neg):
                bad.append(f"{group}: missing/extra actual negative GTests")
            for key,spec in plan["negative"].items():
                row=by_neg.get(key)
                if not row or not negative_ok(row,spec):
                    bad.append(f"{group}:{key}: incorrect actual control failure")
                    continue
                raw=(directory/(spec["test"]+".txt")).read_text()
                if parse(raw,key,spec,row["exit"])!=row:
                    bad.append(f"{group}:{key}: control stored/raw disagree")
            total.update(count)
            print(f"{group}: {dict(count)}; actual negative GTests={len(by_neg)}")
        except (ValueError,KeyError,OSError) as exc:
            bad.append(f"{group}: {exc}")
    from c9_jni import cases as jni_cases
    from c9_procs import cases as proc_cases, GROUPS as PROC_GROUPS
    expected=set(jni_cases()).union(*(set(proc_cases(g)) for g in PROC_GROUPS))
    if all_keys!=expected: bad.append(f"Candidate union missing={len(expected-all_keys)} extra={len(all_keys-expected)}")
    print(f"C9 measurement: {len(all_keys)} / {len(expected)} candidates; {dict(total)}")
    # The first full run had two genuine value differences. The retest
    # after their ordinary usage-argument correction must establish all
    # exact values, not just absence of mismatches among non-null lookups.
    # Only D12 cases can be known wrong, and those stay pending.
    accounted = total.get("observed", 0) + total.get("known-wrong", 0)
    if accounted != len(expected):
        bad.append(f"C9 exact observed values {total.get('observed', 0)} / {len(expected)}")
    print("Only all exact fresh raw values can satisfy the retest; declaration is not evidence.")
    for failure in bad: print(failure,file=sys.stderr)
    return bool(bad)


if __name__=="__main__":
    p=argparse.ArgumentParser(description=__doc__)
    p.add_argument("root",type=Path);p.add_argument("inventory",type=Path)
    a=p.parse_args()
    raise SystemExit(summarize(a.root,a.inventory))
