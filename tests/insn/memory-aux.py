# SPDX-License-Identifier: Apache-2.0
"""Isolated valid contention/fault/tag scenarios, with records distinct from ISA passes."""
import argparse
import json
from pathlib import Path
import signal
import subprocess
import sys
import time
HERE=Path(__file__).resolve().parent
sys.path.insert(0,str(HERE))
import memory
import word_lists
ALL_CASES={"mem-pair":("fault-ld","fault-st","fault-cross",
                       "fault-ldar","fault-stlr","fault-ldapur","fault-stlur"),
           "mem-lse":("threads-add","threads-swap","exclusive","threads-add-values","threads-swap-values"),
           "mem-order":("mte","ordering","ordering-values")}
# Cases that no guest mode could complete yet, and cases that are not tested on purpose
# (tagged memory, see not-tested.tsv). Neither is a pass or a skipped assertion inside an
# active case. Keep their source and exact predicates; only the others are active.
PENDING_ROWS=memory.pending_aux()
NOT_TESTED={tuple(item.split("/")) for item in word_lists.scope(word_lists.not_tested(),"scenario")}
if not PENDING_ROWS.keys()|NOT_TESTED<={(cat,case) for cat,cases in ALL_CASES.items() for case in cases}:
    raise ValueError("auxiliary scenario that is not run no longer has its original fixture")
if PENDING_ROWS.keys()&NOT_TESTED: raise ValueError("auxiliary scenario is both pending and not tested")
CASES={cat:tuple(case for case in cases if (cat,case) not in PENDING_ROWS.keys()|NOT_TESTED)
       for cat,cases in ALL_CASES.items()}
def validate(case,text):
    if case.startswith("fault-"):
        return text=="sig=11 code=2 boundary_offset=0 preceding=5c"
    if case.startswith("threads-"):
        return text=="threads=4 operations=16384 unique_chain=16385 final_invariant=1"
    if case in ("ordering","ordering-values"): return text=="handoffs=4096 ordering_errors=0"
    if case=="exclusive":
        return text=="match=0 clear=1 other_page=1 first=77 second=23"
    if case=="mte":
        return text=="allocation_tags=3,5,5,7,7 bytes_and_canaries=1 pointer_ops=1"
    raise ValueError(case)

def main():
    p=argparse.ArgumentParser()
    p.add_argument("reference",type=Path);p.add_argument("mode");p.add_argument("--root",type=Path)
    a=p.parse_args()
    cat=json.loads((a.reference/"manifest.json").read_text())["category"]
    if cat not in CASES: return
    elf=(a.reference/"memory-aux").resolve()
    native=a.mode=="native";qemu=a.mode=="qemu"
    if native:
        subprocess.run(["cc","-O2","-static","-pthread","-march=armv8.5-a+memtag","-o",elf,
                        HERE/"memory-system.c"],check=True)
    ref=(json.loads((a.reference/f"aux-{'native' if qemu else 'qemu'}.json").read_text())
         if not native else {})
    command=[str(elf)] if native else ["qemu-aarch64","-cpu","max",str(elf)] if qemu else [
        "bash",str(HERE/"run-guest.sh"),a.mode,str(a.root.resolve()),str(elf)]
    rows={}
    for case in CASES[cat]:
        start=time.monotonic()
        try:
            r=subprocess.run(command+[case],capture_output=True,timeout=90,check=False,text=True)
            data=r.stdout.strip()
            row={"returncode":r.returncode,"value":data,"status":"failed","stderr":r.stderr[-1600:]}
            if r.returncode==0 and validate(case,data):
                if case.endswith("-values"):
                    marker=("supplementary ordering capture: writer completion flag observed" if case.startswith("ordering")
                            else "supplementary value capture: all four release/acquire completion flags observed")
                    if marker not in r.stderr.splitlines():
                        raise ValueError(f"{case}: missing independent completion marker")
                    row["completion"]="release/acquire flags"
                if not native and ref[case]["status"]!="passed":
                    raise ValueError(f"{case}: no complete independently computed reference")
                if not native and ref[case]["value"]!=data:
                    raise ValueError(f"{case}: independent reference disagreed: {ref[case]['value']!r} vs {data!r}")
                # Mutate a field that each test actually measures. Never accept
                # a negative based on exit status alone.
                invalid=data.replace("offset=0","offset=1").replace("chain=16385","chain=16384").replace("other_page=1","other_page=0").replace("ordering_errors=0","ordering_errors=1").replace("=3,5,5,7,7","=3,5,0,7,7")
                if invalid==data or validate(case,invalid): raise ValueError("negative mutation not detected")
                row["status"]="passed";row["negative"]="wrong field rejected"
            elif case=="mte" and r.returncode==77 and not qemu:
                row["status"]="unavailable-no-MTE-HWCAP"
            elif case.startswith("threads-") and native and r.returncode==-signal.SIGILL:
                row["status"]="unavailable-native-LSE"
        except subprocess.TimeoutExpired as e:
            def captured(data):
                if isinstance(data,bytes): return data.decode("utf-8","replace")
                return data or ""
            row={"status":"failed","error":str(e),"value":captured(e.stdout)[-1600:],
                 "stderr":captured(e.stderr)[-4096:],"returncode":None}
        except (OSError,ValueError) as e:
            row={"status":"failed","error":str(e)}
        row["seconds"]=round(time.monotonic()-start,3)
        rows[case]=row
        print(case,json.dumps(row,sort_keys=True),flush=True)
    path=(a.reference if native or qemu else Path("."))/f"aux-{a.mode}.json"
    path.write_text(json.dumps(rows,indent=2))
    if any(v["status"]=="failed" for v in rows.values()):
        raise SystemExit(1)
if __name__=="__main__":main()
