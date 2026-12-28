# SPDX-License-Identifier: Apache-2.0
"""Combine complete category-mode receipts, even when individual samples failed."""
import argparse
import json
import os
from pathlib import Path
import sys
sys.path.insert(0,str(Path(__file__).resolve().parent))
import oracle,descriptors,check


def main():
    p=argparse.ArgumentParser()
    p.add_argument("refs",type=Path);p.add_argument("results",type=Path)
    p.add_argument("inventory",type=Path)
    a=p.parse_args()
    corpus=oracle.read_corpus(a.inventory/"arm64_decoder_encodings.txt")
    selected,original=descriptors.inventory(corpus)
    support=check.load_receipts(a.inventory)
    errors=[]
    if not set(corpus)<=support.keys() or not set(selected)<=support.keys():
        errors.append("missing per-word support inventory")
    pending=oracle.read_corpus(oracle.HERE/"not-yet-tested.txt",allow_empty=True)
    by_key={}
    mode_totals={}
    heavy_only_full=sum(defined and heavy and not lite for defined,lite,heavy in support.values())
    heavy_only_passed=[]
    undefined_confirmations=[]
    native_defined_guest_undefined=[]
    for category in descriptors.CATEGORIES:
        try:
            manifest=json.loads((a.refs/category/"manifest.json").read_text())
            entries={e["key"]:e for c in manifest["chunks"] for e in c["entries"]}
        except (OSError,ValueError,KeyError,TypeError) as exc:
            errors.append(f"{category}: missing or invalid oracle manifest: {exc}")
            continue
        # Check planned inventory against an independent reconstruction.
        expected={k for k,_,_ in descriptors.entries(selected,category)}
        if expected!=set(entries):
            errors.append(category+": missing or extra encoding/flag-chain in manifest")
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
                if getattr(descriptors.OWNERS[category],"observe_tiers",False) and entry["status"] in ("passed","known-failure"):
                    paths=entry.get("executed_paths","")
                    if len(paths)!=entry["case_count"] or set(paths)-set("HLIhl"):
                        errors.append(f"{key}/{mode}: missing runtime tier witness for formal FP input")
                if mode=="two-gear":
                    defined,lite,heavy=support[entry["word"]]
                    if defined and heavy and not lite:
                        if entry["expected_tier"]!="heavy" or not entry.get("heavy_before") or not entry.get("tier_after"):
                            errors.append(f"{key}: heavy-only test missing heavy evidence")
                        elif entry["status"] in ("passed","known-failure"):
                            heavy_only_passed.append(key)
                if entry["status"] in ("undefined-confirmed","decoder-unsupported-confirmed"):
                    source=entry.get("source")
                    vector_receipt=getattr(descriptors.OWNERS[category],"observe_tiers",False)
                    valid_source=(source in ("native+qemu","qemu") if
                                  entry["status"]=="decoder-unsupported-confirmed" else
                                  source=="native+qemu-undefined")
                    if vector_receipt and (not valid_source or not
                            check.unsupported_guest_rejection(support[entry["word"]][0],
                                                               entry.get("guest_fault"),entries[key])):
                        errors.append(f"{category}/{key}/{mode}: missing exact unsupported guest/oracle receipt")
                    elif entry["status"]=="decoder-unsupported-confirmed" or entry.get("reference_supported"):
                        native_defined_guest_undefined.append((key,mode))
                    else:
                        undefined_confirmations.append((key,mode))
                if entry["status"] not in ("passed","known-failure","undefined-confirmed","decoder-unsupported-confirmed"):
                    errors.append(f"{category}/{key}/{mode}: {entry['status']} {entry.get('error','')}")
    for key,mode,case in check.load_known():
        entry=by_key.get(key,{}).get(mode)
        if entry is None or not 0<=case<entry["case_count"]:
            errors.append(f"known failure is no longer tested: {key}/{mode}/{case}")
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
    deferred=[]
    for line in (oracle.HERE/"deferred-encodings.txt").read_text().splitlines():
        if line and not line.startswith("#"):
            word,name,reason=line.split(maxsplit=2)
            receipt=support.get(word)
            deferred.append(f"{word}\t{name}\t{reason}\t{receipt if receipt is not None else 'unmeasured'}")
    Path("native-defined-guest-undefined.tsv").write_text("encoding\tmode\n"+"".join(
        f"{key}\t{mode}\n" for key,mode in sorted(native_defined_guest_undefined)))
    Path("deferred.tsv").write_text("encoding\tname\treason\tdecode/lite/heavy_receipt\n"+"\n".join(deferred)+"\n")
    lines += ["",f"Heavy-only (lite=0,heavy=1) inventory: {heavy_only_full} words; "
              f"selected and evidenced: {len(heavy_only_passed)} entries: {', '.join(heavy_only_passed)}.",
              f"Dual-reference unsupported guest confirmations (not value passes): {len(undefined_confirmations)}.",
              f"Decoder-unsupported-confirmed, independent numeric results exist (product support gaps, not value passes): {len(native_defined_guest_undefined)} encoding/mode entries.",
              f"Additional deferred words with explicit names/reasons: {len(deferred)}.",
              f"Corpus words {len(corpus)}; this batch schedules {len(original)} corpus words, "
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
