#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""CI-only C10 independent candidate receipts; never register a new key."""
import argparse
import collections
from concurrent.futures import ThreadPoolExecutor
import json
import os
from pathlib import Path
import re
import subprocess as sp
import sys

HERE=Path(__file__).resolve().parent
sys.path.insert(0,str(HERE))
from c10_prepare import GROUPS, case_specs, negative_specs, validate_catalog

HEX=re.compile(r"(?:[0-9a-f]{1,16},)+")


def read_plan(path, group, inventory=None):
    plan=json.loads(path.read_text())
    if plan["cases"]!=case_specs(group) or plan["negative"]!=negative_specs(group):
        raise ValueError(f"{group}: candidate or actual-control list changed")
    hashes=plan["fixture_sha256"]
    if not hashes or any(not re.fullmatch(r"[a-f0-9]{64}",v) for v in hashes.values()):
        raise ValueError(f"{group}: missing fixture-source hashes")
    if inventory is not None:
        required=set(inventory.read_text().splitlines())
        if not set(plan["cases"])<=required:
            raise ValueError(f"{group}: candidate not in actual product inventory")
    tests=[s["test"] for s in (*plan["cases"].values(),*plan["negative"].values())]
    if len(tests)!=len(set(tests)):
        raise ValueError(f"{group}: duplicate test identity")
    return plan


def parse(raw,key,spec,exit_code):
    vectors={}
    for line in raw.splitlines():
        if not line.startswith("C10\t"):
            continue
        cols=line.split("\t")
        if (len(cols)!=5 or cols[1]!=key or not cols[2].isdigit() or
                int(cols[2]) in vectors or not 0<=int(cols[2])<spec["vectors"]):
            raise ValueError(f"{key}: extra, malformed or duplicate C10 vector")
        if not all(HEX.fullmatch(v) for v in cols[3:]):
            raise ValueError(f"{key}: malformed typed values")
        pair=[[int(v,16) for v in s[:-1].split(",")] for s in cols[3:]]
        if any(not v or v[0]!=len(v)-1 or len(v)>65536 for v in pair):
            raise ValueError(f"{key}: typed value word count")
        vectors[int(cols[2])]=pair
    if set(vectors)!=set(range(spec["vectors"])):
        raise ValueError(f"{key}: missing real vectors")
    expected,actual=([vectors[i][j] for i in range(spec["vectors"])] for j in (0,1))
    ok=bool(re.search(r"^\[\s*OK\s*\] "+re.escape(spec["test"])+r" \(",raw,re.M))
    fail=bool(re.search(r"^\[\s*FAILED\s*\] "+re.escape(spec["test"])+r" \(",raw,re.M))
    if expected==actual and exit_code==0 and ok:
        status="observed"
    elif expected!=actual and exit_code==1 and fail:
        # A null lookup, wrapper not entered, or missing actual fake call
        # is not an observed numerical disagreement. Preserve the receipt
        # but keep it independently unexecuted/pending.
        entered=all(len(v)>12 and v[5]==1 and v[11]>0 and v[12]==1 for v in actual)
        status="mismatch" if entered else "not-executed"
    else:
        raise ValueError(f"{key}: inconsistent actual GTest exit/receipt ({exit_code})")
    return {"entry":key,"status":status,"exit":exit_code,"expected":expected,"actual":actual}


def negative_ok(row,spec):
    # These are actual changes to the owned guest inputs (a valid scalar
    # member, an ordinary array element, or the length of a legal chain).
    # All real vectors must have terminated with an actual GTest failure.
    # A missing callback, crash, timeout or fabricated receipt is no pass.
    if (row.get("status")!="mismatch" or row.get("exit")!=1 or
            len(row.get("expected",[]))!=spec["vectors"] or
            len(row.get("actual",[]))!=spec["vectors"]):
        return False
    # The receipt prefix is the exact real lookup/wrapper/return entry.
    # Require it to agree, then compare the independently delimited host
    # values; a changed guest memory cell alone cannot satisfy a control.
    for expected,actual in zip(row["expected"],row["actual"]):
        host_size=11
        if min(len(expected),len(actual))<=host_size+1 or expected[1:host_size]!=actual[1:host_size]:
            return False
        end_e=host_size+1+expected[host_size]
        end_a=host_size+1+actual[host_size]
        if not (host_size+1<end_e<=len(expected) and host_size+1<end_a<=len(actual)):
            return False
        if expected[host_size+1]!=1 or actual[host_size+1]!=1:
            return False
        if expected[host_size+1:end_e]==actual[host_size+1:end_a]:
            return False
    return True


