# SPDX-License-Identifier: Apache-2.0
"""Which Arm machine gave the reference answers of a job, and where its SIGILLs belong.

GitHub gives every job one of several Arm machines. A word that only some of them run changes the kind of
reference, and with it the verdict, from run to run. native-sigill.tsv says for every test whether Arm raises
SIGILL, so the first run on a machine that disagrees names the word.
"""
import argparse
import ctypes
import json
import os
from pathlib import Path
import re

HERE=Path(__file__).resolve().parent
LISTED="native-sigill.tsv"
# Machines that have run every category, by the "CPU part" of /proc/cpuinfo.
SEEN={"0xd49":"Neoverse N2","0xd84":"Neoverse V3"}
# Linux arm64 UAPI asm/hwcap.h: feature -> index and bit of the words in the receipt.
FEATURES={"rng":(1,16)}
AUXV=(16,26,29)  # AT_HWCAP, AT_HWCAP2, AT_HWCAP3
UNSUPPORTED=("native-unsupported","native-mops-feature-unavailable")


def parse(cpuinfo,hwcap):
    parts=sorted(set(re.findall(r"^CPU part\s*:\s*(0x[0-9a-f]+)\s*$",cpuinfo,re.M)))
    return {"part":"+".join(parts) or "unknown","hwcap":hwcap}


def observe():
    """The receipt of this machine. A capability word that the kernel does not give is None, not zero."""
    libc=ctypes.CDLL(None,use_errno=True)
    libc.getauxval.restype=ctypes.c_ulong; libc.getauxval.argtypes=[ctypes.c_ulong]
    words=[]
    for kind in AUXV:
        ctypes.set_errno(0); value=int(libc.getauxval(kind))
        words.append(None if ctypes.get_errno() else value)
    return parse(Path("/proc/cpuinfo").read_text(),words)


def valid(machine):
    return bool(isinstance(machine,dict) and re.fullmatch(r"0x[0-9a-f]+(\+0x[0-9a-f]+)*",str(machine.get("part"))) and
                isinstance(machine.get("hwcap"),list) and len(machine["hwcap"])==len(AUXV) and
                all(word is None or type(word) is int and word>=0 for word in machine["hwcap"]) and
                None not in machine["hwcap"][:2])


def describe(machine):
    if not valid(machine): return "no valid receipt of the Arm machine"
    words=" ".join(f"{name}={word:#x}" for name,word in zip(("HWCAP","HWCAP2","HWCAP3"),machine["hwcap"]) if word is not None)
    return f"CPU part {machine['part']} ({SEEN.get(machine['part'],'not seen before')}), {words}"


def has(machine,feature):
    index,bit=FEATURES[feature]
    return bool(machine["hwcap"][index]>>bit&1)


def read(path=None):
    """{category: {key: None, or the feature without which Arm raises SIGILL}}"""
    listed={}
    for line in (path or HERE/LISTED).read_text(encoding="utf-8").splitlines():
        if not line or line.startswith("#"): continue
        cols=line.split("\t")
        if (len(cols)!=3 or not re.fullmatch(r"[a-z0-9-]+",cols[1]) or
                cols[1] in listed.get(cols[0],{}) or cols[2]!="always" and cols[2] not in FEATURES):
            raise ValueError(f"{LISTED}: malformed or duplicate row: {line}")
        listed.setdefault(cols[0],{})[cols[1]]=None if cols[2]=="always" else cols[2]
    return listed


def compare(category,machine,rows,listed):
    """Errors of one native report against the list. A failed row has no state and is an error of its own."""
    if not valid(machine): return [f"{category}: {describe(machine)}"]
    here=f"CPU part {machine['part']}"; errors=[]
    for key,row in sorted(rows.items()):
        state=row.get("status")
        if state not in ("passed",*UNSUPPORTED): continue
        refused=state in UNSUPPORTED
        feature=listed.get(key)
        expected=key in listed and (feature is None or not has(machine,feature))
        if refused==expected: continue
        name=f"{category}/{key}: "
        if feature: errors.append(name+f"{here} {'lacks' if expected else 'has'} {feature}, but Arm {'raised SIGILL' if refused else 'gave a value'}")
        elif refused: errors.append(name+f"Arm raised SIGILL on {here}. This differs from other machines, or the test is new (then add it to {LISTED})")
        else: errors.append(name+f"Arm gave a value on {here}, but {LISTED} has a SIGILL from the other machines")
    return errors+[f"{category}/{key}: in {LISTED}, but not in the native report" for key in sorted(listed.keys()-rows.keys())]


def report(natives,errors,listed=None):
    """natives: {category: native report, or None without one}. Returns the summary lines and appends what is wrong."""
    listed=read() if listed is None else listed
    groups={}; found=[]; depends=[]
    for category,data in natives.items():
        if data is None:
            found.append(f"{category}: no native report"); continue
        machine=data.get("machine"); rows=data.get("rows",{})
        groups.setdefault(describe(machine),[]).append(category)
        found+=compare(category,machine,rows,listed.get(category,{}))
        if valid(machine):
            depends+=[f"- `{key}` ({category}) needs {feature}: "+("Arm and QEMU are the references" if has(machine,feature) else
                      "this Arm machine lacks it, so QEMU is the only reference")
                      for key,feature in sorted(listed.get(category,{}).items()) if feature]
    found+=[f"{category}: in {LISTED}, but not a category" for category in sorted(listed.keys()-natives.keys())]
    errors.extend(found)
    lines=["","## Arm machines of this run",
           "GitHub gives each reference job one of several machines. The answers must not depend on which one."]
    lines+=[f"- {name}: {', '.join(categories)}" for name,categories in sorted(groups.items())]
    lines+=["","Tests whose reference depends on the machine:",*(depends or ["None."]),"",
            f"Tests where this run's Arm machine disagrees with {LISTED}: {len(found)}"]
    return lines+["- "+error for error in found[:100]]+(["- (the rest is in errors.json)"] if found[100:] else [])


if __name__=="__main__":
    parser=argparse.ArgumentParser(description=__doc__)
    parser.add_argument("output",type=Path,help="write the receipt of this Arm machine here")
    args=parser.parse_args()
    seen=observe()
    if not valid(seen): raise SystemExit(f"not an Arm machine, or no capabilities: {seen}")
    args.output.write_text(json.dumps(seen)+"\n")
    print(describe(seen))
    if summary:=os.getenv("GITHUB_STEP_SUMMARY"):
        with open(summary,"a",encoding="utf-8") as file: file.write(f"Arm machine: {describe(seen)}\n")
