# SPDX-License-Identifier: Apache-2.0
"""Describe wrong independent results without relaxing any comparison or registry."""
from collections import defaultdict
import json
from pathlib import Path


COUNTS=("value","nan","nan_flags","flags","fpsr","nzcv","qc","qc_lost","derived","nan_sign","nan_quiet")


def field(record,layout,name):
    off,size=layout.offset[name]
    return bytes(record[off:off+size])


def fpcr_group(value):
    if not value: return "default"
    used=(3<<22)|(1<<19)|(1<<24)|(1<<25)
    groups=[name for name,bit in (("FZ",24),("DN",25),("FZ16",19)) if value&(1<<bit)]
    if rounding:=((value>>22)&3): groups.append(f"RM{rounding}")
    if value&~used: groups.append(f"other=0x{value&~used:x}")
    return "+".join(groups)


def is_nan(raw,kind=None):
    if kind=="bf16": exponent,fraction=8,7
    else: exponent,fraction={2:(5,10),4:(8,23),8:(11,52)}[len(raw)]
    value=int.from_bytes(raw,"little")
    return (value>>fraction)&((1<<exponent)-1)==(1<<exponent)-1 and bool(value&((1<<fraction)-1))


def lane_kind(old,new,lanes):
    """Every changed byte must be within a demonstrated floating output lane."""
    covered=set()
    nan=False
    for lane in lanes:
        off,width=lane[:2]; kind=lane[2] if len(lane)>2 else None
        if width not in (2,4,8) or not 0<=off<=len(old)-width:
            raise ValueError("invalid severity lane declaration")
        indices=set(range(off,off+width))
        if indices&covered: raise ValueError("overlapping severity lanes")
        covered.update(indices)
        a,b=old[off:off+width],new[off:off+width]
        if a==b: continue
        # Any NaN-to-NaN representation difference is separate; a finite/NaN
        # substitution or a changed non-result/upper register byte is real.
        if not (is_nan(a,kind) and is_nan(b,kind)): return "value"
        nan=True
    if any(old[i]!=new[i] for i in range(len(old)) if i not in covered): return "value"
    return "nan" if nan else "same"


def error_marks(name,old,new,lanes):
    """The kinds of error in one wrong register, without their concrete values.
    In a floating output lane: which side is a NaN, or for two numbers whether the
    sign is wrong. The lane itself is left out, since random inputs put the same error
    in any lane. Any other byte is not a floating result and counts by position."""
    marks=set(); covered=set()
    for lane in lanes:
        off,width=lane[:2]; kind=lane[2] if len(lane)>2 else None
        covered.update(range(off,off+width))
        a,b=old[off:off+width],new[off:off+width]
        if a==b: continue
        nans=is_nan(a,kind),is_nan(b,kind)
        if all(nans): continue  # another NaN representation, not a numerical error
        marks.add((name,"lane",*nans,not any(nans) and bool((a[-1]^b[-1])&0x80)))
    marks.update((name,"byte",i) for i in range(len(old)) if i not in covered and old[i]!=new[i])
    return marks


def nan_lanes(a,b,lanes):
    """Use the exact producer bytes supplied by classify, never post-EOR bytes."""
    for lane in lanes:
        off,width=lane[:2]; kind=lane[2] if len(lane)>2 else None
        left,right=a[off:off+width],b[off:off+width]
        if left!=right and is_nan(left,kind) and is_nan(right,kind):
            yield left,right,7 if kind=="bf16" else {2:10,4:23,8:52}[width]


