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
    memory_excluded=["encoding\tmnemonic\toperand_constraint\tstatus"]
    mem=next((m for m in descriptors.MODULES if m.__name__=="memory"),None)
    if mem:
        for w,mn in pending.items():
            n=int(w,16); f=mem.form(n,mn)
            if f and (why:=mem.restricted(n,f)):
                memory_excluded.append(f"{w}\t{mn}\t{why}\tuncertain-operand-only; not a value pass")
    Path("memory-operand-constraints.tsv").write_text("\n".join(memory_excluded)+"\n")
    by_key={}
    mode_totals={}
    heavy_only_full=sum(defined and heavy and not lite for defined,lite,heavy in support.values())
    heavy_only_passed=[]
    undefined_confirmations=[]
    native_defined_guest_undefined=[]
    both_references_undefined=[]
    for category in descriptors.CATEGORIES:
        manifest_path=a.refs/category/"manifest.json"
        if not manifest_path.is_file():
            errors.append(category+": missing reference manifest; other categories still summarized")
            continue
        manifest=json.loads(manifest_path.read_text())
        entries={e["key"]:e for c in manifest["chunks"] for e in c["entries"]}
        # Check planned inventory against an independent reconstruction.
        expected={k for k,_,_ in descriptors.entries(selected,category)}
        if expected!=set(entries):
            errors.append(category+": missing or extra encoding/flag-chain in manifest")
        memory=category.startswith("mem-")
        references={}
        if memory:
            for ref in ("native","qemu"):
                path=a.refs/category/f"{ref}.json"
                if not path.is_file():
                    errors.append(f"{category}: missing {ref} reference receipt")
                    continue
                report=json.loads(path.read_text())
                if (report["mode"]!=ref or report["category"]!=category
                        or report["seed"]!=manifest["seed"] or set(report["rows"])!=set(entries)):
                    errors.append(f"{category}: incomplete or mismatched {ref} reference")
                references[ref]=report["rows"]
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
                if mode=="two-gear":
                    defined,lite,heavy=support.get(entry["word"],(False,False,False))
                    if defined and heavy and not lite and not (memory and entry["status"]=="undefined-confirmed"):
                        if entry["expected_tier"]!="heavy" or not entry.get("heavy_before") or not entry.get("tier_after"):
                            errors.append(f"{key}: heavy-only test missing heavy evidence")
                        elif entry["status"] in ("passed","known-failure"):
                            heavy_only_passed.append(key)
                if entry["status"]=="undefined-confirmed":
                    if memory and not check.exact_guest_undefined(entry.get("guest_undefined"),entries.get(key,{})):
                        errors.append(f"{category}/{key}/{mode}: no exact guest word/PC SIGILL")
                    else:
                        undefined_confirmations.append((key,mode))
                        if entry.get("source") in ("native+qemu","native-only-qemu-sigill"):
                            native_defined_guest_undefined.append((key,mode))
                if entry["status"] not in ("passed","known-failure","undefined-confirmed"):
                    errors.append(f"{category}/{key}/{mode}: {entry['status']} {entry.get('error','')}")
        if memory and set(references)=={"native","qemu"}:
            # One QEMU job cannot itself prove the candidate's undefined
            # behaviour. Validate its exact native/QEMU statuses, then require
            # actual target-level guest SIGILL independently in all three modes.
            for key,entry in entries.items():
                n=references["native"].get(key,{}); q=references["qemu"].get(key,{})
                if q.get("status") not in ("reference-awaiting-guest-undefined","undefined-confirmed"):
                    continue
                if n.get("status")!="native-unsupported" or n.get("signal")!=-4 or q.get("signal")!=-4:
                    errors.append(f"{category}/{key}: missing independent dual SIGILL")
                    continue
                modes=by_key.get(key,{})
                if (set(modes)!=set(oracle.MODES) or any(
                        row["status"]!="undefined-confirmed" or
                        row.get("source") not in ("native+qemu-undefined","native-and-pinned-qemu-sigill") or
                        not check.exact_guest_undefined(row.get("guest_undefined"),entry)
                        for row in modes.values())):
                    errors.append(f"{category}/{key}: both references unavailable; not undefined in all three guest modes")
                    continue
                both_references_undefined.append((category,key,entry["word"],entry["asm"]))
    Path("both-references-guest-undefined.tsv").write_text("category\tkey\tword\tassembly\n"+"\n".join(
        "\t".join(row) for row in both_references_undefined)+"\n")
    # The process-level scenarios have their own denominator; never turn a
    # missing HW capability or missing shard into an instruction value pass.
    import importlib.util
    spec=importlib.util.spec_from_file_location("memory_aux",oracle.HERE/"memory-aux.py")
    aux=importlib.util.module_from_spec(spec);spec.loader.exec_module(aux)
    aux_rows=["category\tmode\tcase\tstatus\tvalue\tnegative"]
    no_mte=[]
    for category,cases in aux.CASES.items():
        for mode in ("native","qemu",*oracle.MODES):
            path=(a.refs if mode in ("native","qemu") else a.results)/category/f"aux-{mode}.json"
            if not path.is_file():
                errors.append(f"{category}/{mode}: missing auxiliary memory record");continue
            entries=json.loads(path.read_text())
            if set(entries)!=set(cases): errors.append(f"{category}/{mode}: incomplete memory scenario list")
            for case,row in entries.items():
                status=row["status"];value=row.get("value","");negative=row.get("negative","")
                aux_rows.append("\t".join((category,mode,case,status,value,negative)))
                if status=="passed" and aux.validate(case,value) and negative=="wrong field rejected":continue
                if case=="mte" and status=="unavailable-no-MTE-HWCAP" and mode!="qemu" and row.get("returncode")==77:
                    no_mte.append(mode);continue
                if case.startswith("threads-") and mode=="native" and status=="unavailable-native-LSE":continue
                errors.append(f"{category}/{mode}/{case}: missing valid independent value ({status})")
    Path("memory-scenarios.tsv").write_text("\n".join(aux_rows)+"\n")
    for key,mode,case in check.load_known():
        entry=by_key.get(key,{}).get(mode)
        if entry is None or not 0<=case<entry["case_count"]:
            errors.append(f"known failure is no longer tested: {key}/{mode}/{case}")
    lines=["# ARM64 comparisons","## Known wrong results"]
    listed=[s for s in (oracle.HERE.parent/"known-failures.txt").read_text().splitlines() if s and not s.startswith("#")]
    lines.extend(["- "+s for s in listed] or ["None."])
    lines.append("Tagged anonymous memory (not a value pass if unavailable): "+(", ".join(no_mte) if no_mte else "all active")+". See memory-scenarios.tsv.")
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
              f"Undefined confirmations (separate from value passes): {len(undefined_confirmations)}.",
              f"Dual-reference SIGILL and all three exact guest SIGILL confirmations: {len(both_references_undefined)} entries.",
              f"ARM-native values exist but Digitalis raises undefined: {len(native_defined_guest_undefined)} encoding/mode entries.",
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
