# SPDX-License-Identifier: Apache-2.0
"""Combine complete category-mode receipts, even when individual samples failed."""
import argparse
import json
import os
import re
import signal
from pathlib import Path
import sys
sys.path.insert(0,str(Path(__file__).resolve().parent))
import oracle,descriptors,check,sigill_protocol,severity,guest_caps,known_outcomes,word_lists,machines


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

def default_value_table(by_key):
    """Actionable instruction-name index from actual default-FPCR value receipts."""
    import vector
    grouped={}
    for key,modes in sorted(by_key.items()):
        for mode,entry in sorted(modes.items()):
            for d in entry.get("severity",{}).get("details",[]):
                if d.get("group")!="default" or d.get("fpcr")!=0:
                    continue
                op=d["asm"].split()[0].lower()
                if op in (".inst",".word"): op=entry.get("form",op)
                source=entry.get("source","missing reference receipt")
                group=grouped.setdefault(op,{"keys":set(),"dual":set(),"modes":set(),"example":d,"source":source})
                group["keys"].add(key)
                group["modes"].add(mode)
                if source=="native+qemu":
                    group["dual"].add(key)
                    if group["source"]!="native+qemu":
                        group["example"],group["source"]=d,source
    lines=["## Default FPCR: instructions with wrong numerical values",
           "Actual numerical differences only; NaN representation and flag-only rows are excluded. Count distinct fixture keys, not inputs or modes. Single-reference differences (tests without a dual-reference difference) are shown separately and are not confirmed known errors.",
           "The example lists the recorded operand registers in little-endian bytes (including the old destination), flags and case ID. The complete input record and every difference are in `severity-default-fz.jsonl`.","",
           "| Instruction | Tests (dual / other refs) | Modes | Example input / reference | Expected | Actual |",
           "|---|---:|---|---|---|---|"]
    for op,group in sorted(grouped.items()):
        d=group["example"]
        blob=bytes.fromhex(d["input_bytes"])
        # Show actual captured input bytes, not a reconstruction from mnemonic
        # semantics. Old destinations may be inputs in accumulator/merge forms.
        regs=list(dict.fromkeys(r for r,_,_ in vector.operands({"asm":d["asm"]}) if r in oracle.LAYOUT.offset))
        if not regs:
            n=int(d["encoding"],16)
            regs=list(dict.fromkeys(f"V{r}" for r in (n&31,n>>5&31,n>>16&31)))
        regs += ["NZCV","FPSR","FPCR"]
        inputs=", ".join(f"{r}={severity.field(blob,oracle.LAYOUT,r).hex()}" for r in regs)
        marked={m[0] for m in d.get("marks",[]) if len(m)>1}
        diff=next((v for v in d["diffs"] if v["field"] in marked),
                  next((v for v in d["diffs"] if v["field"] not in ("FPSR","NZCV")),d["diffs"][0]))
        modes=", ".join(mode for mode in oracle.MODES if mode in group["modes"])
        lines.append(f"| {op} | {len(group['keys'])} ({len(group['dual'])}/{len(group['keys']-group['dual'])}) | {modes} | `{d['key']}` {d['asm']}, case {d['case']} {d['mode']}/{d['tier']}, {group['source']}; {inputs} | {diff['field']}=`{diff['expected']}` | {diff['field']}=`{diff['actual']}` |")
    if not grouped:
        lines.extend(["","No default-FPCR numerical errors in the available receipts; see the missing-shard failures below."])
    return lines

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
    known_values=check.load_known()
    if not set(corpus)<=support.keys() or not set(selected)<=support.keys():
        errors.append("missing per-word support inventory")
    pending=oracle.read_corpus(oracle.HERE/"not-yet-tested.txt",allow_empty=True)
    not_tested=word_lists.not_tested()
    excluded=word_lists.scope(not_tested,"corpus")
    elsewhere=word_lists.elsewhere()
    try: word_lists.check_partition({w:mn for w,mn in corpus.items() if w not in original},pending,excluded,
                                    {w:row[0] for w,row in elsewhere.items()})
    except ValueError as exc: errors.append(f"word lists: {exc}")
    memory_excluded=["encoding\tmnemonic\toperand_constraint\tstatus"]
    mem=next((m for m in descriptors.MODULES if m.__name__=="memory"),None)
    if mem:
        for w,mn in {**pending,**excluded}.items():
            n=int(w,16); f=mem.form(n,mn)
            if f and (why:=mem.restricted(n,f)):
                memory_excluded.append(f"{w}\t{mn}\t{why}\tuncertain-operand-only; not a value pass")
    Path("memory-operand-constraints.tsv").write_text("\n".join(memory_excluded)+"\n")
    by_key={}
    natives=dict.fromkeys(descriptors.CATEGORIES)
    mode_totals={}
    heavy_only_full=sum(defined and heavy and not lite for defined,lite,heavy in support.values())
    heavy_only_passed=[]
    undefined_confirmations=[]
    native_defined_guest_undefined=[]
    decoder_defined_guest_undefined=[]
    dual_sigill=[]
    memory_decoder_unsupported=[]
    native_feature_gaps=[]
    pending_layout={}
    pending_words=mem.pending_words() if mem else {}
    index_tiers=["key\tword\tmode\tcase\tactual_path\tlite_entered\theavy_entered\tinterpreted\tnumeric_status\twitness_error"]
    faults_with_suspect_frame=[]
    advertised_missing=[]
    pending_signal_abi=[]
    sigill_rows=[]
    a9_caps={}
    a9_receipts=[]
    a9_seen_returns=set()
    seen_outcomes=set()
    refused_outcomes={}
    mode_caps={}
    pending_observations=["category\tkey\tmode\toutcome"]
    branch_pending_modes=[]
    branch_edges=[]
    for category in descriptors.CATEGORIES:
        native=a.refs/category/"native.json"
        if native.is_file():
            report=json.loads(native.read_text())
            natives[category]={"machine":report.get("machine"),
                               "rows":{key:{"status":row.get("status")} for key,row in report["rows"].items()}}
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
        memory=category.startswith("mem-")
        if memory:
            layout_selected=mem.layout_inventory(corpus)[0]
            full_entries={k:w for k,w,_ in descriptors.entries(layout_selected,category)}
            slots=[e for c in manifest["chunks"] for e in c.get("pending_layout_slots",[])]
            slot_keys={e["key"] for e in slots}
            if (len(slot_keys)!=len(slots) or slot_keys&set(entries) or
                    (slot_keys|set(entries))!=set(full_entries) or
                    any(full_entries.get(e["key"])!=e["word"] or e["word"] not in pending_words for e in slots)):
                errors.append(f"{category}: incomplete or incorrect reserved pending layout")
            for c in manifest["chunks"]:
                indices=[e["index"] for e in c["entries"]+c.get("pending_layout_slots",[])]
                if sorted(indices)!=list(range(len(indices))):
                    errors.append(f"{category}/{c['elf']}: pending layout changed dispatch indices")
            for e in slots:
                pending_layout.setdefault(e["word"],set()).add(e["key"])
        references={}
        fp_registry=bool(getattr(oracle.OWNERS[category],"observe_tiers",False))
        if memory or fp_registry:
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
            pending_observations+=[f"{category}\t{key}\t{mode}\t{seen}" for key,seen in
                                   sorted(report.get("pending_observations",{}).items())]
            caps=report.get("guest_caps")
            mode_caps[category,mode]=caps
            if caps is None or "error" in caps: errors.append(f"{category}/{mode}: missing guest HWCAP receipt: {caps}")
            if report["mode"]!=mode or report["category"]!=category or report["seed"]!=manifest["seed"] or set(got)!=set(entries):
                errors.append(f"{category}/{mode}: incomplete or mismatched shard")
            mode_totals[category,mode]=(sum(row["status"]!="not-measured" for row in got.values()),report["elapsed"])
            for key,entry in got.items():
                by_key.setdefault(key,{})[mode]=entry
                if memory and key == entry["word"] and key in oracle.a9_memory.ROSTER:
                    feature,advertised = oracle.a9_memory.capability(key,caps)
                    a9_caps.setdefault((feature,advertised,mode),set()).add(key)
                    if key in oracle.a9_memory.INDEX and (not entry.get("numeric_compared") or
                            entry.get("source")!="native+qemu" or entry.get("case_count",0)<1):
                        errors.append(f"{category}/{key}/{mode}: A9 requires the complete independent value comparison")
                    if key in oracle.a9_memory.INDEX and mode=="two-gear":
                        phases=entry.get("a9_phases",[])
                        count=entry.get("case_count",0)
                        if (count<6 or not oracle.a9_memory.complete_phases(
                                key,count,oracle.WARM_COUNT+1024,phases) or
                                phases[-1]["paths"]!=entry.get("memory_index_witness") or
                                phases[-1]["expected_sha256"]!=entry.get("reference_value_sha256") or
                                phases[-1]["actual_sha256"]!=entry.get("actual_value_sha256")):
                            errors.append(f"{key}/{mode}: incomplete phased heavy publication/path/value receipt")
                    path_counts={}
                    for witness in entry.get("memory_index_witness",[]):
                        p=witness["path"]
                        path_counts[p]=path_counts.get(p,0)+1
                    paths=", ".join(f"{p}:{n}" for p,n in sorted(path_counts.items()))
                    a9_receipts.append((key, mode, advertised, paths or "none", entry["status"]))
                if fp_registry and (receipt:=entry.get("fp_registry_reference")):
                    n=references.get("native",{}).get(key,{})
                    q=references.get("qemu",{}).get(key,{})
                    source=receipt["source"]
                    if (source!=entry.get("source") or q.get("source")!=source or
                            q.get("status")!="passed" or
                            (source=="native+qemu" and n.get("status")!="passed") or
                            (source=="qemu" and n.get("signal")!=-signal.SIGILL) or
                            source not in ("native+qemu","qemu")):
                        errors.append(f"{key}/{mode}: registry reference provenance mismatch")
                owner=descriptors.OWNERS[category]
                target=entries.get(key)
                reason=(owner.pending_mode(target,mode) if target and hasattr(owner,"pending_mode") else None)
                if reason:
                    if (entry["status"]!="not-measured" or entry.get("pending_mode_reason")!=reason
                            or entry["case_count"]!=0 or entry.get("tier_after") or entry.get("heavy_before")):
                        errors.append(f"{category}/{key}/{mode}: pending mode has a false execution receipt")
                    branch_pending_modes.append((key,mode,reason))
                    continue
                if category=="branch-cond" and target and isinstance(target.get("chain"),dict) and "producer" in target["chain"]:
                    edges=entry.get("branch_condition_edges")
                    if (not edges or edges.get("expected")!=edges.get("observed") or
                            not edges.get("observed") or set(edges["observed"])|set(edges.get("missing",[]))!={0,1} or
                            set(edges["observed"])&set(edges.get("missing",[])) or
                            bool(edges.get("missing"))!=bool(edges.get("reason"))):
                        errors.append(f"{key}/{mode}: missing or inconsistent actual branch-edge receipt")
                    else:
                        branch_edges.append((key,mode,edges))
                if memory and entry.get("numeric_compared"):
                    target=entries.get(key)
                    kind=check.memory_reference_kind(entry.get("source"),target,references.get("native",{}).get(key),
                                                     references.get("qemu",{}).get(key)) if target else None
                    if entry.get("source")!="native+qemu" or kind!="value" or not all(re.fullmatch(r"[a-f0-9]{64}",entry.get(field,""))
                            for field in ("reference_value_sha256","actual_value_sha256")):
                        errors.append(f"{key}/{mode}: numeric comparison without matching independent reference/value receipts")
                    tail=mem.tail_inputs(manifest["seed"],manifest["weekly"])
                    limit=entry["case_count"]-tail
                    random=entry.get("random_mismatches",[])
                    if (entry.get("fixed_input_count")!=limit or entry.get("random_input_count")!=tail or
                            entry.get("random_wrong_inputs")!=len(random)):
                        errors.append(f"{key}/{mode}: incomplete weekly memory value receipt")
                    reviewed={check.memory_field_class(d["field"]) for i in range(limit)
                              for d in known_values.get((key,mode,i),{}).get("diffs",[])}
                    random_cases=set(); novel_count=0
                    for r in random:
                        case=r["case"]
                        novel=check.memory_random_novel_fields(r["diffs"],reviewed)
                        if (not limit<=case<entry["case_count"] or case in random_cases or r["key"]!=key or
                                r["mode"]!=mode or r.get("unreviewed_fields")!=novel or not r["diffs"] or
                                not all(re.fullmatch(r"[a-f0-9]{"+str(oracle.RECORD*2)+r"}",r.get(field,""))
                                    for field in ("input_bytes","expected_bytes","actual_bytes")) or
                                not r.get("tier_basis") or r.get("tier") not in {"H","L","I","h","l","?"}):
                            errors.append(f"{key}/{mode}/{case}: invalid random memory mismatch receipt")
                        random_cases.add(case)
                        novel_count+=bool(novel)
                    if entry.get("random_novel_inputs")!=novel_count or (novel_count and entry["status"]!="failed"):
                        errors.append(f"{key}/{mode}: unreviewed random memory mismatch not failed")
                if category=="mem-index":
                    witnesses=entry.get("memory_index_witness",[])
                    if entry.get("numeric_compared"):
                        defined,lite,heavy=support[entry["word"]]
                        if len(witnesses)!=entry["case_count"]:
                            errors.append(f"{key}/{mode}: numeric comparison without complete memory-index witness")
                        for i,w in enumerate(witnesses):
                            path,error=check.memory_index_path(mode,defined,lite,heavy,w,entry["word"])
                            if path!=w.get("path") or error!=w.get("error"):
                                errors.append(f"{key}/{mode}/{i}: inconsistent memory-index witness")
                            if error and entry["status"]!="failed":
                                errors.append(f"{key}/{mode}/{i}: wrong executed tier treated as success")
                            index_tiers.append("\t".join((key,entry["word"],mode,str(i),path,
                                str(w["lite"]),str(w["heavy"]),str(w["interpreted"]),
                                entry.get("numeric_status",entry["status"]),error or "")))
                    elif entry["status"] in ("passed","known-failure"):
                        errors.append(f"{key}/{mode}: no independent formal value comparison")
                if entry.get("guest_fault_pc") is not None:
                    claim=({"required":None,"auxv":"unknown","cpuinfo":"unknown","claimed":False} if memory
                           else guest_caps.claim(caps,entry))
                    source=entry.get("source","-")
                    defined=support[entry["word"]][0]
                    classification=("undeclared extension that only QEMU runs: rightly refused"
                        if entry["status"]=="undefined-confirmed" and memory and known_outcomes.expects_undefined(key)
                        else "missing independent evidence" if source not in ("native+qemu","qemu","native+qemu-undefined")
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
                # The listed ones that only QEMU runs are judged with their references below.
                if entry["status"]=="undefined-confirmed" and not (memory and known_outcomes.expects_undefined(key)):
                    if memory:
                        target=entries.get(key)
                        kind=check.memory_reference_kind(entry.get("source"),target,
                                    references.get("native",{}).get(key),references.get("qemu",{}).get(key)) if target else None
                        if not check.exact_memory_sigill(entry,target) or kind is None:
                            errors.append(f"{category}/{key}/{mode}: no exact guest wire and independent reference receipts")
                            continue
                        if kind=="value":
                            if entry.get("source")!="native+qemu":
                                errors.append(f"{category}/{key}/{mode}: single-reference SIGILL cannot count as completed")
                                continue
                            if not re.fullmatch(r"[a-f0-9]{64}",entry.get("reference_value_sha256","")):
                                errors.append(f"{category}/{key}/{mode}: missing independently observed value digest")
                                continue
                            if not support[entry["word"]][0]:
                                memory_decoder_unsupported.append((category,key,mode,entry["word"],entry.get("source","-"),
                                     entry["reference_value_sha256"]))
                    undefined_confirmations.append((key,mode))
                    if support[entry["word"]][0]:
                        decoder_defined_guest_undefined.append((key,mode,entry.get("source","-"),entry.get("guest_fault_pc")))
                    if entry.get("reference_supported") and (not memory or
                            references.get("native",{}).get(key,{}).get("status")=="passed"):
                        native_defined_guest_undefined.append((key,mode))
                if entry["status"] not in ("passed","known-failure","undefined-confirmed"):
                    errors.append(f"{category}/{key}/{mode}: {entry['status']} {entry.get('error','')}")
        if memory and set(references)=={"native","qemu"}:
            for key,entry in entries.items():
                n=references["native"].get(key,{}); q=references["qemu"].get(key,{})
                if n.get("status")=="native-mops-feature-unavailable":
                    source="qemu-mops-native-feature-unavailable"
                    if check.memory_reference_kind(source,entry,n,q)!="value":
                        errors.append(f"{category}/{key}: missing exact native prerequisite feature gap or complete QEMU oracle")
                    else:
                        native_feature_gaps.append((category,key,entry["word"],n["guest_fault_word"],
                            hex(n["guest_fault_pc"]),hex(n["native_hwcap2"]),source))
                        for mode,row in by_key.get(key,{}).items():
                            if row["status"] in ("passed","known-failure","undefined-confirmed") and row.get("source")!=source:
                                errors.append(f"{category}/{key}/{mode}: lost single-reference provenance")
                known=known_outcomes.ROWS.get(key)
                if known:
                    # Recomputed from the receipts, not taken from the shard's own verdict.
                    kind=check.memory_reference_kind(known["reference"],entry,n,q)
                    for mode in oracle.MODES:
                        row=by_key.get(key,{}).get(mode,{})
                        listed=row.get("known_outcome")==known_outcomes.RUN
                        if known_outcomes.expects_undefined(key):
                            if (listed and row.get("status")=="undefined-confirmed" and known_outcomes.confirms_undefined(
                                    entry,row.get("source"),kind,mode_caps.get((category,mode)),check.guest_refusal(row,entry))):
                                refused_outcomes[key,mode]=check.guest_refusal(row,entry)
                                continue
                        elif (listed and row.get("status")=="known-failure" and
                                known_outcomes.accepts(row,entry,row.get("source"),kind)):
                            seen_outcomes.add((key,mode))
                            continue
                        errors.append(f"{category}/{key}/{mode}: listed outcome absent or changed")
                    continue
                if check.memory_reference_kind("native+qemu-undefined",entry,n,q)!="dual-sigill":
                    continue
                modes=by_key.get(key,{})
                if key in oracle.a9_memory.RETURN_WORDS:
                    # Only exact, independently measured ordinary full-record
                    # returns are known errors. Never turn a fault or a missing
                    # result into a value pass.
                    for mode in oracle.MODES:
                        row=modes.get(mode,{})
                        if (row.get("status")=="known-failure" and row.get("a9_return_registry")=="52516199862"
                                and oracle.a9_memory.matches_return(key,mode,row,oracle.RECORD)):
                            a9_seen_returns.add((key,mode))
                        else:
                            errors.append(f"{category}/{key}/{mode}: reviewed ordinary return absent or changed")
                elif set(modes)!=set(oracle.MODES) or any(row["status"]!="undefined-confirmed" or
                        row.get("source")!="native+qemu-undefined" or not check.exact_memory_sigill(row,entry)
                        for row in modes.values()):
                    errors.append(f"{category}/{key}: dual reference SIGILL without all three actual guest rejections")
                else:
                    dual_sigill.append((category,key,entry["word"],str(int(support[entry["word"]][0]))))
    if a9_seen_returns!=set(oracle.a9_memory.KNOWN_RETURNS):
        errors.append("A9 ordinary return registry differs from independently measured receipts")
    if seen_outcomes|refused_outcomes.keys()!={(key,mode) for key in known_outcomes.ROWS for mode in oracle.MODES}:
        errors.append("memory-known-outcomes.tsv differs from the receipts")
    Path("memory-pending-observations.tsv").write_text("\n".join(pending_observations)+"\n")
    for word,r in pending_words.items():
        if len(pending_layout.get(word,set()))!=int(r["layout_variants"]):
            errors.append(f"{word}: pending layout does not retain every original variant")
        if word in selected or (r["scope"]=="corpus" and word not in pending and word not in excluded):
            errors.append(f"{word}: reserved word still scheduled or in none of the word lists")
    Path("memory-index-tiers.tsv").write_text("\n".join(index_tiers)+"\n")
    Path("memory-native-feature-gaps.tsv").write_text("category\tkey\ttarget word\tprerequisite word\tprerequisite PC\tnative HWCAP2\treference source\n"+
        "".join("\t".join(row)+"\n" for row in native_feature_gaps))
    Path("both-references-guest-undefined.tsv").write_text("category\tkey\tword\tdecoder_defined\n"+
        "".join("\t".join(row)+"\n" for row in dual_sigill))
    Path("decoder-unsupported.tsv").write_text("category\tkey\tmode\tword\treference source\treference value SHA256\n"+
        "".join("\t".join(row)+"\n" for row in memory_decoder_unsupported))
    # The process-level scenarios have their own denominator; never turn a
    # missing HW capability or missing shard into an instruction value pass.
    import importlib.util
    spec=importlib.util.spec_from_file_location("memory_aux",oracle.HERE/"memory-aux.py")
    aux=importlib.util.module_from_spec(spec);spec.loader.exec_module(aux)
    aux_rows=["category\tmode\tcase\tstatus\tvalue\tnegative"]

    supplementary=["category\tmode\tcase\tstatus\tvalue\tcompletion\tnegative"]
    auxiliary_pending=["category\tcase\treason\trun"]
    for category,cases in aux.ALL_CASES.items():
        for case in cases:
            if (category,case) in aux.PENDING_ROWS:
                if case in aux.CASES[category]:
                    errors.append(f"{category}/{case}: pending scenario accidentally active")
                r=aux.PENDING_ROWS[category,case]
                auxiliary_pending.append(f"{category}\t{case}\t{category}:{r['reason']}\t{r['run']}")
    Path("memory-scenarios-pending.tsv").write_text("\n".join(auxiliary_pending)+"\n")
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
                if case.endswith("-values"):
                    completion=row.get("completion","")
                    supplementary.append("\t".join((category,mode,case,status,value,completion,negative)))
                    if status=="passed" and completion!="release/acquire flags":
                        errors.append(f"{category}/{mode}/{case}: missing supplementary completion receipt")
                        continue
                if status=="passed" and aux.validate(case,value) and negative=="wrong field rejected":continue
                # An active case requires an actual complete value in all
                # five lanes. Feature gaps remain red until explicitly moved
                # to the pending inventory, not accepted dynamically.
                errors.append(f"{category}/{mode}/{case}: missing valid independent value ({status})")
    Path("memory-scenarios.tsv").write_text("\n".join(aux_rows)+"\n")
    Path("memory-supplementary-values.tsv").write_text("\n".join(supplementary)+"\n")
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
                    if set(actual_cases)!={"0","1","2"}:
                        errors.append(f"{category}/{mode}: partial or unplanned cache case inventory")
                supplement_status.append(f"{category}: {program}, {mode}: {'passed' if ok else 'FAILED'} (scheduled cases only)")
                if not ok: errors.append(f"{category}/{mode}/{program}: {record}")
    # A mode count can hide two missing modes for a given word. Only a
    # complete three-mode set is an undefined instruction confirmation.
    undefined_modes={}
    for key,mode in undefined_confirmations:
        undefined_modes.setdefault(key,set()).add(mode)
    full_undefined={k for k,modes in undefined_modes.items() if modes==set(oracle.MODES)}
    partial_undefined=set(undefined_modes)-full_undefined
    for key,mode,case in known_values:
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
                        "asm":e["asm"],"first_new_input":e.get("baseline_changes_start"),
                        **{name:e[name] for name in ("added_fixed_start","narrow_fixed_start","rounding_fixed_start") if name in e},
                        "cases":transition},separators=(",",":"))+"\n")
    severity_lines,severe_index=severity.summarize(by_key,a.results/"fp-known-reference-sources.tsv")
    sigill_rows.sort(key=lambda r:(not r["claimed"],not r["defined"],r["key"],r["mode"]))
    with Path("guest-sigill-claims.jsonl").open("w") as f:
        for r in sigill_rows: f.write(json.dumps(r,separators=(",",":"))+"\n")
    default_lines=default_value_table(by_key)
    # First, so that a truncated step summary still has it.
    machine_lines=machines.report(natives,errors)
    lines=["# ARM64 comparisons",*machine_lines,"",*default_lines,"",*severity_lines,"", "## Actual guest SIGILL and advertised support",
           "An independent numeric oracle, decoder-defined status and advertised feature claims are distinct. These are never value passes.","",
           "Guest HWCAP words and guest-visible Features (not host capabilities): `guest-sigill-claims.jsonl`.","",
           "| Encoding | Instruction | Mode | Decoder defined | Independent source | Required feature | Guest HWCAP | Guest Features | Result class |",
           "|---|---|---|---|---|---|---|---|---|"]
    for r in sigill_rows:
        lines.append(f"| `{r['key']}` | {r['asm']} | {r['mode']} | {r['defined']} | {r['reference']} | "+
                     f"{','.join(r['required'] or ['unknown'])} | {r['auxv']} | {r['cpuinfo']} | {r['class']} ({r['status']}) |")
    severity_index_at=len(machine_lines)+1+len(default_lines)+len(severity_lines)+2
    lines.extend(["", "## A7 advertised optional features that faulted"])
    for key,mode in sorted(advertised_missing):
        r=by_key[key][mode]
        lines.append(f"- {key} ({r.get('feature_name','?')}), {mode}: HWCAP={r.get('hwcap_claim','?')}, cpuinfo={r.get('cpuinfo_claim','?')} — {r.get('error','missing')}")
    if not advertised_missing: lines.append("None observed in the available receipts; see missing-shard failures below.")
    unlisted={}
    for line in (oracle.HERE/"known-wrong-unlisted.tsv").read_text().splitlines():
        if line and not line.startswith("#"):
            word,name,kind=line.split("\t")
            if word in unlisted: errors.append(f"{word}: duplicate unlisted translation error")
            unlisted[word]=kind
    for word in sorted(set(unlisted)-set(pending)):
        errors.append(f"{word}: listed as an unscheduled translation error but no longer pending")
    lines.extend(["", "## Affected by confirmed translation errors, not scheduled yet",
                  f"{len(unlisted)} encodings ("+", ".join(f"{kind} {sum(k==kind for k in unlisted.values())}" for kind in sorted(set(unlisted.values())))+
                  "). Not passes: see tests/insn/known-wrong-unlisted.tsv." if unlisted else "None."])
    import isolated_run
    lines.extend(isolated_run.report(by_key,errors))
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
    listed=[s for s in (oracle.HERE.parent/"known-failures.txt").read_text().splitlines() if s and not s.startswith("#")]
    memory_known={}
    grouped={}
    other=[]
    for line in listed:
        if line.startswith("insn "):
            item=json.loads(line[5:])
            if "modes" in item or "table" in item:
                for r in check.table_records(item):
                    grouped.setdefault((r["key"],r["mode"],r.get("reason","")),[]).append(r["case"])
                continue
            row=by_key.get(item["key"],{}).get(item["mode"],{})
            if oracle.OWNERS.get(row.get("category",""))==mem or (
                    row and mem and mem.form(int(row["word"],16),row["form"])):
                modes=memory_known.setdefault(item["key"],{})
                modes[item["mode"]]=modes.get(item["mode"],0)+1
                continue
        other.append(line)
    for (key,mode,reason),cases in sorted(grouped.items()):
        other.append(f"{key} / {mode}: {len(cases)} exact fixed-input discrepancy records; {reason}")
    lines.extend(["- "+s for s in other] or ["None."])
    if memory_known:
        # Keep every affected variant/mode visible without overflowing the
        # step-summary limit; the reviewed exact per-input field bytes are
        # all in known-failures.txt.
        lines.extend(["","Memory numeric errors (not passes): "+str(sum(sum(m.values()) for m in memory_known.values()))+
                      " fixed input/mode observations. Full records: tests/known-failures.txt.",
                      "| Encoding / variant | "+" | ".join(oracle.MODES)+" |",
                      "|---|"+"---:|"*len(oracle.MODES)])
        for k,modes in sorted(memory_known.items()):
            lines.append("| "+k+" | "+" | ".join(str(modes.get(mode,"-")) for mode in oracle.MODES)+" |")
    wrong_outcomes={key:row for key,row in known_outcomes.ROWS.items() if not known_outcomes.expects_undefined(key)}
    extensions={}
    for row in wrong_outcomes.values(): extensions[row["extension"]]=extensions.get(row["extension"],0)+1
    lines.append(f"Undeclared extensions that run instead of raising SIGILL: {len(wrong_outcomes)} encodings ("+
                 ", ".join(f"{name} {count}" for name,count in sorted(extensions.items()))+"), exactly the listed outcome in "
                 f"{len(seen_outcomes)} of {3*len(wrong_outcomes)} encoding/mode observations. Not passes. See tests/insn/memory-known-outcomes.tsv.")
    lines.append(f"Undeclared extensions that only QEMU runs and the guest refuses: {len(refused_outcomes)} encoding/mode observations, "
                 f"{sum(where=='group' for where in refused_outcomes.values())} of them at the first instruction of the CPY/SET group, before the "
                 "listed encoding. Right, but not value passes and not part of the counts of undefined encodings below.")
    lines.append(f"Pending words whose guest outcome was recorded without judging it: {len(pending_observations)-1} observations. See memory-pending-observations.tsv.")
    lines.append(f"Memory auxiliary scenarios deferred, not passed: {len(auxiliary_pending)-1}. See memory-scenarios-pending.tsv.")
    lines.append(f"Memory words with a reserved place that do not run (pending or not tested), not counted as coverage: {len(pending_words)} "
                 f"({sum(r['scope']=='corpus' for r in pending_words.values())} corpus, "
                 f"{sum(r['scope']=='synthetic' for r in pending_words.values())} synthetic; "
                 f"{sum(int(r['layout_variants']) for r in pending_words.values())} retained layout-only variants). "
                 "See tests/insn/memory-pending.tsv and run 52261336787.")
    counts={"supported-pending":0,"decoder-undefined-unverified":0,"not-classified":0}
    pending_rows=[]
    for word,mn in pending.items():
        state="not-classified" if word not in support else "supported-pending" if support[word][0] else "decoder-undefined-unverified"
        counts[state]+=1
        pending_rows.append(f"{word}\t{mn}\t{state}")
    Path("pending.tsv").write_text("encoding\tmnemonic\tstate\n"+"\n".join(pending_rows)+"\n")
    deferred=[];open_deferred=[]
    synthetic_pending=set()
    for line in (oracle.HERE/"deferred-encodings.txt").read_text().splitlines():
        if line and not line.startswith("#"):
            word,name,reason=line.split(maxsplit=2)
            if reason.startswith("A3-pending-"):
                synthetic_pending.add(word)
                if (word not in pending_words or pending_words[word]["scope"]!="synthetic" or
                        name!=pending_words[word]["name"] or reason!="A3-pending-"+pending_words[word]["reason"]):
                    errors.append(f"{word}: stale or inconsistent synthetic memory pending row")
            receipt=support.get(word)
            modes=by_key.get(word,{})
            checks=",".join(f"{m}:{modes[m]['status']}" for m in oracle.MODES if m in modes)
            if reason.startswith(("property-only:","pending-a7:")) or set(modes)!=set(oracle.MODES) or any(row["status"] not in ("passed","undefined-confirmed") for row in modes.values()):
                open_deferred.append(word)
            deferred.append(f"{word}\t{name}\t{reason}\t{receipt if receipt is not None else 'unmeasured'}\t{checks or 'no runtime receipts'}")
    if synthetic_pending!={w for w,r in pending_words.items() if r["scope"]=="synthetic"}:
        errors.append("synthetic memory pending inventory omitted or added a row")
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
        if branch_pending_modes: errors.append(f"final closure: {len(branch_pending_modes)} branch mode observations still pending")
        if open_deferred: errors.append("final closure: deferred words with missing runtime evidence "+", ".join(open_deferred))
        if partial_undefined: errors.append("final closure: incomplete three-mode undefined receipts "+", ".join(sorted(partial_undefined)))
    unscheduled=set(corpus)-original
    lines += ["","## Where every corpus word is",
              f"{len(corpus)} words: {len(original)} scheduled here, {len(elsewhere)} run by another suite, {len(pending)} not yet tested, "
              f"{len(excluded)} not tested on purpose (reasons in tests/insn/not-tested.tsv).",
              f"Outside the corpus: {len(word_lists.scope(not_tested,'synthetic'))} generated words and {len(word_lists.scope(not_tested,'scenario'))} scenario not tested on purpose, "
              f"{len(word_lists.deferred())} words in deferred-encodings.txt."]
    if len(unscheduled)!=len(elsewhere)+len(pending)+len(excluded): errors.append("word lists do not add up to the corpus")
    lines += ["",f"Heavy-only (lite=0,heavy=1) inventory: {heavy_only_full} words; "
              f"selected and evidenced: {len(heavy_only_passed)} entries: {', '.join(heavy_only_passed)}.",
              f"Verified as undefined in all three modes (not value passes): {len(full_undefined)} word/chain entries; "
              f"partial: {len(partial_undefined)}, per-mode receipts: {len(undefined_confirmations)}.",
              f"Memory words with dual independent SIGILL and all three precise guest SIGILL: {len(dual_sigill)}.",
              f"MOPS prerequisite unavailable on native CPU, fully verified on QEMU only: {len(native_feature_gaps)} variants (not dual reference or undefined confirmations).",
              f"Memory decoder-negative rejections with architectural oracle values: {len(memory_decoder_unsupported)} mode observations (not value passes).",
              f"Independent ARM/QEMU values exist but Digitalis raises undefined: {len(native_defined_guest_undefined)} encoding/mode entries.",
              f"Decoder marked defined, but actual guest execution signaled SIGILL: {len(decoder_defined_guest_undefined)} encoding/mode entries.",
              f"Pending signal ABI: {len(pending_signal_abi)} exact word/mode observations (QEMU executes, physical Arm lacks the option). Guest SIGILL is measured; full ABI is neither a numerical pass nor a confirmed two-reference mismatch. See pending-signal-abi.tsv.",
              f"Unmeasured branch modes: {len(branch_pending_modes)} exact key/mode observations; not counted as coverage. See branch-pending-modes.tsv.",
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
        lines.extend(["", f"Wrong results on this run's own random inputs: {fp_random}, counted apart from the reviewed list. An unreviewed field in the same test and mode, or a default-FPCR numerical error unlike those on its fixed default inputs, fails the gate for both scalar and vector probes. For a typed floating lane, wrong numbers of the same sign are the same error kind irrespective of numerical distance; a wrong sign or NaN/number substitution is distinct. A different combination of previously reviewed fields alone does not fail. A random input whose error matches the fixed errors' feature is recorded, not a value pass and not a failure merely because the concrete wrong value changed."])
    mem_random=sum(e.get("random_wrong_inputs",0) for modes in by_key.values() for e in modes.values()
                   if e.get("numeric_compared"))
    mem_novel=sum(e.get("random_novel_inputs",0) for modes in by_key.values() for e in modes.values()
                  if e.get("numeric_compared"))
    if mem:
        lines.extend(["", f"Memory random wrong inputs: {mem_random}; {mem_novel} contain unreviewed fields. "
                      "The fixed prefix must still match each exact reviewed input and byte difference. "
                      "A random difference outside the same encoding/variant and mode's reviewed field classes fails; "
                      "memory and both guards share one class, registers and flags remain distinct. "
                      "Different concrete bytes within reviewed field classes are reported (not passing values), "
                      "and do not alone fail the random tail. See random_mismatches in the shard JSON."])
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
    # The per-case default index comes before FZ and the long denominator
    # tables, so the step summary prioritizes it as well as the full artifact.
    lines[severity_index_at:severity_index_at]=["",*severe_index,""]
    if dest:=os.getenv("GITHUB_STEP_SUMMARY"):
        # GitHub truncates a step summary at 1 MiB. Keep the complete coverage
        # and severe-input index in the artifact even if its preview is long.
        text="\n".join(lines)+"\n"
        raw=text.encode()
        if len(raw)>750_000:
            # Never cut a per-case row midway; the artifact keeps every row.
            text=raw[:730_000].decode(errors="ignore").rsplit("\n",1)[0]+"\n\nFull untruncated report (default and FZ-only): insn-coverage artifact.\n"
        with open(dest,"a") as f:f.write(text)
    lines+=["","| Encoding | Instruction | Mode | Expected tier | Source | Status |",
             "|---|---|---|---|---|---|"]
    for key,modes in sorted(by_key.items()):
        for mode,entry in modes.items():
            lines.append(f"| {key} | {entry['asm']} | {mode} | {entry['expected_tier']} | "
                         f"{entry.get('source','-')} | {entry['status']} |")
    lines+=["","## A9: guest capability is not execution evidence",
            "Counts below are per distinct exact encoding and mode; rows without a receipt are not passes.",
            "", "| Requirement | Guest auxv | Mode | Encodings |","|---|---|---|---:|"]
    for (feature,claim,mode),words in sorted(a9_caps.items()):
        lines.append(f"| {feature} | {claim} | {mode} | {len(words)} |")
    lines+=["","| Encoding | Mode | Guest auxv | Direct/fallback path counts | Result |","|---|---|---|---|---|"]
    for rec in sorted(a9_receipts):
        lines.append("| "+" | ".join(rec)+" |")
    Path("coverage.md").write_text("\n".join(lines)+"\n")
    Path("branch-condition-edges.tsv").write_text("key\tmode\tproducer\tcondition\tobserved\tmissing\treason\n"+"".join(
        f"{key}\t{mode}\t{edge['producer']}\t{edge['condition']}\t{edge['observed']}\t{edge['missing']}\t{edge['reason']}\n"
        for key,mode,edge in branch_edges))
    Path("branch-pending-modes.tsv").write_text("key\tmode\treason\n"+"".join("\t".join(row)+"\n" for row in branch_pending_modes))
    Path("errors.json").write_text(json.dumps(errors,indent=2))
    if errors: raise SystemExit(1)


if __name__=="__main__":main()
