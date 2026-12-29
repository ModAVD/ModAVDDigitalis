# SPDX-License-Identifier: Apache-2.0
"""Lossless, reviewed manifests of known value errors, never of missing evidence.

A failing variant retains its instruction, mode, exact failing case numbers and
tier, all register fields and expected/observed bytes. A fingerprint additionally
binds the regenerated input bytes of every one of those cases. Identical sets of
case numbers, field differences and entire patterns share dictionary entries.
A freshly generated candidate lives in the job artifact, never in the lookup path.
"""
from collections import defaultdict
import hashlib
import json
from pathlib import Path
import re
import struct


def runs(numbers):
    answer = []
    for value in numbers:
        if answer and value == answer[-1][1]+1:
            answer[-1][1] = value
        else:
            answer.append([value,value])
    return ",".join(str(a) if a == b else f"{a}-{b}" for a,b in answer)


def read_transition(path,category,mode):
    result={}
    if path.is_file():
        for record in path.read_text().splitlines():
            if not record or record.startswith(("#","category\t")): continue
            cat,m,key,intervals,count,old_digest,new_digest=record.split("\t")
            if (cat,m)!=(category,mode): continue
            added=set()
            for part in intervals.split(","):
                first,_,last=part.partition("-")
                added.update(range(int(first),int(last or first)+1))
            if key in result or len(added)!=int(count):
                raise ValueError(f"{key}: ambiguous input transition")
            result[key]=(added,old_digest,new_digest)
    return result


