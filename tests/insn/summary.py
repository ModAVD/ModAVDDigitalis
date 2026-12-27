# SPDX-License-Identifier: Apache-2.0
"""Combine complete category-mode receipts, even when individual samples failed."""
import argparse
import json
import os
from pathlib import Path
import sys
sys.path.insert(0,str(Path(__file__).resolve().parent))
import oracle,integer,check


def main():
    p=argparse.ArgumentParser()
    p.add_argument("refs",type=Path);p.add_argument("results",type=Path)
    p.add_argument("inventory",type=Path)
    a=p.parse_args()
    corpus=oracle.read_corpus(a.inventory/"arm64_decoder_encodings.txt")
    selected,original=integer.inventory(corpus)
    support=check.load_receipts(a.inventory)
    errors=[]
    if not set(corpus)<=support.keys() or not set(selected)<=support.keys():
        errors.append("missing per-word support inventory")
    pending=oracle.read_corpus(oracle.HERE/"not-yet-tested.txt",allow_empty=True)
    by_key={}
    mode_totals={}
    for category in integer.CATEGORIES:
        manifest=json.loads((a.refs/category/"manifest.json").read_text())
        entries={e["key"]:e for c in manifest["chunks"] for e in c["entries"]}
        # Check planned inventory against an independent reconstruction.
        want={w for w,f in selected.items() if f.category==category}
        if want!={w for w in entries if not w.endswith("-chain")}:
            errors.append(category+": missing or extra encoding in manifest")
        for mode in oracle.MODES:
            path=a.results/category/f"{mode}.json"
            if not path.exists():
                errors.append(f"{category}/{mode}: missing shard");continue
            report=json.loads(path.read_text())
            got=report["rows"]
            if report["mode"]!=mode or report["category"]!=category or report["seed"]!=manifest["seed"] or set(got)!=set(entries):
                errors.append(f"{category}/{mode}: incomplete or mismatched shard")
            mode_totals[category,mode]=(len(got),report["elapsed"])
            for key,entry in got.items():
                by_key.setdefault(key,{})[mode]=entry
                if entry["status"] not in ("passed","known-failure","undefined-confirmed"):
                    errors.append(f"{category}/{key}/{mode}: {entry['status']} {entry.get('error','')}")
    lines=["# ARM64 comparisons","## Known wrong results"]
    listed=[s for s in (oracle.HERE.parent/"known-failures.txt").read_text().splitlines() if s and not s.startswith("#")]
    lines.extend(["- "+s for s in listed] or ["None."])
    counts={"supported-pending":0,"decoder-undefined-unverified":0,"not-classified":0}
    pending_rows=[]
    for word,mn in pending.items():
        state="not-classified" if word not in support else "supported-pending" if support[word][0] else "decoder-undefined-unverified"
        counts[state]+=1
        pending_rows.append(f"{word}\t{mn}\t{state}")
    Path("pending.tsv").write_text("encoding\tmnemonic\tstate\n"+"\n".join(pending_rows)+"\n")
    lines += ["",f"Corpus words {len(corpus)}; this batch schedules {len(original)} corpus words, "
              f"{len(selected)} including field variants. Remaining: {counts}.",
              "Undefined receipts are not counted as guest SIGILL tests unless all three modes confirm them.",
              "", "## Timings", "| Category | Mode | Encodings (with chains) | Seconds |",
              "|---|---|---:|---:|"]
    for (cat,mode),(count,elapsed) in sorted(mode_totals.items()):
        lines.append(f"| {cat} | {mode} | {count} | {elapsed:.2f} |")
    lines += ["",f"Failures (including missing receipts): {len(errors)}."]
    lines.extend("- "+err for err in errors[:40])
    print("\n".join(lines))
    if dest:=os.getenv("GITHUB_STEP_SUMMARY"):
        with open(dest,"a") as f:f.write("\n".join(lines)+"\n")
    lines+=["","| Encoding | Instruction | Mode | Expected tier | Source | Status |",
             "|---|---|---|---|---|---|"]
    for key,modes in sorted(by_key.items()):
        for mode,entry in modes.items():
            lines.append(f"| {key} | {entry['asm']} | {mode} | {entry['expected_tier']} | "
                         f"{entry.get('source','-')} | {entry['status']} |")
    Path("coverage.md").write_text("\n".join(lines)+"\n")
    Path("errors.json").write_text(json.dumps(errors,indent=2))
    if errors: raise SystemExit(1)


if __name__=="__main__":main()
