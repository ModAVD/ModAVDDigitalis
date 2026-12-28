# SPDX-License-Identifier: Apache-2.0
"""Combine complete category-mode receipts, even when individual samples failed."""
import argparse
import json
import os
from pathlib import Path
import sys
sys.path.insert(0,str(Path(__file__).resolve().parent))
import oracle,descriptors,check,sigill_protocol,severity,guest_caps


def system_registers(corpus,tier,by_key):
    # Inventory only: an unidentified / privileged operand is NOT exercised
    # merely to fill the table. Preserve each exact original encoding, guest
    # access and actual three-mode receipt instead of implying a value pass.
    import system
    system_names={**{k:v.upper() for k,v in system.SYS.items()},**system.READ_MODEL,
                  0xd53b2400:"RNDR (status only)",0xd53b2420:"RNDRRS (status only)"}
    labels=["encoding","mnemonic","architectural_operand","Rt","decoder_lite_heavy",
            "interpret-only","lite-translate-or-interpret","two-gear"]
    result=["\t".join(labels)]
    for key,mn in sorted(corpus.items()):
        if mn not in ("mrs","msr","mrrs","msrr","sys","sysl","sysp","smstart","smstop"):continue
        n=int(key,16);op0=(n>>19)&3;op1=(n>>16)&7;crn=(n>>12)&15;crm=(n>>8)&15;op2=(n>>5)&7
        if mn in ("smstart","smstop"):operand=f"SVCR mask={(n>>9)&3} value={(n>>8)&1}";rt="-"
        elif mn=="msr" and not op0 and crn==4 and (n&31)==31:
            operand=f"PSTATE immediate op1={op1},op2={op2},imm4={crm}";rt="-"
        else:
            operand=system_names.get(n&~31,f"S{op0}_{op1}_C{crn}_C{crm}_{op2}")
            rt=str(n&31)
        rows=by_key.get(key,{})
        result.append("\t".join((key,mn,operand,rt,"/".join("1" if flag else "0" for flag in tier.get(key,())),
                                 *(rows.get(mode,{}).get("status","not measured") for mode in oracle.MODES))))
    return "\n".join(result)+"\n"