class Registry:
    def __init__(self,category,mode,known_dir):
        if not re.fullmatch(r"[a-z0-9-]+",category) or not re.fullmatch(r"[a-z0-9-]+",mode):
            raise ValueError("invalid registry name")
        self.basename=f"{category}--{mode}.json"
        self.category,self.mode=category,mode
        self.dicts={k:{} for k in ("diffs","indices","patterns")}
        self.rows={}
        self.old={}
        transition=known_dir/("transition-vector-default.tsv" if category.startswith("vector-") else "transition-41.tsv")
        self.transition=read_transition(transition,category,mode)
        # Separate historical additions: the same scalar key can have both
        # the #41 sweep and later narrowing append. Vector defaults retain
        # their own #59 transition. Each keeps its exact prior fingerprint.
        self.narrow_transition=read_transition(known_dir/"transition-fp-narrowing.tsv",category,mode)
        self.rounding_transition=read_transition(known_dir/"transition-fp-rounding.tsv",category,mode)
        double=known_dir/"transition-fp-double-rounding.tsv"
        self.double_transition_present=double.is_file()
        self.double_transition=read_transition(double,category,mode)
        path=known_dir/self.basename
        if path.is_file():
            spec=json.loads(path.read_text())
            if (spec.get("schema"),spec.get("category"),spec.get("mode")) != (1,category,mode):
                raise ValueError(f"{path.name}: wrong failure index")
            for key, (digest, pattern) in spec["rows"].items():
                groups=[]
                for tier, d, i in spec["patterns"][pattern]:
                    groups.append((tier,tuple(tuple(f) for f in spec["diffs"][d]),spec["indices"][i]))
                self.old[key]=(digest, tuple(sorted(groups)))

    def intern(self,table,item):
        index=self.dicts[table]
        if item not in index:
            index[item]=len(index)
        return index[item]

    def observe(self,key,wrong,paths):
        collected=defaultdict(list)
        fingerprint=hashlib.sha256()
        for sample in sorted(wrong,key=lambda s:s["case"]):
            case=sample["case"]
            if sample["key"]!=key or sample["mode"]!=self.mode or len(paths)<=case or paths[case] not in "HLIhl":
                raise ValueError("value error missing its actual execution receipt")
            fingerprint.update(struct.pack("<I",case)+bytes.fromhex(sample["input"]))
            diffs=tuple(sorted((d["field"],d["expected"],d["actual"]) for d in sample["diffs"]))
            if not diffs:
                raise ValueError("empty register discrepancy")
            collected[paths[case],diffs].append(case)
        previous=self.old.get(key)
        if not collected:
            return "unexpected-pass" if previous else "passed"
        groups=tuple(sorted((tier,diffs,runs(cases)) for (tier,diffs),cases in collected.items()))
        digest=fingerprint.hexdigest()
        compact=tuple((tier,self.intern("diffs",diffs),self.intern("indices",indices))
                      for tier,diffs,indices in groups)
        self.rows[key]=(digest,self.intern("patterns",compact))
        return "known-failure" if previous==(digest,groups) else "failed"

    def changes(self,key,wrong,paths,boundary):
        """Audit rather than bless regenerated manifests. Preserve exact per-case classes."""
        old=self.reviewed_cases(key)
        new={w["case"]:(paths[w["case"]],tuple(sorted((d["field"],d["expected"],d["actual"])
                                         for d in w["diffs"]))) for w in wrong}
        added=new.keys()-old.keys()
        return {name:runs(sorted(cases)) for name,cases in (
            ("new-input errors",[i for i in added if i>=boundary]),
            ("new errors on old inputs",[i for i in added if i<boundary]),
            ("old errors gone",old.keys()-new.keys()),
            ("changed tier or bytes",[i for i in new.keys() & old.keys() if new[i]!=old[i]]))
            if cases}

    def reviewed_fields(self,key):
        """Union of fields already reviewed for this exact test and mode."""
        previous=self.old.get(key)
        return {d[0] for _,diffs,_ in previous[1] for d in diffs} if previous else set()

    def confirm_transition(self,key,wrong,boundary,transition=None,*,end=None):
        """For the reviewed update, independently recompute the old input digest.
        This audit is additive and never accepts a wrong value or opens a future allowance.
        """
        recorded=self.transition if transition is None else transition
        if key not in recorded: return
        added,old_digest,new_digest=recorded[key]
        if end is None:
            active=self.rows.get(key)
            digest=active[0] if active else "-"
        else:
            if not 0<=boundary<=end:
                raise ValueError(f"{key}: invalid transition input bounds")
            # Historical stage fingerprints use only the wrong cases from
            # that stage and its prefix, not any later append's cases.
            wrong=[s for s in wrong if s["case"]<end]
            h=hashlib.sha256()
            for s in sorted(wrong,key=lambda s:s["case"]):
                h.update(struct.pack("<I",s["case"])+bytes.fromhex(s["input"]))
            digest=h.hexdigest() if wrong else "-"
        if digest!=new_digest: return  # ordinary exact matcher handles drift
        if {s["case"] for s in wrong if s["case"]>=boundary}!=added:
            raise ValueError(f"{key}: archived additions not exclusively on the new inputs")
        previous=sorted((s for s in wrong if s["case"] not in added),key=lambda s:s["case"])
        h=hashlib.sha256()
        for s in previous: h.update(struct.pack("<I",s["case"])+bytes.fromhex(s["input"]))
        if (h.hexdigest() if previous else "-")!=old_digest:
            raise ValueError(f"{key}: fingerprints of pre-existing failing inputs changed")

    def reviewed_cases(self,key):
        reviewed={}
        for tier,diffs,cases in (self.old.get(key) or (None,()))[1]:
            for part in cases.split(","):
                first,_,last=part.partition("-")
                for case in range(int(first),int(last or first)+1): reviewed[case]=(tier,diffs)
        return reviewed

    def first_new(self,key,wrong,paths):
        """The first discrepancy that is not a reviewed one, for the error report."""
        reviewed=self.reviewed_cases(key)
        for sample in wrong:
            diffs=tuple(sorted((d["field"],d["expected"],d["actual"]) for d in sample["diffs"]))
            if reviewed.get(sample["case"])!=(paths[sample["case"]],diffs): return sample
        return None

    def write(self,path):
        # One dictionary or entry per line: compact on disk but reviewable as text.
        spec={"schema":1,"category":self.category,"mode":self.mode}
        fields=[]
        for k,v in spec.items():
            fields.append(json.dumps(k)+": "+json.dumps(v))
        for k,d in self.dicts.items():
            values=[json.dumps(v,separators=(",",":")) for v in d]
            fields.append(json.dumps(k)+": [\n"+",\n".join(values)+"\n]")
        entries=[json.dumps(key)+":"+json.dumps(value,separators=(",",":")) for key,value in self.rows.items()]
        fields.append('"rows": {\n'+",\n".join(entries)+"\n}")
        path.write_text("{\n"+",\n".join(fields)+"\n}\n")

    def unexpected_absences(self,executed):
        return self.old.keys()-executed


def reference_source(folder,key):
    path=folder/(key+".json")
    if not path.is_file():
        return None
    return json.loads(path.read_text()).get("source")