def run(root,manifest,out,group,inventory):
    plan=read_plan(manifest,group,inventory)
    out.mkdir(parents=True,exist_ok=True)
    (out/"manifest.json").write_text(json.dumps(plan,indent=2)+"\n")
    binary=root/"bin/berberis_arm64_host_tests"
    env=dict(os.environ,LD_LIBRARY_PATH=str(root/"lib64"))
    def one(item):
        key,spec=item
        log=out/(spec["test"]+".txt")
        try:
            proc=sp.run([str(binary),"--gtest_color=no","--gtest_also_run_disabled_tests",
                         "--gtest_filter="+spec["test"]],cwd=binary.parent,env=env,
                        text=True,errors="replace",stdout=sp.PIPE,stderr=sp.STDOUT,timeout=60)
            log.write_text(proc.stdout)
            return parse(proc.stdout,key,spec,proc.returncode)
        except (ValueError,OSError,sp.SubprocessError) as exc:
            if not log.is_file():
                prefix=getattr(exc,"output",None) or ""
                if isinstance(prefix,bytes):prefix=prefix.decode(errors="replace")
                log.write_text(prefix+"\n"+str(exc))
            return {"entry":key,"status":"error","diagnostic":str(exc)}
    with ThreadPoolExecutor(max_workers=4) as pool:
        rows=list(pool.map(one,sorted(plan["cases"].items())))
    controls=[one(x) for x in sorted(plan["negative"].items())]
    (out/"results.json").write_text(json.dumps(rows,indent=2)+"\n")
    (out/"negative.json").write_text(json.dumps(controls,indent=2)+"\n")
    counts=collections.Counter(r["status"] for r in rows)
    print(group,"C10 candidate measurements:",dict(counts))
    for row in rows:
        if row["status"]!="observed":
            print(row["entry"],row["status"],row.get("diagnostic","raw structured values differ"))
    controls_ok=all(negative_ok(r,plan["negative"][r["entry"]]) for r in controls)
    print(group,"Actual changed-input controls:",sum(negative_ok(r,plan["negative"][r["entry"]]) for r in controls),"/",len(controls))
    return not controls_ok or any(k!="observed" for k in counts)


def summary(root,inventory):
    seen=set()
    totals=collections.Counter()
    errors=[]
    for group in GROUPS:
        d=root/f"android-c10-results-{group}"
        try:
            plan=read_plan(d/"manifest.json",group,inventory)
            for filename,expected,control in (("results.json",plan["cases"],False),
                                               ("negative.json",plan["negative"],True)):
                rows=json.loads((d/filename).read_text())
                got={r["entry"]:r for r in rows}
                if len(got)!=len(rows) or set(got)!=set(expected):
                    raise ValueError(f"{group}: missing/extra {filename} entries")
                for key,spec in expected.items():
                    row=got[key]
                    if not control:
                        if key in seen: raise ValueError(f"Duplicate cross-group result {key}")
                        seen.add(key);totals[row["status"]]+=1
                    if row["status"]=="error":
                        errors.append(f"{key}: {row.get('diagnostic','no terminal result')}")
                        continue
                    fresh=parse((d/(spec["test"]+".txt")).read_text(),key,spec,row["exit"])
                    if fresh!=row:
                        errors.append(f"{key}: raw and stored disagree")
                    elif control and not negative_ok(fresh,spec):
                        errors.append(f"{key}: wrong actual negative result")
                    elif not control and fresh["status"]!="observed":
                        errors.append(f"{key}: {fresh['status']}")
                        print(key,"expected",fresh["expected"],"actual",fresh["actual"])
            print(group,"independent raw verification complete")
        except (ValueError,OSError,KeyError) as exc:
            errors.append(f"{group}: {exc}")
    expected=set().union(*(set(case_specs(g)) for g in GROUPS))
    if seen!=expected:errors.append(f"Candidate union missing={len(expected-seen)} extra={len(seen-expected)}")
    print("C10 first measurement",len(seen),"/",len(expected),dict(totals))
    print("New C10 candidates remain pending; actual mismatches/errors are not passes.")
    for error in errors:print(error,file=sys.stderr)
    return bool(errors)


if __name__=="__main__":
    p=argparse.ArgumentParser(description=__doc__)
    sub=p.add_subparsers(dest="action",required=True)
    r=sub.add_parser("run");r.add_argument("root",type=Path);r.add_argument("manifest",type=Path)
    r.add_argument("out",type=Path);r.add_argument("--group",choices=GROUPS,required=True)
    r.add_argument("--inventory",type=Path,required=True)
    s=sub.add_parser("summary");s.add_argument("root",type=Path);s.add_argument("inventory",type=Path)
    a=p.parse_args()
    validate_catalog()
    code=run(a.root.resolve(),a.manifest,a.out,a.group,a.inventory) if a.action=="run" else summary(a.root,a.inventory)
    raise SystemExit(code)