def classify(owner,entry,blob,expected,actual,layout):
    # The vector descriptor exposes typed result lanes; its same assembly-based
    # description is also valid for scalar FP output arrangements. Raw FMOV,
    # conversions to integer and condition masks are deliberately not typed.
    typed=owner.severity_lanes(entry)  # Only explicitly typed output lanes may be softened.
    diff={name for name in layout.offset if field(expected,layout,name)!=field(actual,layout,name)}
    derived=set()
    recovered=None
    if hasattr(owner,"severity_consumers"):
        derived=owner.severity_consumers(entry,blob,expected,actual,layout)
    elif entry["key"].endswith("-consumer") and len(typed)==1:
        # Accepted scalar consumer: EOR V24.16B,Vd.16B,V25.16B. Prove the
        # exact captured bytes, not just the destination register's name.
        reg=next(iter(typed)); d=int(reg[1:]); chain=entry.get("chain")
        if isinstance(chain,(tuple,list)) and chain and chain[0]==f"eor v24.16b,v{d}.16b,v25.16b":
            base=field(blob,layout,"V25")
            xor=lambda a,b:bytes(x^y for x,y in zip(a,b))
            if d==24:
                if field(expected,layout,"V25")==base and field(actual,layout,"V25")==base:
                    # EOR overwrites the producer itself; invert the known operand.
                    recovered=(xor(field(expected,layout,reg),base),xor(field(actual,layout,reg),base))
                else:
                    # Without proof of the XOR input, the captured bits cannot
                    # identify the producer's FP type or NaN representation.
                    typed={}
            else:
                if d==25: ebase,abase=field(expected,layout,reg),field(actual,layout,reg)
                else: ebase=abase=base
                if (field(expected,layout,"V24")==xor(field(expected,layout,reg),ebase) and
                        field(actual,layout,"V24")==xor(field(actual,layout,reg),abase)):
                    derived.add("V24")
    flags=diff&{"FPSR","NZCV"}
    flag_chain=(owner.severity_flag_consumers(entry,blob,expected,actual,layout)\
                if "NZCV" in flags and hasattr(owner,"severity_flag_consumers") else set())
    primary=diff-flags-derived-flag_chain
    kinds=[]
    marks=set()
    sign_changed=quiet_changed=False
    for name in primary:
        a,b=field(expected,layout,name),field(actual,layout,name)
        if name in typed:
            if recovered is not None: a,b=recovered
            marks|=error_marks(name,a,b,typed[name])
            k=lane_kind(a,b,typed[name])
            kinds.append(k)
            if k=="nan":
                for left,right,fraction in nan_lanes(a,b,typed[name]):
                    delta=int.from_bytes(left,"little")^int.from_bytes(right,"little")
                    sign_changed |= bool(delta&(1<<(len(left)*8-1)))
                    quiet_changed |= bool(delta&(1<<(fraction-1)))
        else:
            marks|=error_marks(name,a,b,())
            kinds.append("value")
    # A wrong consumer without a wrong producer has no reviewed kind to match.
    if not marks: marks={("unexplained",)}
    numeric="value" in kinds or (bool(diff&derived) and "nan" not in kinds)
    kind="value" if numeric else "nan" if "nan" in kinds else "flags"
    qc_mask=1<<27
    e=int.from_bytes(field(expected,layout,"FPSR"),"little")
    a=int.from_bytes(field(actual,layout,"FPSR"),"little")
    return {"kind":kind,"fpcr":int.from_bytes(field(blob,layout,"FPCR"),"little"),
            "fpsr":"FPSR" in flags,"nzcv":"NZCV" in flags,"qc":bool((e^a)&qc_mask),
            "qc_lost":bool(e&qc_mask and not a&qc_mask),
            "nan_sign":kind=="nan" and sign_changed,"nan_quiet":kind=="nan" and quiet_changed,
            "derived":sorted(diff&derived) if kind=="nan" else [],
            "derived_overwrite":bool(recovered is not None and kind=="nan"),
            "marks":sorted(map(list,marks),key=str)}


def input_values(owner,entry,blob,layout):
    if hasattr(owner,"source_operands"):
        return owner.source_operands(entry,blob,layout)
    # A vector arrangement may name an indexed lane, accumulator, or
    # several registers. Show their complete original bits alongside the
    # exact disassembly, not a guessed scalar value or input hash alone.
    if hasattr(owner,"operands"):
        return [{"register":reg,"bits":len(field(blob,layout,reg))*8,
                 "value":f"0x{int.from_bytes(field(blob,layout,reg),'little'):0{len(field(blob,layout,reg))*2}x}"}
                for reg in dict.fromkeys(reg for reg,_,_ in owner.operands(entry) if reg is not None)]
    return []


def bucket(c):
    """The report column: a NaN difference with wrong flags is not a NaN-only one."""
    return "nan_flags" if c["kind"]=="nan" and (c["fpsr"] or c["nzcv"]) else c["kind"]


def kinds(marks): return {tuple(m) for group in marks for m in group}


def new_default_errors(details, limit):
    """Random inputs with a default-FPCR numerical error of a kind this test does not
    show on its fixed inputs, which the reviewed list matches exactly. The kinds are
    those of error_marks. FMOV leaving the upper bytes stale stays known; FMOV getting
    the moved bytes wrong, or a wrong maximum of two numbers, does not."""
    default=[d for d in details if d["group"]=="default"]
    known=kinds(d["marks"] for d in default if d["case"]<limit)
    return [d for d in default if d["case"]>=limit and not kinds([d["marks"]])<=known]


