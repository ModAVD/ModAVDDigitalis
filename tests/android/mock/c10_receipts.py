#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""CI-only C10 receipts of the ordinary graphics entries.

Every case is measured in every run. What counts as tested is decided by
checked.txt: coverage.py takes accepted_receipts() for the entries listed there."""
import argparse
import collections
from concurrent.futures import ThreadPoolExecutor
import hashlib
import json
import os
from pathlib import Path
import re
import signal
import subprocess as sp
import sys

HERE=Path(__file__).resolve().parent
sys.path.insert(0,str(HERE))
from c10_prepare import GROUPS, case_specs, names, negative_specs, validate_catalog

HEX=re.compile(r"(?:[0-9a-f]{1,16},)+")
KNOWN_WRONG=HERE/"c10-known-wrong.json"
EVIDENCE=re.compile(r"https://github\.com/ModAVD/ModAVDDigitalis/actions/runs/[1-9][0-9]*(?:/job/[1-9][0-9]*)?")
# Only normal process fault terminations can be explicitly recorded from
# actual measurements. Interruptions, external kills, timeouts, missing
# lookups and malformed receipts are always errors, never accepted waivers.
FAULT_SIGNALS={"SIGABRT","SIGBUS","SIGFPE","SIGILL","SIGSEGV"}


def read_plan(path, group, inventory=None):
    plan=json.loads(path.read_text())
    if plan["cases"]!=case_specs(group) or plan["negative"]!=negative_specs(group):
        raise ValueError(f"{group}: candidate or actual-control list changed")
    hashes=plan["fixture_sha256"]
    if not hashes or any(not re.fullmatch(r"[a-f0-9]{64}",v) for v in hashes.values()):
        raise ValueError(f"{group}: missing fixture-source hashes")
    if inventory is not None:
        required=set(inventory.read_text().splitlines())
        # "<entry>#<what>" is one more receipt for an entry of the inventory.
        if not {k.partition("#")[0] for k in plan["cases"]}<=required:
            raise ValueError(f"{group}: candidate not in actual product inventory")
    tests=[s["test"] for s in (*plan["cases"].values(),*plan["negative"].values())]
    if len(tests)!=len(set(tests)):
        raise ValueError(f"{group}: duplicate test identity")
    return plan


def read_vectors(raw,key,spec):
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
    return vectors


def entry_receipts():
    """Inventory entry -> every receipt it needs, as {key: (group, spec)}.

    An entry has its own values, and some have one more receipt "<entry>#<what>".
    The receipts of one entry can be in different groups.
    """
    result={}
    for group in GROUPS:
        for key,spec in case_specs(group).items():
            needed=result.setdefault(key.partition("#")[0],{})
            if key in needed:
                raise ValueError(f"C10 receipt planned twice: {key}")
            needed[key]=(group,spec)
    lost=sorted(entry for entry,needed in result.items() if entry not in needed)
    if lost:
        raise ValueError(f"C10 scenario without the values of its entry: {lost}")
    return result


def signal_name(number):
    try:
        return signal.Signals(number).name
    except ValueError:
        return f"signal-{number}"


def parse(raw,key,spec,exit_code):
    vectors=read_vectors(raw,key,spec)
    # A vector that differs fails exactly one comparison. Any other failed
    # check is not in the receipt, so it must not pass as part of it.
    failures=len(re.findall(r"^.+: Failure$",raw,re.M))
    different=sum(e!=a for e,a in vectors.values())
    if failures!=different:
        raise ValueError(f"{key}: {failures} failed checks, but {different} vectors differ")
    ok=bool(re.search(r"^\[\s*OK\s*\] "+re.escape(spec["test"])+r" \(",raw,re.M))
    fail=bool(re.search(r"^\[\s*FAILED\s*\] "+re.escape(spec["test"])+r" \(",raw,re.M))
    if type(exit_code) is int and exit_code<0:
        # A normal test may terminate naturally. Keep each complete prefix
        # vector and the operating-system exit signal. Do not invent a
        # value result, or accept a termination outside the named GTest.
        started=bool(re.search(r"^\[\s*RUN\s*\]\s+"+re.escape(spec["test"])+r"\s*$",raw,re.M))
        if not started or ok or fail or set(vectors)!=set(range(len(vectors))):
            raise ValueError(f"{key}: signal outside a valid in-progress test receipt")
        expected,actual=([vectors[i][j] for i in range(len(vectors))] for j in (0,1))
        return {"entry":key,"status":"signal","exit":exit_code,"signal":signal_name(-exit_code),
                "expected":expected,"actual":actual}
    if set(vectors)!=set(range(spec["vectors"])):
        raise ValueError(f"{key}: missing real vectors")
    expected,actual=([vectors[i][j] for i in range(spec["vectors"])] for j in (0,1))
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


def is_address(word):
    # The test binary is position independent: its data, heap and mappings
    # all live here, at places that change with every process. Counts,
    # enums, sizes and the fixtures' 64-bit values are below, doubles above.
    return 1<<40<=word<1<<47


def stable_word(name,j,words,expected):
    """The word itself, or for an address the first word that holds it.

    "expected[4]" says "the address expected at word 4", "actual[9]" an
    address that is not expected anywhere. Which object a pointer names is
    kept exactly; only its place in this one process is not.
    """
    word=words[j]
    if not is_address(word):
        return word
    if word in expected:
        return f"expected[{expected.index(word)}]"
    return f"{name}[{words.index(word)}]"


def failure_receipt(row,spec):
    """Exact differing words, lengths and completed vector indices.

    Matched words are omitted from this compact receipt. Differing words
    are kept as they are, except that an address is given by the first word
    with the same address, so that two runs of the same failure give the
    same receipt. The full raw words and stdout remain in the artifacts.
    """
    if row["status"] not in ("mismatch","signal"):
        return None
    vectors=[]
    for i,(expected,actual) in enumerate(zip(row["expected"],row["actual"])):
        differences=[]
        for j in range(max(len(expected),len(actual))):
            if expected[j:j+1]!=actual[j:j+1]:
                differences.append([j,
                    stable_word("expected",j,expected,expected) if j<len(expected) else None,
                    stable_word("actual",j,actual,expected) if j<len(actual) else None])
        vectors.append({"vector":i,"expected_length":len(expected),"actual_length":len(actual),
                        "differences":differences})
    receipt={"kind":row["status"],"planned_vectors":spec["vectors"],"vectors":vectors}
    if row["status"]=="signal":
        receipt.update({"exit":row["exit"],"signal":row["signal"]})
    return receipt


def _word(value,**last):
    """A plain word, or a stable_word() reference up to the given index."""
    if type(value) is int:
        return 0<=value<1<<64 and not is_address(value)
    match=re.fullmatch(r"(expected|actual)\[([1-9][0-9]*)\]",value) if isinstance(value,str) else None
    return bool(match) and int(match[2])<=last.get(match[1],0)


def valid_failure_receipt(receipt,spec):
    if not isinstance(receipt,dict) or receipt.get("kind") not in ("mismatch","signal"):
        return False
    is_signal=receipt["kind"]=="signal"
    fields={"kind","planned_vectors","vectors"} | ({"exit","signal"} if is_signal else set())
    if set(receipt)!=fields or type(receipt["planned_vectors"]) is not int or receipt["planned_vectors"]!=spec["vectors"]:
        return False
    if is_signal and (type(receipt["exit"]) is not int or receipt["exit"]>=0 or
            not isinstance(receipt["signal"],str) or receipt["signal"] not in FAULT_SIGNALS or signal_name(-receipt["exit"])!=receipt["signal"]):
        return False
    rows=receipt["vectors"]
    if not isinstance(rows,list) or len(rows)>spec["vectors"] or (not is_signal and len(rows)!=spec["vectors"]):
        return False
    have_difference=False
    for i,v in enumerate(rows):
        if (not isinstance(v,dict) or set(v)!={"vector","expected_length","actual_length","differences"} or
                type(v["vector"]) is not int or v["vector"]!=i):
            return False
        el,al=v["expected_length"],v["actual_length"]
        if not all(type(n) is int and 1<=n<=65536 for n in (el,al)):
            return False
        diff=v["differences"]
        if not isinstance(diff,list):
            return False
        prior=-1
        missing=set()
        for d in diff:
            if not isinstance(d,list) or len(d)!=3:
                return False
            j,e,a=d
            if (type(j) is not int or not prior<j<max(el,al) or e==a or
                    (not _word(e,expected=j) if j<el else e is not None) or
                    (not _word(a,expected=el-1,actual=j) if j<al else a is not None)):
                return False
            if j>=min(el,al):
                missing.add(j)
            have_difference=True
            prior=j
        if missing!=set(range(min(el,al),max(el,al))):
            return False
    return is_signal or have_difference


def _no_duplicate_pairs(pairs):
    result={}
    for k,v in pairs:
        if k in result:
            raise ValueError(f"Duplicate C10 known-wrong field: {k}")
        result[k]=v
    return result


def read_policy(text,specs):
    obj=json.loads(text,object_pairs_hook=_no_duplicate_pairs)
    if not isinstance(obj,dict) or set(obj)!={"schema","entries"} or type(obj["schema"]) is not int or obj["schema"]!=1:
        raise ValueError("Invalid C10 known-wrong schema")
    entries=obj["entries"]
    if not isinstance(entries,dict):
        raise ValueError("Invalid C10 known-wrong entries")
    for key,entry in entries.items():
        if (key not in specs or not isinstance(entry,dict) or
                set(entry)!={"receipt","reason","evidence"} or
                not isinstance(entry["reason"],str) or not entry["reason"].strip() or
                not isinstance(entry["evidence"],str) or not EVIDENCE.fullmatch(entry["evidence"]) or
                not valid_failure_receipt(entry["receipt"],specs[key])):
            raise ValueError(f"Invalid exact C10 known-wrong entry: {key}")
    return entries


def load_policy():
    specs={key:spec for group in GROUPS for key,spec in case_specs(group).items()}
    text=KNOWN_WRONG.read_bytes()
    entries=read_policy(text.decode("utf-8"),specs)
    # A known failure is not a tested entry. An entry needs all of its
    # receipts, so a known wrong scenario holds the entry back as well.
    pending=names((HERE.parent/"not-yet-tested.txt").read_text(),"pending")
    tested=sorted(k for k in entries if k.partition("#")[0] not in pending)
    if tested:
        raise ValueError(f"Known-wrong C10 entries must stay in not-yet-tested.txt: {tested}")
    return entries,hashlib.sha256(text).hexdigest()


def classify(row,spec,entries):
    """Keep actual status separate from the exact policy verdict."""
    result=dict(row)
    result["verdict"]=row["status"]
    receipt=failure_receipt(row,spec)
    if receipt is not None:
        result["failure_receipt"]=receipt
    entry=entries.get(row["entry"])
    if entry is not None:
        matched=receipt is not None and receipt==entry["receipt"]
        result["verdict"]="known-wrong" if matched else "known-wrong-changed"
        result["known_wrong"]={"reason":entry["reason"],"evidence":entry["evidence"],
                               "expected_receipt":entry["receipt"]}
    return result


def read_case(directory,key,spec,row):
    """Parse one case again from its own output and process exit, not from the stored words."""
    meta=json.loads((directory/(spec["test"]+".exit.json")).read_text())
    if (not isinstance(meta,dict) or set(meta)!={"completed","returncode"} or
            meta["completed"] is not True or type(meta["returncode"]) is not int or
            type(row["exit"]) is not int or row["exit"]!=meta["returncode"]):
        raise ValueError("actual process exit receipt missing or changed")
    return parse((directory/(spec["test"]+".txt")).read_text(),key,spec,meta["returncode"])


def accepted_receipts(root,accepted):
    """One row for each accepted entry, computed again from the raw output.

    An entry is observed only if all of its receipts are: a scenario that is
    wrong or missing is not hidden by equal ordinary values.
    """
    needed=entry_receipts()
    groups={}

    def load(group):
        directory=root/f"android-c10-results-{group}"
        plan=read_plan(directory/"manifest.json",group)
        rows=json.loads((directory/"results.json").read_text())
        stored={r["entry"]:r for r in rows}
        if len(stored)!=len(rows) or set(stored)!=set(plan["cases"]):
            raise ValueError(f"{group}: missing/extra results.json entries")
        return directory,stored

    for entry in sorted(accepted):
        expected,actual={},{}
        try:
            for key,(group,spec) in sorted(needed[entry].items()):
                if group not in groups:
                    try:
                        groups[group]=load(group)
                    except (ValueError,OSError,KeyError,TypeError) as exc:
                        groups[group]=f"{group}: {exc}"
                if isinstance(groups[group],str):
                    raise ValueError(groups[group])
                directory,stored=groups[group]
                if stored[key]["status"]=="error":
                    raise ValueError(f"{key}: {stored[key].get('diagnostic','no terminal result')}")
                fresh=read_case(directory,key,spec,stored[key])
                if classify(fresh,spec,{})!=stored[key]:
                    raise ValueError(f"{key}: raw and stored disagree")
                if fresh["status"]!="observed":
                    raise ValueError(f"{key}: {outcome(stored[key],spec)}")
                expected[key],actual[key]=fresh["expected"],fresh["actual"]
        except (ValueError,OSError,KeyError,TypeError) as exc:
            yield {"entry":entry,"status":"error","expected":None,"actual":None,"diagnostic":str(exc)}
            continue
        yield {"entry":entry,"status":"observed","expected":expected,"actual":actual}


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


def outcome(row,spec):
    """What happened to one case, in one line."""
    done=len(row.get("actual",[]))
    if row["status"]=="signal":
        return f"{row['signal']} after {done} of {spec['vectors']} vectors"
    if row["status"]=="error":
        return " ".join(filter(None,(row.get("signal"),row.get("diagnostic","no terminal result"))))
    places=[f"vector {i}: words {[j for j,_,_ in v['differences'][:4]]}"
            for i,v in enumerate(row.get("failure_receipt",{}).get("vectors",[])) if v["differences"]]
    return "; ".join(places) or row["status"]


def brief_text(totals,planned,findings,errors):
    """Fits the job page: every case that is not equal, and how it ended."""
    lines=["## C10 candidate values","",
           f"{sum(totals.values())} of {planned} cases: "+", ".join(f"{n} {k}" for k,n in sorted(totals.items())),""]
    for verdict in sorted({v for v,_,_ in findings}):
        rows=[(k,text) for v,k,text in findings if v==verdict]
        lines+=[f"### {verdict} ({len(rows)})","",*(f"- `{k}`: {text}" for k,text in rows),""]
    if errors:
        lines+=[f"### What fails this check ({len(errors)})","",*(f"- {e}" for e in errors),""]
    return "\n".join(lines)


def describe(row,spec):
    print(row["entry"],row["verdict"],"actual",row["status"],outcome(row,spec))
    if "failure_receipt" in row:
        print("  ordinary failure receipt:",json.dumps(row["failure_receipt"],sort_keys=True))
    if row["verdict"]=="known-wrong-changed":
        print("  previous exact receipt:",json.dumps(row["known_wrong"]["expected_receipt"],sort_keys=True))


def run(root,manifest,out,group,inventory):
    plan=read_plan(manifest,group,inventory)
    policy,policy_sha=load_policy()
    out.mkdir(parents=True,exist_ok=True)
    (out/"manifest.json").write_text(json.dumps({**plan,"known_wrong_sha256":policy_sha},indent=2)+"\n")
    binary=root/"bin/berberis_arm64_host_tests"
    env=dict(os.environ,LD_LIBRARY_PATH=str(root/"lib64"))
    def one(item):
        key,spec=item
        log=out/(spec["test"]+".txt")
        proc=None
        try:
            # One independent process per actual ordinary test. A natural
            # abnormal termination does not stop any other named test.
            proc=sp.run([str(binary),"--gtest_color=no","--gtest_also_run_disabled_tests",
                         "--gtest_filter="+spec["test"]],cwd=binary.parent,env=env,
                        text=True,errors="replace",stdout=sp.PIPE,stderr=sp.STDOUT,timeout=180)
            log.write_text(proc.stdout)
            row=parse(proc.stdout,key,spec,proc.returncode)
        except (ValueError,OSError,sp.SubprocessError) as exc:
            if not log.is_file():
                prefix=getattr(exc,"output",None) or ""
                if isinstance(prefix,bytes):prefix=prefix.decode(errors="replace")
                log.write_text(prefix+"\n"+str(exc))
            row={"entry":key,"status":"error","diagnostic":str(exc)}
            if proc is not None:
                row["exit"]=proc.returncode
                if proc.returncode<0:
                    row["signal"]=signal_name(-proc.returncode)
        # Preserve the measured process termination separately from the
        # parsed words; summary rechecks both artifacts independently.
        meta={"completed":proc is not None}
        if proc is not None:
            meta["returncode"]=proc.returncode
        (out/(spec["test"]+".exit.json")).write_text(json.dumps(meta,sort_keys=True)+"\n")
        return classify(row,spec,policy)
    with ThreadPoolExecutor(max_workers=4) as pool:
        rows=list(pool.map(one,sorted(plan["cases"].items())))
    controls=[one(x) for x in sorted(plan["negative"].items())]
    (out/"results.json").write_text(json.dumps(rows,indent=2)+"\n")
    (out/"negative.json").write_text(json.dumps(controls,indent=2)+"\n")
    counts=collections.Counter(r["verdict"] for r in rows)
    print(group,"C10 candidate measurements:",dict(counts))
    for row in rows:
        if row["verdict"]!="observed":
            describe(row,plan["cases"][row["entry"]])
    controls_ok=all(negative_ok(r,plan["negative"][r["entry"]]) for r in controls)
    print(group,"Actual changed-input controls:",sum(negative_ok(r,plan["negative"][r["entry"]]) for r in controls),"/",len(controls))
    return not controls_ok or any(k not in ("observed","known-wrong") for k in counts)


def summary(root,inventory,brief=None):
    policy,policy_sha=load_policy()
    seen=set()
    totals=collections.Counter()
    findings=[]
    errors=[]
    for group in GROUPS:
        d=root/f"android-c10-results-{group}"
        try:
            plan=read_plan(d/"manifest.json",group,inventory)
            if plan.get("known_wrong_sha256")!=policy_sha:
                raise ValueError(f"{group}: known-wrong policy changed between run and summary")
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
                        seen.add(key)
                    try:
                        if row["status"]=="error":
                            raise ValueError(row.get("diagnostic","no terminal result"))
                        fresh=classify(read_case(d,key,spec,row),spec,policy)
                        if fresh!=row:
                            raise ValueError("raw and stored disagree")
                        if control:
                            if not negative_ok(fresh,spec):
                                raise ValueError("wrong actual negative result")
                        else:
                            totals[fresh["verdict"]]+=1
                            if fresh["verdict"]!="observed":
                                describe(fresh,spec)
                                findings.append((fresh["verdict"],key,outcome(fresh,spec)))
                            if fresh["verdict"] not in ("observed","known-wrong"):
                                errors.append(f"{key}: {fresh['verdict']}")
                    except (ValueError,OSError,KeyError,TypeError) as exc:
                        # Keep independent group evidence even if one
                        # named test lacked a complete valid receipt.
                        if not control:
                            totals["error"]+=1
                        errors.append(f"{key}: {row.get('signal','')} {exc}".replace(":  ",": "))
            print(group,"independent raw verification complete")
        except (ValueError,OSError,KeyError,TypeError) as exc:
            errors.append(f"{group}: {exc}")
    expected=set().union(*(set(case_specs(g)) for g in GROUPS))
    if seen!=expected:errors.append(f"Candidate union missing={len(expected-seen)} extra={len(seen-expected)}")
    print("C10 measurement",len(seen),"/",len(expected),dict(totals))
    print("Only entries in checked.txt count as tested, and the coverage summary computes those again. "
          "Known-wrong entries are untested, not successful values.")
    for error in errors:print("FAILED",error)
    if brief is not None:
        brief.write_text(brief_text(totals,len(expected),findings,errors))
    return bool(errors)


if __name__=="__main__":
    p=argparse.ArgumentParser(description=__doc__)
    sub=p.add_subparsers(dest="action",required=True)
    r=sub.add_parser("run");r.add_argument("root",type=Path);r.add_argument("manifest",type=Path)
    r.add_argument("out",type=Path);r.add_argument("--group",choices=GROUPS,required=True)
    r.add_argument("--inventory",type=Path,required=True)
    s=sub.add_parser("summary");s.add_argument("root",type=Path);s.add_argument("inventory",type=Path)
    s.add_argument("--brief",type=Path,help="write the short result here, for the job page")
    a=p.parse_args()
    validate_catalog()
    code=run(a.root.resolve(),a.manifest,a.out,a.group,a.inventory) if a.action=="run" else summary(a.root,a.inventory,a.brief)
    raise SystemExit(code)