def main():
    p=argparse.ArgumentParser()
    p.add_argument("refs",type=Path);p.add_argument("results",type=Path)
    p.add_argument("inventory",type=Path)
    p.add_argument("--require-closed",action="store_true",help="final cross-batch gate after both A6 and A7 are merged")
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
    decoder_defined_guest_undefined=[]
    faults_with_suspect_frame=[]
    advertised_missing=[]
    pending_signal_abi=[]
    sigill_rows=[]
    known_values=check.load_known()
    for category in descriptors.CATEGORIES:
        try:
            manifest=json.loads((a.refs/category/"manifest.json").read_text())
            entries={e["key"]:e for c in manifest["chunks"] for e in c["entries"]}
        except (OSError,ValueError,TypeError,KeyError) as exc:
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
            caps=report.get("guest_caps")
            if caps is None or "error" in caps: errors.append(f"{category}/{mode}: missing guest HWCAP receipt: {caps}")
            if report["mode"]!=mode or report["category"]!=category or report["seed"]!=manifest["seed"] or set(got)!=set(entries):
                errors.append(f"{category}/{mode}: incomplete or mismatched shard")
            mode_totals[category,mode]=(len(got),report["elapsed"])
            for key,entry in got.items():
                by_key.setdefault(key,{})[mode]=entry
                if entry.get("guest_fault_pc") is not None:
                    claim=guest_caps.claim(caps,entry)
                    source=entry.get("source","-")
                    defined=support[entry["word"]][0]
                    classification=("missing independent evidence" if source not in ("native+qemu","qemu","native+qemu-undefined")
                        else "all three saw SIGILL" if source=="native+qemu-undefined"
                        else "error: decoder claims support, reference has value" if defined
                        else "decoder unsupported; architectural reference has value")
                    sigill_rows.append({"class":classification,"key":key,"asm":entry["asm"],"mode":mode,
                        "defined":support[entry["word"]][0],"reference":entry.get("source","-"),
                        "pc":entry.get("guest_fault_pc"),"stage":entry.get("guest_fault_stage"),
                        "status":entry["status"],**claim,"caps":caps})
                if getattr(descriptors.OWNERS[category],"observe_tiers",False) and entry["status"] in ("passed","known-failure"):
                    paths=entry.get("executed_paths","")
                    if len(paths)!=entry["case_count"] or set(paths)-set("HLIhl"):
                        errors.append(f"{key}/{mode}: missing runtime tier witness for formal FP input")
                if entry.get("system_compared"):
                    tail=descriptors.OWNERS[category].tail_inputs(manifest["seed"],manifest["weekly"])
                    if tail>=entry["case_count"]: tail=0
                    limit=entry["case_count"]-tail
                    random=entry.get("random_mismatches",[])
                    reviewed={d["field"] for i in range(limit)
                              for d in known_values.get((key,mode,i),{}).get("diffs",[])}
                    unlisted=[check.system_random_novel_fields(r["diffs"],reviewed) for r in random]
                    if (entry.get("fixed_input_count")!=limit or entry.get("random_input_count")!=tail
                            or entry.get("random_wrong_inputs")!=len(random)
                            or entry.get("random_novel_inputs")!=sum(map(bool,unlisted))
                            or len({r["case"] for r in random})!=len(random)
                            or any(not limit<=r["case"]<entry["case_count"] or not r["diffs"]
                                   or r.get("unreviewed_fields")!=novel for r,novel in zip(random,unlisted))):
                        errors.append(f"{key}/{mode}: incomplete random-input value receipt")
                    if any(unlisted) and entry["status"] not in ("failed","unexpected-pass"):
                        errors.append(f"{key}/{mode}: unlisted random wrong register not failed")
                if mode=="two-gear":
                    defined,lite,heavy=support[entry["word"]]
                    if defined and heavy and not lite and entry["status"]!="undefined-confirmed":
                        if entry["expected_tier"]!="heavy" or not entry.get("heavy_before") or not entry.get("tier_after"):
                            errors.append(f"{key}: heavy-only test missing heavy evidence")
                        elif entry["status"] in ("passed","known-failure"):
                            heavy_only_passed.append(key)
                if entry.get("advertised_missing"): advertised_missing.append((key, mode))
                if entry.get("frame_review_pending"):
                    pending_signal_abi.append((key,mode,entry["source"],entry["frame"]))
                if entry.get("observed_positive_reference") and entry["status"]!="undefined-confirmed":
                    faults_with_suspect_frame.append((key,mode))
                if entry["status"]=="undefined-confirmed":
                    undefined_confirmations.append((key,mode))
                    if support[entry["word"]][0]:
                        decoder_defined_guest_undefined.append((key,mode,entry.get("source","-"),entry.get("guest_fault_pc")))
                    if entry.get("reference_supported"):
                        native_defined_guest_undefined.append((key,mode))
                if entry["status"] not in ("passed","known-failure","undefined-confirmed"):
                    errors.append(f"{category}/{key}/{mode}: {entry['status']} {entry.get('error','')}")
    import supplement
    supplement_status=[]
    for category, expected_programs in supplement.PROGRAMS.items():
        for mode in ("native","qemu",*oracle.MODES):
            parent=a.refs if mode in ("native","qemu") else a.results
            path=parent/category/f"{mode}-supplement.json"
            if not path.is_file():
                errors.append(f"{category}/{mode}: missing supplemental receipts")
                continue
            result=json.loads(path.read_text())
            if set(result)!=set(expected_programs):
                errors.append(f"{category}/{mode}: partial or unplanned supplementary program set")
            for program,record in result.items():
                ok=record.get("mode")==mode and record.get("exit")==0 and bool(record.get("output"))
                if program=="cache-rewrite":
                    try: actual_cases=json.loads(record.get("output") or "{}")
                    except (ValueError,TypeError): actual_cases={}
                    if not isinstance(actual_cases,dict): actual_cases={}
                    if set(actual_cases)!={"0","1"} or set(record.get("pending_cases",{}))!={"2"}:
                        errors.append(f"{category}/{mode}: partial or unplanned cache case inventory")
                    supplement_status.append(f"cache-rewrite case 2, {mode}: pending (worker-thread publication); not a pass")
                    if a.require_closed: errors.append(f"final closure: cache rewrite case 2 pending in {mode}")
                supplement_status.append(f"{category}: {program}, {mode}: {'passed' if ok else 'FAILED'} (scheduled cases only)")
                if not ok: errors.append(f"{category}/{mode}/{program}: {record}")
    # A mode count can hide two missing modes for a given word. Only a
    # complete three-mode set is an undefined instruction confirmation.
    undefined_modes={}
    for key,mode in undefined_confirmations:
        undefined_modes.setdefault(key,set()).add(mode)
    full_undefined={k for k,modes in undefined_modes.items() if modes==set(oracle.MODES)}
    partial_undefined=set(undefined_modes)-full_undefined
    for key,mode,case in check.load_known():
        entry=by_key.get(key,{}).get(mode)
        if entry is None or not 0<=case<entry["case_count"]:
            errors.append(f"known failure is no longer tested: {key}/{mode}/{case}")
    # The same gate as the per-mode checker, recomputed from the receipts.
    known_sigill=sigill_protocol.read_known(oracle.HERE/"known-sigill.txt")
    seen_sigill={(key,mode):by_key[key][mode].get("source") for key,mode in undefined_confirmations
                 if sigill_protocol.needs_review(by_key[key][mode].get("source"))}
    # The signal can be genuine even if the kernel metadata is wrong. Track
    # a verified positive reference and exact fault PC independently, but
    # never change failed/known-frame status into a passing value result.
    for key,modes in by_key.items():
        for mode,entry in modes.items():
            src=entry.get("observed_positive_reference")
            if src and entry.get("observed_undefined_at_site") and entry.get("guest_fault_pc")==entry.get("pc"):
                seen_sigill[key,mode]=src
    for item in sorted(known_sigill.keys()|seen_sigill.keys()):
        if known_sigill.get(item)!=seen_sigill.get(item):
            errors.append(f"SIGILL list and results differ: {item[0]}/{item[1]}: "
                          f"listed {known_sigill.get(item)}, observed {seen_sigill.get(item)}")
    # The per-mode checker binds every wrong value; the aggregate independently
    # catches retired categories or keys for which the checker never ran.
    known_fp_inputs=known_fp_rows=0
    fp_index={}
    for path in sorted((oracle.HERE/"known-fp").glob("*.json")):
        spec=json.loads(path.read_text())
        category,mode=spec["category"],spec["mode"]
        if category not in descriptors.CATEGORIES or mode not in oracle.MODES or path.name!=f"{category}--{mode}.json":
            errors.append(f"unexpected or unscheduled FP error manifest: {path.name}")
            continue
        for key in spec["rows"]:
            entry=by_key.get(key,{}).get(mode,{})
            if entry.get("status")!="known-failure" or not entry.get("wrong_value_inputs"):
                errors.append(f"reviewed numerical discrepancy no longer has a matching result: {category}/{key}/{mode}")
            else:
                known_fp_inputs+=entry["wrong_value_inputs"]
                known_fp_rows+=1
                fp_index.setdefault(category,{}).setdefault(key,{})[mode]=entry["wrong_value_inputs"]
    # Keep candidate changes apart from reviewed expectations. Cases in these
    # receipts refer to their mode shard; old and proposed tuples include tier
    # plus exact expected/actual bytes. No result file is an acceptance list.
    with Path("fp-baseline-transition.jsonl").open("w") as audit:
        for key,modes in sorted(by_key.items()):
            for mode,e in sorted(modes.items()):
                if transition:=e.get("baseline_changes"):
                    audit.write(json.dumps({"key":key,"word":e["word"],"mode":mode,
                        "asm":e["asm"],"first_new_input":e.get("added_fixed_start"),
                        "cases":transition},separators=(",",":"))+"\n")
    severity_lines,severe_index=severity.summarize(by_key)
    sigill_rows.sort(key=lambda r:(not r["claimed"],not r["defined"],r["key"],r["mode"]))
    with Path("guest-sigill-claims.jsonl").open("w") as f:
        for r in sigill_rows: f.write(json.dumps(r,separators=(",",":"))+"\n")
    lines=["# ARM64 comparisons",*severity_lines,"", "## Actual guest SIGILL and advertised support",
           "An independent numeric oracle, decoder-defined status and advertised feature claims are distinct. These are never value passes.","",
           "Guest HWCAP words and guest-visible Features (not host capabilities): `guest-sigill-claims.jsonl`.","",
           "| Encoding | Instruction | Mode | Decoder defined | Independent source | Required feature | Guest HWCAP | Guest Features | Result class |",
           "|---|---|---|---|---|---|---|---|---|"]
    for r in sigill_rows:
        lines.append(f"| `{r['key']}` | {r['asm']} | {r['mode']} | {r['defined']} | {r['reference']} | "+
                     f"{','.join(r['required'] or ['unknown'])} | {r['auxv']} | {r['cpuinfo']} | {r['class']} ({r['status']}) |")
    severity_index_at=len(severity_lines)+1
    lines.extend(["", "## A7 advertised optional features that faulted"])
    for key,mode in sorted(advertised_missing):
        r=by_key[key][mode]
        lines.append(f"- {key} ({r.get('feature_name','?')}), {mode}: HWCAP={r.get('hwcap_claim','?')}, cpuinfo={r.get('cpuinfo_claim','?')} — {r.get('error','missing')}")
    if not advertised_missing: lines.append("None observed in the available receipts; see missing-shard failures below.")
    lines.extend(["", "## Known wrong results"])
    lines.append(f"Scalar FP and Advanced SIMD: {known_fp_inputs} confirmed wrong input observations in {known_fp_rows} variant/mode rows (not passing results). See tests/insn/known-fp/README.md and the exact per-input manifests.")
    # The GitHub step summary has a 1 MiB ceiling. Enumerate *every* wrong
    # variant/mode here; link its full input/expected/actual/tier tables rather
    # than printing hundreds of thousands of duplicate register snapshots.
    repo=os.getenv("GITHUB_REPOSITORY","")
    sha=os.getenv("GITHUB_SHA","")
    version=f"{os.getenv('GITHUB_SERVER_URL','https://github.com')}/{repo}/blob/{sha}/tests/insn/known-fp/" if repo and sha else "tests/insn/known-fp/"
    for category,items in sorted(fp_index.items()):
        lines += ["",f"<details><summary>{category}: {len(items)} affected test variants, all listed</summary>","",
                  "Per-input expected/actual bytes and measured tiers: "+", ".join(
                      f"[{mode}]({version}{category}--{mode}.json)" for mode in oracle.MODES),"",
                  "| Encoding / variant | Instruction | "+" | ".join(oracle.MODES)+" |",
                  "|---|---|"+"---:|"*len(oracle.MODES)]
        for key,modes in sorted(items.items()):
            asm=next(iter(by_key[key].values()))["asm"].split()[0]
            lines.append(f"| `{key}` | {asm} | "+" | ".join(str(modes.get(mode,"-")) for mode in oracle.MODES)+" |")
        lines += ["","</details>",""]
    listed=[]; grouped={}
    for s in (oracle.HERE.parent/"known-failures.txt").read_text().splitlines():
        if not s or s.startswith("#"): continue
        if s.startswith("insn "):
            item=json.loads(s[5:])
            if "modes" in item or "table" in item:
                for r in check.table_records(item):
                    grouped.setdefault((r["key"],r["mode"],r.get("reason","")),[]).append(r["case"])
                continue
        listed.append(s)
    for (key,mode,reason),cases in sorted(grouped.items()):
        listed.append(f"{key} / {mode}: {len(cases)} exact fixed-input discrepancy records; {reason}")
    lines.extend(["- "+s for s in listed] or ["None."])
    counts={"supported-pending":0,"decoder-undefined-unverified":0,"not-classified":0}
    pending_rows=[]
    for word,mn in pending.items():
        state="not-classified" if word not in support else "supported-pending" if support[word][0] else "decoder-undefined-unverified"
        counts[state]+=1
        pending_rows.append(f"{word}\t{mn}\t{state}")
    Path("pending.tsv").write_text("encoding\tmnemonic\tstate\n"+"\n".join(pending_rows)+"\n")
    deferred=[];open_deferred=[]
    for line in (oracle.HERE/"deferred-encodings.txt").read_text().splitlines():
        if line and not line.startswith("#"):
            word,name,reason=line.split(maxsplit=2)
            receipt=support.get(word)
            modes=by_key.get(word,{})
            checks=",".join(f"{m}:{modes[m]['status']}" for m in oracle.MODES if m in modes)
            if reason.startswith("property-only:") or set(modes)!=set(oracle.MODES) or any(row["status"] not in ("passed","undefined-confirmed") for row in modes.values()):
                open_deferred.append(word)
            deferred.append(f"{word}\t{name}\t{reason}\t{receipt if receipt is not None else 'unmeasured'}\t{checks or 'no runtime receipts'}")
    table=["encoding\tmode\treference\tfeature\tguest_hwcap\tguest_arm_cpuinfo\tstatus\tobserved_si_code"]
    for key,mode in sorted(set(native_defined_guest_undefined)|set(advertised_missing)|set(faults_with_suspect_frame)):
        rec=by_key[key][mode]
        table.append("\t".join(map(str,(key,mode,rec.get("source",rec.get("observed_positive_reference","see independent receipt")),rec.get("feature_name","unknown"),
                     rec.get("hwcap_claim","unknown"),rec.get("cpuinfo_claim","unknown"),rec["status"],rec.get("last_signal",{}).get("si_code","not reported")))))
    Path("native-defined-guest-undefined.tsv").write_text("\n".join(table)+"\n")
    Path("decoder-defined-guest-undefined.tsv").write_text("encoding\tmode\treference\tguest_fault_pc\n"+"".join(
        f"{key}\t{mode}\t{source}\t{pc}\n" for key,mode,source,pc in sorted(decoder_defined_guest_undefined)))
    Path("system-registers.tsv").write_text(system_registers(corpus,support,by_key))
    Path("deferred.tsv").write_text("encoding\tname\treason\tdecode/lite/heavy_receipt\truntime receipts\n"+"\n".join(deferred)+"\n")
    Path("pending-signal-abi.tsv").write_text("encoding\tmode\tpositive_reference\tguest_frame\n"+"".join(
        "\t".join(row)+"\n" for row in sorted(pending_signal_abi)))
    if a.require_closed:
        if pending_signal_abi: errors.append(f"final closure: {len(pending_signal_abi)} single-reference ABI observations still pending")
        if pending: errors.append(f"final closure: {len(pending)} original words still pending")
        if open_deferred: errors.append("final closure: deferred words with missing runtime evidence "+", ".join(open_deferred))
        if partial_undefined: errors.append("final closure: incomplete three-mode undefined receipts "+", ".join(sorted(partial_undefined)))
    lines += ["",f"Heavy-only (lite=0,heavy=1) inventory: {heavy_only_full} words; "
              f"selected and evidenced: {len(heavy_only_passed)} entries: {', '.join(heavy_only_passed)}.",
              f"Verified as undefined in all three modes (not value passes): {len(full_undefined)} word/chain entries; "
              f"partial: {len(partial_undefined)}, per-mode receipts: {len(undefined_confirmations)}.",
              f"Independent ARM/QEMU values exist but Digitalis raises undefined: {len(native_defined_guest_undefined)} encoding/mode entries.",
              f"Decoder marked defined, but actual guest execution signaled SIGILL: {len(decoder_defined_guest_undefined)} encoding/mode entries.",
              f"Pending signal ABI: {len(pending_signal_abi)} exact word/mode observations (QEMU executes, physical Arm lacks the option). Guest SIGILL is measured; full ABI is neither a numerical pass nor a confirmed two-reference mismatch. See pending-signal-abi.tsv.",
              f"Deferred word inventory: {len(deferred)}; lacking complete three-mode evidence: {len(open_deferred)}.",
              f"Corpus words {len(corpus)}; this batch schedules {len(original)} corpus words, "
              f"{len(selected)} including field variants. Remaining: {counts}.",
              "Undefined receipts are not counted as guest SIGILL tests unless all three modes confirm them.",
              "", "## Timings", "| Category | Mode | Encodings (with chains) | Seconds |",
              "|---|---|---:|---:|"]
    for (cat,mode),(count,elapsed) in sorted(mode_totals.items()):
        lines.append(f"| {cat} | {mode} | {count} | {elapsed:.2f} |")
    lines += ["","## Independent whole-program and EL0 property receipts",
              *("- "+s for s in supplement_status)]
    fp_wrong=sum(e.get("wrong_value_inputs",0) for modes in by_key.values() for e in modes.values())
    fp_known=sum(e.get("wrong_value_inputs",0) for modes in by_key.values() for e in modes.values()
                 if e["status"]=="known-failure")
    if fp_wrong:
        lines.extend(["", f"Numerically wrong formal FP inputs: {fp_wrong}; of these, exactly matched known wrong results: {fp_known}. These are not value passes."])
    fp_random=sum(e.get("random_wrong_inputs",0) for modes in by_key.values() for e in modes.values()
                  if "executed_paths" in e)
    if fp_random:
        lines.extend(["", f"Wrong results on this run's own random inputs: {fp_random}, counted apart from the reviewed list. New register combinations, or a default-FPCR numerical error unlike those on the fixed inputs of the same test, fail the gate."])
    system_rows=[e for modes in by_key.values() for e in modes.values() if e.get("system_compared")]
    if system_rows:
        lines.extend(["", f"Crypto and EL0 random wrong inputs: {sum(e['random_wrong_inputs'] for e in system_rows)}; "
                      f"{sum(e['random_novel_inputs'] for e in system_rows)} contain a register not listed for that test and mode, "
                      "which fails the gate. The others are recorded only (not passing values): see random_mismatches in the shard JSON."])
    observed = {}
    for modes in by_key.values():
        for mode, entry in modes.items():
            if "executed_paths" in entry:
                totals = observed.setdefault(mode, {k:0 for k in "HLIhl"})
                for k in totals:
                    totals[k] += entry["executed_paths"].count(k)
    if observed:
        lines += ["", "## Formal FP execution paths", "Observed paths, including inputs with numerical mismatches; these counts do not denote value passes.", "",
                  "| Mode | Heavy | Lite | Interpreter | Heavy to interpreter | Lite to interpreter |",
                  "|---|---:|---:|---:|---:|---:|"]
        for mode, counts in sorted(observed.items()):
            lines.append("| "+mode+" | "+" | ".join(str(counts[k]) for k in "HLIhl")+" |")
    lines += ["",f"Failures (including missing receipts): {len(errors)}."]
    lines.extend("- "+err for err in errors[:40])
    print("\n".join(lines))
    if dest:=os.getenv("GITHUB_STEP_SUMMARY"):
        # GitHub truncates a step summary at 1 MiB. Keep the complete coverage
        # and severe-input index in the artifact even if its preview is long.
        text="\n".join(lines)+"\n"
        raw=text.encode()
        if len(raw)>750_000:
            text=raw[:730_000].decode(errors="ignore")+"\n\nFull untruncated report: insn-coverage artifact.\n"
        with open(dest,"a") as f:f.write(text)
    lines[severity_index_at:severity_index_at]=["",*severe_index,""]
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