class Report:
    def __init__(self,owner,entry,mode,paths,seed,layout):
        self.owner,self.entry,self.mode,self.paths,self.seed,self.layout=owner,entry,mode,paths,seed,layout
        self.counts=defaultdict(lambda:{k:0 for k in COUNTS})
        self.details=[]
        self.value_marks=[]
    def new_default_errors(self,limit):
        """Split them into errors to fail on and errors only to count. A descriptor with
        few default-FPCR fixed inputs per test says so; there, a kind of error reviewed
        for the same test under another FPCR is counted, since its absence at default
        only shows that those few inputs missed it."""
        new=new_default_errors(self.details,limit)
        if not getattr(self.owner,"sparse_default_fixed",False): return new,[]
        known=kinds(m for i,m in self.value_marks if i<limit)
        counted=[d for d in new if kinds([d["marks"]])<=known]
        return [d for d in new if d not in counted],counted
    def add(self,i,blob,expected,actual,observed):
        c=classify(self.owner,self.entry,blob,expected,actual,self.layout)
        tier=self.paths[i]
        group=fpcr_group(c["fpcr"])
        row=self.counts[tier+"|"+group]
        row[bucket(c)]+=1
        for k in ("fpsr","nzcv","qc","qc_lost","nan_sign","nan_quiet"):
            row[k]+=int(c[k])
        row["derived"]+=int(bool(c["derived"]) or c["derived_overwrite"])
        if c["kind"]=="value": self.value_marks.append((i,c["marks"]))
        if c["kind"]=="value" and group in ("default","FZ"):
            self.details.append({**observed,"encoding":self.entry["word"],"asm":self.entry["asm"],
                                 "seed":self.seed,"tier":tier,"fpcr":c["fpcr"],"group":group,
                                 "input_bytes":blob.hex(),"operands":input_values(self.owner,self.entry,blob,self.layout),
                                 "derived":c["derived"],
                                 "marks":c["marks"]})
    def as_dict(self): return {"counts":dict(self.counts),"details":self.details}


def summarize(by_key,reference_path=None):
    totals=defaultdict(lambda:{k:0 for k in COUNTS})
    details=[]
    sources=["key\tmode\tregistered cases (inclusive ranges)\treference source\texact registry match"]
    for key,modes in by_key.items():
        for mode,entry in modes.items():
            report=entry.get("severity",{})
            for k,counts in report.get("counts",{}).items():
                tier,group=k.split("|",1)
                total=totals[mode,tier,group]
                for name in COUNTS: total[name]+=counts[name]
            details.extend({**d,"reference_source":entry.get("source","missing")}
                           for d in report.get("details",[]))
            if receipt:=entry.get("fp_registry_reference"):
                sources.append("\t".join((key,mode,receipt["cases"],receipt["source"],
                                           str(receipt["exact"]).lower())))
    if reference_path is not None:
        Path(reference_path).write_text("\n".join(sources)+"\n")
    lines=["## Wrong-result severity (each input once; flag columns may overlap)",
           "No mismatch is waived by this classification. NaN-to-NaN representation differences and exact consumer propagation are kept as raw wrong results.","",
           "| Mode | Actual tier | FPCR | Different value | NaN representation only | NaN representation and flags | Flags only | FPSR | NZCV | QC differs | QC lost | Derived NaN | NaN sign | NaN quiet bit |",
           "|---|---|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|"]
    # Lead with the denominator that is actionable: default vs. every other
    # FPCR combined; follow it with the disjoint exact control combinations.
    coarse=defaultdict(lambda:{k:0 for k in COUNTS})
    for (mode,tier,group),counts in totals.items():
        dest=coarse[mode,"default" if group=="default" else "nondefault"]
        for k in COUNTS: dest[k]+=counts[k]
    for (mode,group),counts in sorted(coarse.items()):
        lines.append(f"| **{mode}** | all | **{group}** | "+" | ".join(str(counts[k]) for k in COUNTS)+" |")
    for (mode,tier,group),counts in sorted(totals.items()):
        lines.append(f"| {mode} | {tier} | {group} | "+" | ".join(str(counts[k]) for k in COUNTS)+" |")
    details.sort(key=lambda d:(d["group"]!="default",d["asm"].split()[0],d["mode"],d["key"],d["case"]))
    # Untruncated artifact: every severe case with exact inputs, expected and
    # actual bytes, mode and actual tier. The step summary stays below 1 MiB.
    with Path("severity-default-fz.jsonl").open("w") as f:
        for d in details: f.write(json.dumps(d,separators=(",",":"))+"\n")
    lines.extend(["",f"Default/FZ-only genuine value discrepancies: {len(details)}; the complete grouped per-input evidence is in `severity-default-fz.jsonl`.",
                  "Reference provenance for every registered case is in `results/fp-known-reference-sources.tsv`; each inclusive case range identifies the matching mode and registry row.",
                  "Random inputs with the same reviewed error features as fixed inputs are recorded separately. Changing the concrete wrong value alone does not make that feature new; neither result is a passing value."])
    full=["## Default / FZ-only genuine value discrepancies (complete index)"]
    previous=None
    for d in details:
        group=(d["group"],d["asm"].split()[0])
        if group!=previous:
            full.extend(["",f"### {group[0]} / {group[1]}"]); previous=group
        operands=", ".join(f"{r['register']}"+(f"[{r['lane']}]" if 'lane' in r else "")+
                           f":{r['bits']}={r['value']}" for r in d["operands"])
        full.append(f"- `{d['key']}` {d['asm']}, case {d['case']} {d['mode']}/{d['tier']}, "+
                    f"FPCR=0x{d['fpcr']:08x}, {operands or 'no decoded register operands'}, {d['reference_source']}: "+
                    "; ".join(f"{v['field']} {v['expected']} -> {v['actual']}" for v in d["diffs"]))
    return lines,full
