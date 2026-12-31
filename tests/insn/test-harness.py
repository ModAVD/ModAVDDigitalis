# SPDX-License-Identifier: Apache-2.0
"""Fast independent QEMU test of the probe protocol before the expensive component build."""
import argparse
import re
import subprocess
import struct
from pathlib import Path
import tempfile
import sys
sys.path.insert(0,str(Path(__file__).resolve().parent))
import check
import oracle
import memory

argparse.ArgumentParser(description=__doc__).parse_args()

# A terminal host diagnostic is a failure even if its text names the tested
# instruction. Only a guest wire receipt with exact target and exit is accepted.
import time
terminal="fixture Guest signal 4 (fault_addr=0x403650, pc=0x403650) has no guest handler\n"
worker=check.Worker([sys.executable,"-c",
                     "import sys,time;sys.stderr.write(sys.argv[1]);sys.stderr.flush();time.sleep(10)",terminal],
                    guest_diagnostics=True)
try:
    began=time.monotonic()
    try: worker.ask(0,[bytes(oracle.RECORD)])
    except check.TerminalGuestFault:
        if time.monotonic()-began>=5: raise ValueError("terminal failure waited for host shutdown")
    else: raise ValueError("terminal diagnostic produced a result")
finally:
    worker.stop()
assert not check.exact_memory_sigill({"process_exit":132},{"word":"00000000","pc":0x400000})

# A request that stops half way says how far it got.
import os
for size,sent,wanted in ((3*oracle.RECORD,oracle.RECORD+5,"received 1 of 3 inputs of this request"),
                         (oracle.RECORD-1,7,f"received 7 of {oracle.RECORD-1} bytes of this request")):
    reader,writer=os.pipe()
    try:
        os.write(writer,bytes(sent))
        try: check.strict_read(reader,size,timeout=0.1)
        except check.ProbeError as error:
            if str(error)!="read timeout: "+wanted: raise ValueError(f"unclear timeout: {error}")
        else: raise ValueError("an incomplete request produced a result")
    finally:
        os.close(reader);os.close(writer)

# A value that is returned from the wrong tier must remain failed, not
# disappear from the numerical receipt. The actual CI mem-index matrix
# independently supplies one mailbox record for every formal input.
def tier_fixture(mode,lite,heavy,observed):
    return check.memory_index_path(mode,True,lite,heavy,observed)
lite_only={"lite":True,"heavy":False,"interpreted":0}
heavy_only={"lite":False,"heavy":True,"interpreted":0}
interp_only={"lite":False,"heavy":False,"interpreted":1}
assert tier_fixture("two-gear",True,True,lite_only)==("L","executed path does not satisfy requested tier")
assert tier_fixture("two-gear",True,True,heavy_only)==("H",None)
assert tier_fixture("two-gear",False,True,{**heavy_only,"interpreted":1})==("h",None)
assert tier_fixture("interpret-only",True,True,interp_only)==("I",None)
assert tier_fixture("lite-translate-or-interpret",True,True,lite_only)==("L",None)
assert tier_fixture("two-gear",True,True,{**heavy_only,"lite":True})[0]=="?"
assert tier_fixture("two-gear",True,True,{**heavy_only,"interpreted":2})[0]=="?"
# A9: a published tier that handed the exact operation back to the
# interpreter is actionable evidence but never direct translated coverage.
a9word=next(iter(oracle.a9_memory.INDEX))
for mode,witness,direct in (("interpret-only",interp_only,"I"),
                             ("lite-translate-or-interpret",lite_only,"L"),
                             ("two-gear",heavy_only,"H")):
    assert check.memory_index_path(mode,True,True,True,witness,a9word)==(direct,None)
for mode,witness in (("two-gear",dict(heavy_only,interpreted=1)),
                      ("lite-translate-or-interpret",dict(lite_only,interpreted=1)),
                      ("two-gear",interp_only),("two-gear",lite_only)):
    assert check.memory_index_path(mode,True,True,True,witness,a9word)[1]
rcpc_word=next(iter(oracle.a9_memory.OFFSET))
for presence,bits,answer in ((1,0,"unknown"),(3,0,"not advertised"),(3,1<<46,"advertised")):
    receipt={"presence":presence,"hwcap":[2,bits,0,0]}
    assert oracle.a9_memory.capability(rcpc_word,receipt)==("asimd+lrcpc3",answer)
a9_entries=[(a9word,a9word,False)]
for heavy in (set(),{a9word}):
    asm=oracle.source(a9_entries,heavy,memory_layout=True)
    region=asm.split("hot_0:\n",1)[1].split("entry_0:",1)[0]
    assert region.count(".inst 0xaa1f03ff")==2 and region.count(".inst 0x"+a9word)==1
    assert "b hot_0" in asm
# Synthetic controls, not additional guest instructions. Verify that every
# original case stays in the same hot worker and phase receipts fail closed.
import copy
class FakeHot:
    def __init__(self):
        self.calls=[]
    def ask(self,index,blobs,warm=0):
        self.calls.append((index,blobs[0],warm))
        return b"W"
    def require(self,*args,**kwargs):
        return "published heavy"
    def regions(self,start):
        tiers=("lite","heavy")*len(self.calls)
        return [(tier,"published",start+16,True) for tier in tiers]

class FakeObserved:
    def measure_memory(self,w,e,blobs,*args):
        assert len(w.calls) in (1,2)
        return b"".join(blobs),[{"path":"H","error":None,"heavy":True,"lite":False,
                                 "interpreted":0} for _ in blobs]

samples=[bytes([i])*oracle.RECORD for i in range(6)]
warm=oracle.WARM_COUNT+1024
hot=FakeHot()
holder={}
raw,paths=check.a9_measure_phases(hot,FakeObserved(),
    {"word":a9word,"index":0,"pc":8,"hot_pc":0,"end_pc":12},
    samples,"two-gear",True,True,True,b"".join(samples),holder)
assert raw==b"".join(samples) and len(paths)==6
assert hot.calls==[(0,samples[0],warm),(0,samples[1],warm)]
phases=holder["a9_phases"]
assert phases[0]["indices"]==[0,2,4] and phases[1]["indices"]==list(range(6))
assert oracle.a9_memory.complete_phases(a9word,6,warm,phases)
assert not holder.get("tier_evidence_errors")
for kind in ("missing","extra","unpublished","wrong-path","wrong-value","missing-input"):
    mutated=copy.deepcopy(phases)
    if kind=="missing": mutated[1]["after"].pop()
    if kind=="extra": mutated[1]["after"].append(dict(mutated[1]["after"][-1]))
    if kind=="unpublished": mutated[0]["before"][1]["published"]=False
    if kind=="wrong-path": mutated[1]["paths"][0]["path"]="L"
    if kind=="wrong-value": mutated[0]["byte_equal"]=False
    if kind=="missing-input": mutated[0]["indices"].pop()
    assert not oracle.a9_memory.complete_phases(a9word,6,warm,mutated)
# Weekly extras are all still included in the mixed phase; the preliminary
# phase also checks each even-indexed input against the existing fixture.
assert oracle.a9_memory.phase_plan(a9word,14)[1][2]==list(range(14))
payload=b"ordinary fixture bytes"
sha=check.hashlib.sha256(payload).hexdigest()
review={"input_sha256":"a"*64,"return_sha256":sha}
row={"source":"native+qemu-undefined","a9_input_sha256":"a"*64,
     "a9_return_sha256":sha,"actual_result":payload.hex()}
match=lambda r: oracle.a9_memory.matches_return(rcpc_word,"two-gear",r,len(payload),review)
assert match(row)
for wrong in (dict(row,actual_result="00"),dict(row,a9_input_sha256="b"*64),
              dict(row,source="qemu"),dict(row,signal=-11),dict(row,a9_return_sha256="c"*64)):
    assert not match(wrong)
class MissingLatestTier:
    def require(self,*a,**kw):
        raise check.ProbeError("latest region is lite")
snapshot={}
check.tier_evidence(MissingLatestTier(),snapshot,{"pc":8,"end_pc":12},("heavy",),8,"tier_after",True)
assert snapshot=={"tier_evidence_errors":["tier_after: latest region is lite"]}
try: check.tier_evidence(MissingLatestTier(),{},{"pc":8,"end_pc":12},("heavy",),8,"tier_after",False)
except check.ProbeError: pass
else: raise ValueError("missing heavy negative was accepted")

# Weekly memory rules: use the real comparator and a deliberately synthetic
# two-fixed/one-random record set. This checks only harness policy; it creates
# no new ISA coverage and cannot approve any real numerical error.
weekly_entry={"key":"fixture-weekly","word":"00000000","asm":"fixture"}
weekly_blobs=[bytes([i])*oracle.RECORD for i in (0,1,2)]
weekly_expected=b"".join(weekly_blobs)
def weekly_value(mutations):
    actual=bytearray(weekly_expected)
    for case,field,value in mutations:
        actual[case*oracle.RECORD+oracle.LAYOUT[field]]^=value
    return bytes(actual)
fixed_mutations=[(0,"X0",1),(0,"memory",2)]
fixed_values=weekly_value(fixed_mutations)
fixed_wrong,_=check.mismatch(weekly_expected,fixed_values,weekly_blobs,weekly_entry,
                             "two-gear",54017,{},random_from=0)
weekly_known={(w["key"],w["mode"],w["case"]):w for w in fixed_wrong}
assert len(weekly_known)==1
def weekly_verdict(mutations,mode="two-gear",entry=weekly_entry):
    actual=weekly_value(mutations)
    row={"expected_tier":"heavy" if mode=="two-gear" else "lite","tier_after":"synthetic installed region"}
    check.memory_value_result(weekly_expected,actual,weekly_blobs,entry,mode,54017,
                              weekly_known,None,1,row)
    return row,actual
# Same registered field classes, new concrete bytes and a different memory area.
row,actual=weekly_verdict(fixed_mutations+[(2,"X0",4),(2,"post_guard",8)])
assert row["status"]=="known-failure" and row["random_wrong_inputs"]==1 and row["random_novel_inputs"]==0
assert row["accepted_known_cases"]==[0] and row["new_mismatches"]==[]
receipt=row["random_mismatches"][0]
assert receipt["case"]==2 and receipt["input_bytes"]==weekly_blobs[2].hex()
assert receipt["expected_bytes"]==weekly_expected[2*oracle.RECORD:].hex()
assert receipt["actual_bytes"]==actual[2*oracle.RECORD:].hex() and receipt["tier"]=="H"
assert {d["field"] for d in receipt["diffs"]}=={"X0","post_guard"}
assert receipt["unreviewed_fields"]==[]
row,_=weekly_verdict(fixed_mutations+[(2,"X0",4),(2,"post_guard",8),(2,"X1",1)])
assert row["status"]=="failed" and row["random_mismatches"][0]["unreviewed_fields"]==["X1"]
# A different key or mode with no reviewed fields cannot accept even memory alone.
row,_=weekly_verdict([(2,"memory",1)],entry={**weekly_entry,"key":"fixture-unreviewed"})
assert row["status"]=="failed" and row["random_novel_inputs"]==1
row,_=weekly_verdict([(2,"memory",1)],mode="lite-translate-or-interpret")
assert row["status"]=="failed" and row["random_novel_inputs"]==1
assert check.memory_field_class("post_guard")==check.memory_field_class("memory")
assert check.memory_field_class("pre_guard")==check.memory_field_class("memory")
# A changed FIXED known value, or a now-correct fixed input, stays red even
# if the separate random tail mismatches only previously known fields.
row,_=weekly_verdict([(0,"X0",3),(0,"memory",2),(2,"memory",4)])
assert row["status"]=="failed" and row["new_mismatches"][0]["case"]==0 and row["random_novel_inputs"]==0
row,_=weekly_verdict([(2,"memory",8)])
assert row["status"]=="failed" and row["missing_reviewed_cases"]==[0]
print("Weekly memory gate: exact fixed values, partial known cases, same-field random differences, memory guards and novel fields verified.")
# The baseline is an identifier set; a changed descriptive reason is allowed
# and a smaller inventory is allowed, a new pending identifier is not.
memory.check_pending_baseline({"one"},{"one","two"},"synthetic fixture")
memory.check_pending_baseline({("mem-lse","join"):"new reason"},
                              {("mem-lse","join"):"old reason"},"auxiliary fixture")
for current,base in (({"one","new"},{"one","two"}),
                     ({("mem-lse","new")},{("mem-lse","join")})):
    try: memory.check_pending_baseline(current,base,"protocol fixture")
    except ValueError: pass
    else: raise ValueError("pending baseline growth accepted")

def word_list_checks():
    # The word lists: every corpus word once, and no way out of the plan for a word that was tested.
    import word_lists
    def refused(message,call,*arguments):
        try: call(*arguments)
        except ValueError as error:
            if message not in str(error): raise ValueError(f"unclear refusal: {error}")
        else: raise ValueError("word list error accepted: "+message)
    rest={"00000001":"a","00000002":"b","00000003":"c"}
    one,two,three=({word:name} for word,name in rest.items())
    word_lists.check_partition(rest,one,two,three)
    refused("missing-not-listed=['00000003']",word_lists.check_partition,rest,one,two,{})
    refused("tested-but-listed=['00000004']",word_lists.check_partition,rest,{**one,"00000004":"d"},two,three)
    refused("other-name=['00000001']",word_lists.check_partition,rest,{"00000001":"z"},two,three)
    refused("listed as pending and as not tested",word_lists.check_partition,rest,rest,two,{})
    refused("listed as pending and as covered elsewhere",word_lists.check_partition,rest,rest,{},three)
    word_lists.check_transition(one,rest,two,{},three)
    word_lists.check_transition({**one,**two},one,{},two)
    refused("pending list grew",word_lists.check_transition,rest,one,{},{})
    refused("tested before, now not run here: ['00000002']",word_lists.check_transition,one,one,two,{})
    refused("tested before, now not run here: ['00000003']",word_lists.check_transition,one,one,{},{},three)
    word_lists.check_synthetic_transition(two,{},two)
    refused("tested before",word_lists.check_synthetic_transition,two,one,three)
    listed=word_lists.not_tested()
    assert set(kind for _,kind,_ in listed.values())==word_lists.SCOPES and all(len(reason)>20 for _,_,reason in listed.values())
    assert not listed.keys()&word_lists.deferred().keys() and not listed.keys()&word_lists.elsewhere().keys()
    import json
    programs=Path(__file__).resolve().parent.parent/"programs"
    covered=set(re.findall(r'"([a-z]+/[^"]+)"',(programs/"expectations.json").read_text()))
    open_items=set((programs/"not-yet-tested.txt").read_text().splitlines())
    for word,(name,case,_) in word_lists.elsewhere().items():
        if case not in covered or case in open_items: raise ValueError(f"{word}: {case} is not measured by the program tests")

    # Known errors of undeclared extensions: only the exact outcome, against the exact references, counts.
    import hashlib
    import known_outcomes
    payload=bytes(range(64))
    entry={"key":"e8000820","word":"e8000820","pc":0x401000}
    def listed_row(reference,outcome): return {"reference":reference,"outcome":outcome}
    row={"actual_result":payload.hex()}
    known=listed_row(known_outcomes.DUAL,"returned "+hashlib.sha256(payload).hexdigest())
    def accepted(row,known,source=None,kind="dual-sigill",entry=entry):
        return known_outcomes.accepts(row,entry,source or known["reference"],kind,known)
    assert accepted(row,known)
    assert not accepted({"actual_result":(b"\x01"+payload[1:]).hex()},known)      # another value
    assert not accepted({**row,"signal":-11},known)                                # a signal instead
    assert not accepted({},known) and not accepted(row,known,kind=None)             # nothing, or a lost reference
    assert not accepted(row,known,source="native+qemu",kind="value")
    assert not accepted(row,known,entry={**entry,"key":"e8000820-consumer"})
    fault={"number":11,"address":0x401000+0x500,"pc":0x401000}
    known=listed_row(known_outcomes.DUAL,"signal 11 pc+0 address pc+1280")
    assert accepted({"terminal_fault":fault},known)
    for change in ({"number":4},{"address":0x401504},{"pc":0x401004}):
        assert not accepted({"terminal_fault":{**fault,**change}},known)
    assert not accepted(row,known)                                                  # a value instead of the signal
    known=listed_row("qemu","signal 11 pc+0 address 0x191")
    assert accepted({"terminal_fault":{**fault,"address":0x191}},known,kind="value")
    assert not accepted({"terminal_fault":{**fault,"address":0x192}},known,kind="value")
    first,second=hashlib.sha256(b"q").hexdigest(),hashlib.sha256(b"g").hexdigest()
    known=listed_row("qemu",f"values {first} {second}")
    row={"reference_value_sha256":first,"actual_value_sha256":second}
    assert accepted(row,known,kind="value")
    assert not accepted({**row,"actual_value_sha256":first},known,kind="value")     # now right: no longer this error
    assert not accepted({**row,"tier_evidence_errors":["missing"]},known,kind="value")
    with tempfile.TemporaryDirectory() as tmp:
        table=Path(tmp)/"rows.tsv"
        good=f"e8000820\tstp\tFEAT_X\t{known_outcomes.DUAL}\treturned {first}\n"
        table.write_text(good); assert len(known_outcomes.read(table))==1
        for bad in (good+good,good.replace("returned","values"),good.replace(known_outcomes.DUAL,"qemu"),
                    good.replace(known_outcomes.DUAL,"native"),good.replace("FEAT_X",""),good.replace(first,"any"),
                    f"e8000820\tstp\tFEAT_X\tqemu\tvalues {first} {first}\n"):
            table.write_text(bad)
            refused("malformed",known_outcomes.read,table)
    assert len(known_outcomes.ROWS)==34
    # After a fix: a listed encoding that only QEMU runs may be refused, while its extension is not declared.
    def refusing(entry,fault,**changes):
        row={"word":entry["word"],"pc":entry["pc"],"guest_fault_pc":fault["pc"],"guest_fault_word":fault["word"],"guest_fault_number":4,
             "guest_fault_stage":"formal","process_exit":132,"signal":-4,"guest_fault_input":0,**changes}
        return check.guest_refusal(row,entry)
    swp={"key":"19ba82a9","word":"19ba82a9","pc":0x401000,"chain":False}
    prologue={"pc":0x401000,"word":"1d010443"}
    copy={"key":"1d410443","word":"1d410443","pc":0x401004,"mops_prerequisites":[prologue],
          "chain":{"leading":[".inst 0x1d010443"],"after":[".inst 0x1d810443"],"mops":True}}
    assert refusing(swp,swp)=="encoding" and refusing(copy,copy)=="encoding" and refusing(copy,prologue)=="group"
    assert refusing(swp,prologue) is None and refusing(copy,{**prologue,"pc":0x400ffc}) is None
    assert refusing(copy,{**prologue,"word":"1d010444"}) is None
    for change in ({"signal":None},{"process_exit":-9},{"guest_fault_stage":"warm"},{"guest_fault_input":1},{"guest_fault_number":11}):
        assert refusing(swp,swp,**change) is None and refusing(copy,prologue,**change) is None
    today={"presence":1,"hwcap":[2555,0,0,0]}                                      # no AT_HWCAP2 at all
    listed_swp={"reference":"qemu","outcome":known_outcomes.UNDEFINED,"extension":"FEAT_LSE128"}
    def right(entry=swp,source="qemu",kind="value",caps=today,refusal="encoding",listed=listed_swp):
        return known_outcomes.confirms_undefined(entry,source,kind,caps,refusal,listed)
    assert right() and right(caps={"presence":3,"hwcap":[2555,1<<43,0,0]})             # MOPS declared, not LSE128
    assert not right(caps={"presence":3,"hwcap":[2555,1<<47,0,0]})                     # declared: refusing it is wrong
    assert not right(caps=None) and not right(caps={"error":"no receipt"}) and not right(refusal=None)
    assert not right(kind=None) and not right(source="native+qemu") and not right(entry={**swp,"key":"19ba82a9-consumer"})
    assert not right(listed={**listed_swp,"outcome":f"values {'0'*64} {'1'*64}"})        # still listed as an error
    assert not known_outcomes.accepts({"guest_fault_number":4},swp,"qemu","value",listed_swp)  # and never as a value
    assert all(known_outcomes.expects_undefined(key) for key in known_outcomes.ROWS)
    with tempfile.TemporaryDirectory() as tmp:
        table=Path(tmp)/"rows.tsv"
        good="19ba82a9\tswppa\tFEAT_LSE128\tqemu\tundefined\n"
        table.write_text(good); assert known_outcomes.read(table)["19ba82a9"]["outcome"]==known_outcomes.UNDEFINED
        for bad in (good.replace("\tqemu\t",f"\t{known_outcomes.DUAL}\t"),good.replace("FEAT_LSE128","FEAT_LSUI"),
                    good.replace("undefined","undefined 1")):
            table.write_text(bad)
            refused("malformed",known_outcomes.read,table)
    error=check.TerminalGuestFault(terminal.strip())
    assert error.fault=={"number":4,"address":0x403650,"pc":0x403650}
    print("Word lists and exact known outcomes verified.")
word_list_checks()

def machine_checks():
    # The Arm machine of a reference job: its receipt, and the list of its SIGILLs.
    import machines
    cpuinfo="".join(f"processor\t: {i}\nCPU implementer\t: 0x41\nCPU part\t: 0xd84\n\n" for i in range(4))
    new=machines.parse(cpuinfo,[0xeeffffff,0x1973f7,None]); old=machines.parse(cpuinfo.replace("0xd84","0xd49"),[0xeeffffff,0x73f7,0])
    assert new["part"]=="0xd84" and machines.valid(new) and machines.valid(old)
    assert machines.has(new,"rng") and not machines.has(old,"rng")
    assert "0xd84 (Neoverse V3)" in machines.describe(new) and "HWCAP2=0x1973f7" in machines.describe(new)
    assert "not seen before" in machines.describe({**new,"part":"0xd4f"})
    for bad in (None,{},machines.parse("model name: x86\n",[1,2,3]),{**new,"hwcap":[1,None,None]},{**new,"hwcap":[1,2]}):
        assert not machines.valid(bad) and machines.compare("mem-order",bad,{},{})
    listed={"00000001":None,"00000002":"rng"}
    ill,value={"status":"native-unsupported"},{"status":"passed"}
    same={"00000001":{"status":"native-mops-feature-unavailable"},"00000003":value}
    assert machines.compare("c",old,{**same,"00000002":ill},listed)==[]
    assert machines.compare("c",new,{**same,"00000002":value},listed)==[]
    def one(machine,rows,*parts):
        errors=machines.compare("c",machine,{**same,"00000002":value if machines.has(machine,"rng") else ill,**rows},listed)
        if len(errors)!=1 or any(part not in errors[0] for part in parts): raise ValueError(f"machine difference not named: {errors}")
    # Every way in which one machine can answer unlike the others is an error that names the word and the machine.
    one(new,{"00000001":value},"c/00000001","gave a value on CPU part 0xd84")
    one(old,{"00000003":ill},"c/00000003","raised SIGILL on CPU part 0xd49")
    one(new,{"00000002":ill},"has rng","raised SIGILL")
    one(old,{"00000002":value},"lacks rng","gave a value")
    assert machines.compare("c",old,{"00000001":ill},listed)==["c/00000002: in native-sigill.tsv, but not in the native report"]
    assert machines.compare("c",old,{**same,"00000001":{"status":"failed"},"00000002":ill},listed)==[]  # an error of its own
    for machine,answer,text in ((old,ill,"QEMU is the only reference"),(new,value,"Arm and QEMU are the references")):
        errors=[]
        lines="\n".join(machines.report({"c":{"machine":machine,"rows":{**same,"00000002":answer}}},errors,{"c":listed}))
        assert not errors and f"{machine['part']} (" in lines and ": c\n" in lines and text in lines
    errors=[]; lines="\n".join(machines.report({"c":{"rows":{**same,"00000002":ill}},"d":None},errors,{"c":listed,"e":{}}))
    assert errors==["c: no valid receipt of the Arm machine","d: no native report","e: in native-sigill.tsv, but not a category"]
    assert all("- "+error in lines for error in errors)
    with tempfile.TemporaryDirectory() as tmp:
        table=Path(tmp)/"rows.tsv"; good="# note\nmem-order\t91818e90\talways\nsys-state-hints\td53b2400\trng\n"
        table.write_text(good); assert machines.read(table)=={"mem-order":{"91818e90":None},"sys-state-hints":{"d53b2400":"rng"}}
        for bad in (good+good,good.replace("always","sometimes"),good.replace("\trng",""),good.replace("91818e90","")):
            table.write_text(bad)
            try: machines.read(table)
            except ValueError: pass
            else: raise ValueError("malformed native SIGILL list accepted")
    # The list itself: scheduled tests only, and none of the words with several right answers.
    import descriptors, word_lists
    corpus=oracle.read_corpus(oracle.HERE.parent.parent/"src/binary_translation/cpu_emulation/decoder/arm64_test/arm64_decoder_encodings.txt")
    selected,_=descriptors.inventory(corpus)
    for category,rows in machines.read().items():
        if extra:=rows.keys()-{key for key,_,_ in descriptors.entries(selected,category)}:
            raise ValueError(f"{category}: native SIGILL of a test that is not scheduled: {sorted(extra)[:20]}")
        assert not rows.keys()&word_lists.not_tested().keys()
    # Nothing but these cases runs SUBP, SUBPS, GMI and PACGA.
    for category,words in (("mem-order",{"9ac20020","bac20020","9ac21420"}),("sys-state-hints",{"9ac23020"})):
        if lost:=words-{key for key,_,_ in descriptors.entries(selected,category)}:
            raise ValueError(f"{category}: no longer scheduled: {sorted(lost)}")
    # The reserved memory places belong to words that are not tested, never to words nobody has measured.
    if unlisted:=memory.pending_words().keys()-word_lists.not_tested().keys():
        raise ValueError(f"memory-pending.tsv: not in not-tested.tsv: {sorted(unlisted)[:20]}")
    print("Arm machine receipts and the list of native SIGILLs verified.")
machine_checks()

with tempfile.TemporaryDirectory() as tmp:
    path=Path(tmp)
    entries=[("0b020020","0b020020",False),("910043ff","910043ff",False)]
    (path/"p.S").write_text(oracle.source(entries))
    subprocess.run(["aarch64-linux-gnu-as","-o",path/"p.o",path/"p.S"],check=True)
    subprocess.run(["aarch64-linux-gnu-ld","-static","-o",path/"probe",path/"p.o"],check=True)
    symbols=subprocess.check_output(["aarch64-linux-gnu-nm",path/"probe"],text=True)
    stack=int(next(line.split()[0] for line in symbols.splitlines() if line.endswith(" safe_stack")),16)
    worker=check.Worker(["qemu-aarch64","-cpu","max",str(path/"probe")])
    try:
        for index,(word,_,_) in enumerate(entries):
            samples=oracle.seeds(word,54017,stack)[:3]
            expected=[]
            for sample in samples:
                result=bytearray(sample)
                if index==0:
                    x=oracle.LAYOUT["X1"]; y=oracle.LAYOUT["X2"]
                    val=(int.from_bytes(sample[x:x+8],"little")+int.from_bytes(sample[y:y+8],"little"))&0xffffffff
                    off=oracle.LAYOUT["X0"]
                else:
                    off=oracle.LAYOUT["SP"]
                    val=(int.from_bytes(sample[off:off+8],"little")+16)&oracle.MASK
                result[off:off+8]=val.to_bytes(8,"little")
                expected.append(bytes(result))
            if worker.ask(index,samples)!=b"".join(expected):
                raise ValueError(f"batched harness incorrect at {word}")
            if worker.ask(index,[samples[0]],16)!=b"W":
                raise ValueError(f"batched warm acknowledgement wrong at {word}")
            if worker.ask(index,samples)!=b"".join(expected):
                raise ValueError(f"worker did not restore full input state at {word}")
    finally:
        worker.stop()
    print("Batched probe, SP-independent capture, warm and repeated measurement validated.")

    # A store changing memory must have a positive, independent value check
    # before the full matrices run. This catches addressing/canary fixture
    # mistakes even when both higher-level comparators consume the same blob.
    for word,mn in (("f9000020","str"),("f9400020","ldr"),("f8626820","ldr"),("f8408c20","ldr"),
                    ("f8200420","ldraa"),("f8a08c20","ldrab")):
        form=memory.form(int(word,16),mn)
        entries=list(memory.entries({word:form},form.category))
        (path/"p.S").write_text(oracle.source(entries,memory_layout=True))
        subprocess.run(["aarch64-linux-gnu-as","-o",path/"p.o",path/"p.S"],check=True)
        subprocess.run(["aarch64-linux-gnu-ld","-static","-o",path/"probe",path/"p.o"],check=True)
        syms={ln.split()[-1]:int(ln.split()[0],16) for ln in
              subprocess.check_output(["aarch64-linux-gnu-nm",path/"probe"],text=True).splitlines()
              if ln.split()[-1] in ("safe_stack","data_arena")}
        worker=check.Worker(["qemu-aarch64","-cpu","max",str(path/"probe")])
        try:
            e={"key":word,"word":word,"form":mn}
            records=memory.seeds(e,54017,syms["safe_stack"],False,syms,oracle.LAYOUT)
            observed=worker.ask(0,records)
            want=[]; crossed=False
            for sample in records:
                row=bytearray(sample)
                reg=lambda i: int.from_bytes(row[oracle.LAYOUT[f"X{i}"]:oracle.LAYOUT[f"X{i}"]+8],"little")
                addr=reg(1)
                if word=="f8626820": addr=(addr+reg(2))&oracle.MASK
                if word in ("f8408c20","f8a08c20"):
                    addr+=8 if word=="f8408c20" else 64
                    o=oracle.LAYOUT["X1"]; row[o:o+8]=addr.to_bytes(8,"little")
                off=oracle.LAYOUT["pre_guard"]+addr-syms["data_arena"]; dest=oracle.LAYOUT["X0"]
                if not oracle.LAYOUT["memory"]<=off<=oracle.LAYOUT["post_guard"]-8: raise ValueError(word)
                if mn=="str": row[off:off+8]=row[dest:dest+8]
                else: row[dest:dest+8]=row[off:off+8]
                crossed |= (addr>>12)!=((addr+7)>>12)
                want.append(row)
            if not crossed or b"".join(want)!=observed:
                raise ValueError(f"{word}: wrong memory value / guard / effective address / writeback")
        finally: worker.stop()
    print("Validated scaled, register, pre-indexed, unaligned and cross-page values.")

    # The original corpus word occasionally lost its reservation on real
    # ARM. Exercise it and store-status-discarded single/pair layouts under
    # the same bounded guest LL/SC protocol and independently verify bytes.
    excases={"c81d0ab3":"stxr","c81f7c22":"stxr","883f06d3":"stxp"}
    ee=[q for w,mn in excases.items() for q in
        memory.entries({w:memory.form(int(w,16),mn)},"mem-exclusive") if q[0].endswith("-matched")]
    (path/"p.S").write_text(oracle.source(ee,memory_layout=True))
    subprocess.run(["aarch64-linux-gnu-as","-o",path/"p.o",path/"p.S"],check=True)
    subprocess.run(["aarch64-linux-gnu-ld","-static","-o",path/"probe",path/"p.o"],check=True)
    syms={ln.split()[-1]:int(ln.split()[0],16) for ln in
          subprocess.check_output(["aarch64-linux-gnu-nm",path/"probe"],text=True).splitlines()
          if ln.split()[-1] in ("safe_stack","data_arena")}
    worker=check.Worker(["qemu-aarch64","-cpu","max",str(path/"probe")])
    try:
        for i,(key,w,_) in enumerate(ee):
            e={"key":key,"word":w,"form":excases[w]}
            records=memory.seeds(e,54017,syms["safe_stack"],False,syms,oracle.LAYOUT)
            actual=worker.ask(i,records)
            memory.check_matched_store(e,records,actual,syms,oracle.LAYOUT)
            try: memory.check_matched_store(e,records,b"".join(records),syms,oracle.LAYOUT)
            except ValueError: pass
            else: raise ValueError(f"{w}: a store that never wrote was accepted")
    finally: worker.stop()
    print("Validated bounded matched store success, including discarded status and paired values.")

    # Cross-check native reference collection with an independently calculated
    # state for signed/unsigned choices, overflow, and 8/16/32/64-bit stores.
    # The bytes immediately outside the write and the unwritten upper return
    # bits are part of the full-state comparison.
    names={"ldaddal","ldsmaxalb","ldumaxalb","ldsminlh","lduminlh","swpa"}
    rms=[(f"{n:08x}",mn) for n,mn in memory.synthetic() if mn in names]
    (path/"p.S").write_text(oracle.source([(w,w,False) for w,_ in rms],memory_layout=True))
    subprocess.run(["aarch64-linux-gnu-as","-o",path/"p.o",path/"p.S"],check=True)
    subprocess.run(["aarch64-linux-gnu-ld","-static","-o",path/"probe",path/"p.o"],check=True)
    syms={ln.split()[-1]:int(ln.split()[0],16) for ln in
          subprocess.check_output(["aarch64-linux-gnu-nm",path/"probe"],text=True).splitlines()
          if ln.split()[-1] in ("safe_stack","data_arena")}
    worker=check.Worker(["qemu-aarch64","-cpu","max",str(path/"probe")])
    try:
        for index,(w,mn) in enumerate(rms):
            n=int(w,16); width=1<<(n>>30); bits=width*8; mask=(1<<bits)-1
            samples=memory.seeds({"word":w,"form":mn},54017,syms["safe_stack"],False,syms,oracle.LAYOUT)
            expected=[]
            for sample in samples:
                result=bytearray(sample)
                get=lambda r: int.from_bytes(sample[oracle.LAYOUT[f"X{r}"]:oracle.LAYOUT[f"X{r}"]+8],"little")
                off=oracle.LAYOUT["pre_guard"]+get(1)-syms["data_arena"]
                old=int.from_bytes(result[off:off+width],"little"); value=get(2)&mask
                if mn.startswith("ldadd"): new=old+value
                elif mn.startswith("swp"): new=value
                else:
                    order=(lambda x: x-(1<<bits) if x>>(bits-1) else x) if mn.startswith("lds") else (lambda x:x)
                    new=(min if "min" in mn else max)((old,value),key=order)
                result[off:off+width]=(new&mask).to_bytes(width,"little")
                off=oracle.LAYOUT["X3"];result[off:off+8]=old.to_bytes(8,"little")
                expected.append(result)
            if worker.ask(index,samples)!=b"".join(expected):
                raise ValueError(f"{w} {mn}: wrong atomic old value, boundary, memory width or guard")
    finally: worker.stop()
    print("Atomic width, wraparound, signed/unsigned extrema, returned old data and guards validated.")

    # Each corpus phase executes inside the *adjacent* complete MOPS group.
    # A fresh ELF per target makes main/epilogue probes independent of each
    # other; the answer checks all bytes, end pointers and zero remaining count.
    cases={"1d010443":"cpyp","1d410443":"cpym","1d810443":"cpye","19c6465a":"setm"}
    for w,mn in cases.items():
        selected={w:memory.form(int(w,16),mn)}
        mops_entries=list(memory.entries(selected,"mem-pair"))
        (path/"p.S").write_text(oracle.source(mops_entries,memory_layout=True,signal_receipt=True))
        subprocess.run(["aarch64-linux-gnu-as","-o",path/"p.o",path/"p.S"],check=True)
        subprocess.run(["aarch64-linux-gnu-ld","-static","-o",path/"probe",path/"p.o"],check=True)
        syms={ln.split()[-1]:int(ln.split()[0],16) for ln in
              subprocess.check_output(["aarch64-linux-gnu-nm",path/"probe"],text=True).splitlines()
              if ln.split()[-1] in ("safe_stack","data_arena")}
        e={"key":w,"word":w,"form":mn,"chain":mops_entries[0][2]}
        records=memory.seeds(e,54017,syms["safe_stack"],False,syms,oracle.LAYOUT)
        if mn=="cpym":
            nm=subprocess.check_output(["aarch64-linux-gnu-nm",path/"probe"],text=True)
            pc=int(next(ln.split()[0] for ln in nm.splitlines() if ln.endswith(" probe_0")),16)
            e["pc"]=pc
            dump=subprocess.check_output(["aarch64-linux-gnu-objdump","-d",path/"probe"],text=True)
            e["mops_prerequisites"]=oracle.mops_prerequisites(e,dump)
            first=e["mops_prerequisites"][0]
            # Cortex-A72 lacks MOPS. The same real QEMU guest must first
            # fault on the P word; this synthetic capability receipt only
            # exercises the classifier, not the formal native reference.
            absent=check.Worker(["qemu-aarch64","-cpu","cortex-a72",str(path/"probe")])
            caught=None
            try: absent.ask(0,records)
            except check.sigill_protocol.GuestFault as exc: caught=exc
            finally: exit_code=absent.stop()
            if caught is None: raise ValueError("MOPS prerequisite fault not observed")
            fact={**e,"status":"native-mops-feature-unavailable","native_hwcap2":0,
                  "guest_fault_pc":caught.address,"guest_fault_word":first["word"],
                  "guest_fault_number":caught.number,"guest_fault_stage":"formal",
                  "guest_fault_input":caught.sample,"signal":-4,"process_exit":exit_code}
            assert check.native_mops_feature_unavailable(fact,e)
            assert not check.exact_memory_sigill(fact,e)
            for mutation in ({"native_hwcap2":None},{"native_hwcap2":check.HWCAP2_MOPS},
                             {"guest_fault_pc":e["pc"]},{"guest_fault_word":w},
                             {"process_exit":-9},{"guest_fault_input":1}):
                assert not check.native_mops_feature_unavailable({**fact,**mutation},e)
            positive={**e,"status":"passed","source":"qemu-mops-native-feature-unavailable","mops_value_verified":True}
            assert check.memory_reference_kind(positive["source"],e,fact,positive)=="value"
            assert check.memory_reference_kind(positive["source"],e,fact,{**positive,"mops_value_verified":False}) is None
            assert check.memory_reference_kind("native+qemu-undefined",e,fact,positive) is None
            print("Independent no-MOPS CPU faults at prerequisite P; verified QEMU-only oracle, missing capability/value rejected.")
        worker=check.Worker(["qemu-aarch64","-cpu","max",str(path/"probe")])
        try: actual=worker.ask(0,records)
        finally: worker.stop()
        memory.mops_result(e,records,actual,syms,oracle.LAYOUT,True)
        damaged=bytearray(actual);damaged[oracle.LAYOUT["memory"]+112]^=1
        try: memory.mops_result(e,records,damaged,syms,oracle.LAYOUT,True)
        except ValueError as err:
            if "memory byte" not in str(err): raise
        else: raise ValueError(f"{w}: wrong copied/set byte passed")
    print("MOPS copy prologue/main/epilogue and set: byte, counter, pointer and flag controls validated.")

    # A zero-filled read-only pad would let an always-zero literal load pass.
    # Check the value at the *exact* extreme signed location in the ELF image.
    words=("58800000","587fffe0")
    literal=path/"pattern.bin"
    literal.write_bytes(b"".join(struct.pack("<I",(i*65537+0x9e3779b9)&0xffffffff)
                                  for i in range((2*1048576+16)//4)))
    (path/"p.S").write_text(oracle.source([(w,w,False) for w in words],literal_pattern=literal,memory_layout=True))
    subprocess.run(["aarch64-linux-gnu-as","-o",path/"p.o",path/"p.S"],check=True)
    subprocess.run(["aarch64-linux-gnu-ld","-static","-o",path/"probe",path/"p.o"],check=True)
    subprocess.run(["aarch64-linux-gnu-objcopy","-O","binary","-j",".text",path/"probe",path/"text"],check=True)
    syms={ln.split()[-1]:int(ln.split()[0],16) for ln in
          subprocess.check_output(["aarch64-linux-gnu-nm",path/"probe"],text=True).splitlines()
          if ln.split()[-1] in ("safe_stack","data_arena","probe_0","probe_1","_start")}
    code=(path/"text").read_bytes()
    worker=check.Worker(["qemu-aarch64","-cpu","max",str(path/"probe")])
    try:
        for i,w in enumerate(words):
            sample=memory.seeds({"word":w,"form":"ldr"},54017,syms["safe_stack"],False,syms,oracle.LAYOUT)[0]
            outside=syms[f"probe_{i}"]-syms["_start"]+(-1048576 if i==0 else 1048572)
            result=bytearray(sample)
            expected=code[outside:outside+8]
            if len(expected)!=8 or expected==bytes(8): raise ValueError(f"{w}: vacuous literal check")
            result[oracle.LAYOUT["X0"]:oracle.LAYOUT["X0"]+8]=expected
            if worker.ask(i,[sample])!=bytes(result): raise ValueError(f"{w}: incorrect literal address/value")
    finally: worker.stop()
    print("Both signed literal endpoints returned their actual unique ELF payload.")

# Use a real QEMU guest SIGILL with SP inside our own measured data arena.
# The separate signal stack proves this receipt does not rely on the operand SP.
with tempfile.TemporaryDirectory() as tmp:
    path=Path(tmp)
    (path/"p.S").write_text(oracle.source([("00000000","00000000",False)],
                                       signal_receipt=True,memory_layout=True))
    subprocess.run(["aarch64-linux-gnu-as","-o",path/"p.o",path/"p.S"],check=True)
    subprocess.run(["aarch64-linux-gnu-ld","-static","-o",path/"probe",path/"p.o"],check=True)
    sym={ln.split()[-1]:int(ln.split()[0],16) for ln in
         subprocess.check_output(["aarch64-linux-gnu-nm",path/"probe"],text=True).splitlines()
         if ln.split()[-1] in ("safe_stack","data_arena","probe_0")}
    target={"word":"00000000","pc":sym["probe_0"]}
    arg=bytearray(oracle.seeds("0b020020",54017,sym["safe_stack"])[0])
    offset=oracle.LAYOUT["SP"]
    arg[offset:offset+8]=(sym["data_arena"]+16).to_bytes(8,"little")
    worker=check.Worker(["qemu-aarch64","-cpu","max",str(path/"probe")])
    caught=None
    try: worker.ask(0,[bytes(arg)])
    except check.sigill_protocol.GuestFault as exc: caught=exc
    finally: code=worker.stop()
    if caught is None: raise ValueError("private-SP SIGILL probe returned no guest wire fault")
    row={**target,"guest_fault_pc":caught.address,"guest_fault_word":target["word"],
         "guest_fault_number":caught.number,"guest_fault_input":caught.sample,
         "guest_fault_stage":"formal","process_exit":code,"signal":-4}
    assert check.exact_memory_sigill(row,target)
    for mutation in ({"process_exit":-9},{"guest_fault_word":"00000001"},
                     {"guest_fault_pc":target["pc"]+4},{"guest_fault_stage":"warm"},
                     {"guest_fault_input":1},{"guest_fault_number":11}):
        assert not check.exact_memory_sigill({**row,**mutation},target)
    native={**row,"status":"native-unsupported"}
    qemu={**row,"status":"undefined-confirmed"}
    assert check.memory_reference_kind("native+qemu-undefined",target,native,qemu)=="dual-sigill"
    assert check.memory_reference_kind("native+qemu-undefined",target,{**native,"process_exit":-9},qemu) is None
    assert check.memory_reference_kind("native+qemu-undefined",target,native,None) is None
    assert check.memory_reference_kind("native+qemu",target,native,qemu) is None
    print("Independent QEMU SIGILL uses a separate signal stack; wrong word/PC/stage/exit rejected.")
# Exact known failures must not become a whole-word or whole-mode waiver.
# This check uses ordinary synthetic integer bytes only.
import hashlib
blob=bytes(oracle.RECORD); expected=bytes(oracle.RECORD); actual=bytearray(expected);actual[0]=1
row={"key":"01020304","mode":oracle.MODES[0],"case":0,"input":hashlib.sha256(blob).hexdigest(),
     "diffs":[{"field":"X0","actual":"0100000000000000","expected":"0000000000000000"}]}
entry={"key":row["key"],"word":row["key"],"asm":"synthetic"}
assert oracle.LAYOUT["X0"]==0
packed={**row,"modes":list(oracle.MODES)};del packed["mode"]
records=check.expand_modes(packed);known={(r["key"],r["mode"],r["case"]):r for r in records}
for mode in oracle.MODES:
    assert check.mismatch(expected,bytes(actual),[blob],entry,mode,0,known)==([],{(row["key"],mode,0)})
    changed=bytearray(actual);changed[0]=2
    assert check.mismatch(expected,bytes(changed),[blob],entry,mode,0,known)[0]
    assert check.mismatch(expected,bytes(actual),[b"\x01"+blob[1:]],entry,mode,0,known)[0]
    assert check.mismatch(expected,expected,[blob],entry,mode,0,known)==([],set())  # XPASS gate consumes unseen keys
for bad in ([],["all"],[oracle.MODES[0],oracle.MODES[0]]):
    try: check.expand_modes({**packed,"modes":bad})
    except ValueError: pass
    else: raise AssertionError("a wildcard or ambiguous known mode was accepted")

# Crypto and EL0 value rows with random inputs, on synthetic bytes: two fixed
# inputs (the first one listed as wrong in X0) followed by one random input.
system_blobs=[bytes([i])*oracle.RECORD for i in range(3)]
system_expected=bytes(3*oracle.RECORD)
def system_actual(*changes):
    out=bytearray(system_expected)
    for case,field,value in changes: out[case*oracle.RECORD+oracle.LAYOUT[field]]=value
    return bytes(out)
system_entry={"key":"05060708","word":"05060708","asm":"synthetic"}
listed,_=check.mismatch(system_expected,system_actual((0,"X0",1)),system_blobs,system_entry,
                        oracle.MODES[0],54017,{},random_from=0)
system_known={(r["key"],r["mode"],r["case"]):r for r in listed}
def system_verdict(changes,entry=system_entry,tail=1,blobs=system_blobs):
    row={"expected_tier":"interpreter"}; size=len(blobs)*oracle.RECORD
    check.system_value_result(system_expected[:size],system_actual(*changes)[:size],blobs,entry,
                              oracle.MODES[0],54017,system_known,None,tail,row)
    return row
row=system_verdict([(0,"X0",1)])
assert row["status"]=="known-failure" and row["random_wrong_inputs"]==0
row=system_verdict([(0,"X0",1),(2,"X0",9)])  # other bytes, listed register: recorded only
assert row["status"]=="known-failure" and row["random_wrong_inputs"]==1 and row["random_novel_inputs"]==0
receipt=row["random_mismatches"][0]
assert receipt["case"]==2 and receipt["input_bytes"]==system_blobs[2].hex() and receipt["tier"]=="I"
assert receipt["diffs"][0]["expected"]!=receipt["diffs"][0]["actual"]
row=system_verdict([(0,"X0",1),(2,"X0",9),(2,"X1",1)])
assert row["status"]=="failed" and row["random_mismatches"][0]["unreviewed_fields"]==["X1"]
row=system_verdict([(2,"X0",1)],entry={**system_entry,"key":"0a0b0c0d"})
assert row["status"]=="failed" and row["random_novel_inputs"]==1
for changed in ([(0,"X0",2)],[(0,"X0",1),(0,"X1",1)],[(0,"X0",1),(1,"X0",1)]):
    assert system_verdict(changed)["status"]=="failed"  # fixed inputs stay exact
row=system_verdict([(2,"X0",1)])
assert row["status"]=="failed" and row["missing_reviewed_cases"]==[0]
row=system_verdict([(0,"X0",1)],tail=16,blobs=system_blobs[:1])  # single-sample probe
assert row["status"]=="known-failure" and row["random_input_count"]==0

# A listed MTE error accepts one complete frame while both references agree.
import json
import traps
reference_values=[f"{i:016x}:a0000000:1" for i in range(4)]
def mte_line(values): return "hwcap=0 cpuinfo=-1 "+" ".join(values)+" runs=1"
wrong_line=mte_line([f"{i+16:016x}:a0000000:0" for i in range(4)])
mte_record={"reference_values":reference_values,"actual_frame":wrong_line+" | synthetic"}
with tempfile.TemporaryDirectory() as tmp:
    answer=Path(tmp)/"01020304.json"
    def mte_verdict(line,values=reference_values):
        answer.write_text(json.dumps({"values":values,"source":"native+qemu"}))
        row={"status":"failed","frame":line+" | synthetic"}
        try: traps.known_mte_result(row,line,answer.parent,"01020304",mte_record)
        except ValueError: pass
        return row["status"]
    assert mte_verdict(wrong_line)=="known-failure"
    assert mte_verdict(mte_line(reference_values))=="unexpected-pass"
    assert mte_verdict(wrong_line.replace("0000000000000010","0000000000000020"))=="failed"
    assert mte_verdict(wrong_line,values=list(reversed(reference_values)))=="failed"


# A recorded signal-class/si_code divergence accepts only the entire exact
# observed frame. A restored native outcome is XPASS, not silent success.
e=check.fixed_frame(4,1);a=check.fixed_frame(4,-6);rec={"expected_frame":e,"actual_frame":a}
assert check.judge_frame(a,e,rec)=="known-failure"
assert check.judge_frame(e,e,rec)=="unexpected-pass"
assert check.judge_frame(a.replace("pc=1","pc=0"),e,rec)=="failed"
assert check.judge_frame(a,check.fixed_frame(5,1),rec)=="failed"
assert check.judge_frame(a,e,None)=="failed"

# feature advertisement diagnosis is independent of whether the rest of the
# signal ABI is correct. Neither a wrong site nor SIGTRAP means unsupported.
import traps
for signo,offset,hw,expected in ((4,0,1,True),(4,4,1,False),(5,0,1,False),(4,0,0,False)):
    probe={"form":"sme-ref-sme2","status":"failed","last_signal":{"signo":signo,"pc_offset":offset,"si_code":-6}}
    traps.observed_optional(probe,f"hwcap={hw} cpuinfo=-1 runs=0 illegal=1 code=-6")
    assert bool(probe.get("advertised_missing"))==expected and probe["status"]=="failed"


# A failed or malformed mapping must not erase the next mapping's receipt.
# Synthetic line transport only; the true publication check stays in the ELF.
import supplement
fake_cache = """
import sys
case=int(sys.argv[1])
if case==0:
    print('invalid HOT receipt',flush=True)
else:
    print(f'HOT {case} 1000 1000 {2 if case==1 else 1} 1',flush=True)
    if sys.stdin.buffer.read(1)!=b'g': sys.exit(3)
    want='44222703' if case==1 else '00002703'
    got='33441122' if case==1 else want
    print(f'RESULT {case} {want} {got} 00007365',flush=True)
"""
rc, detail=supplement.cache_run([sys.executable,"-c",fake_cache],"native")
samples=json.loads(detail)
assert rc==1 and samples["0"]["ok"] is False and "bad cache warm event" in samples["0"]["error"]
assert samples["1"]["ok"] is False and samples["1"]["actual"]!=samples["1"]["expected"]
assert samples["2"]["ok"] is True and samples["2"]["neighbor"]=="00007365"

# Heavy evidence may reach the profile map late, but its absence stays red.
with tempfile.TemporaryDirectory() as tmp:
    class fake_worker: map=Path(tmp)/"perf.map"
    assert supplement.heavy_evidence(fake_worker,16,16,1,timeout=0)["0x10"]["ok"] is False
    fake_worker.map.write_text("abc 0x4 probe_heavy_0x10+4\n")
    assert supplement.heavy_evidence(fake_worker,16,16,1,timeout=0)["0x10"]["ok"] is True
    assert supplement.heavy_evidence(fake_worker,16,20,1,timeout=0)["0x14"]["ok"] is False

# The host tracer and ISA checks belong to the same cheap CI protocol gate.
subprocess.run([sys.executable, "-I", "-B", str(oracle.HERE/"test-fp-protocol.py")], check=True)

# The vector severity descriptor is intentionally not an oracle. These tests
# concern accurate output semantics only, and the raw mismatch remains red.
from vector import severity_lanes, severity_consumers
for inst,op,expected in (
        ("fadd v3.4s, v4.4s, v5.4s","fadd",{"V3":[(0,4),(4,4),(8,4),(12,4)]}),
        ("fmax v3.2s, v4.2s, v5.2s","fmax",{"V3":[(0,4),(4,4)]}),
        ("fcvtn2 v3.8h, v4.4s","fcvtn2",{"V3":[(8,2),(10,2),(12,2),(14,2)]}),
        ("bfcvtn v3.4h, v4.4s","bfcvtn",{"V3":[(0,2,"bf16"),(2,2,"bf16"),(4,2,"bf16"),(6,2,"bf16")]}),
        ("fmaxv h3, v4.8h","fmaxv",{"V3":[(0,2)]}),
        ("fcmeq v3.4s, v4.4s, v5.4s","fcmeq",{}),
        ("fcvtzs v3.4s, v4.4s","fcvtzs",{}),
        ("sqdmull s3, h4, h5","sqdmull",{}),
        ("fmov v3.4s, #1.0","fmov",{}),
        (".inst 0x4ea0f400","fmax",{})):
    if severity_lanes({"asm":inst,"form":op})!=expected:
        raise ValueError(f"incorrect output lane semantics {inst}")

probe={"key":"4e20f400-chain","form":"fmax","asm":"fmax v0.4s, v2.4s, v3.4s",
       "chain":["eor v1.16b,v1.16b,v0.16b","addp v2.4s,v1.4s,v0.4s"]}
seed=bytes(oracle.RECORD)
reference=bytearray(seed); result=bytearray(seed)
for record,nan in ((reference,0x7fc00001),(result,0x7fc00002)):
    # Zero original V1, so EOR copies V0 and ADDP produces pairwise integer sums.
    v=nan.to_bytes(4,"little")*4
    pair=((2*nan)&0xffffffff).to_bytes(4,"little")*4
    for name,value in (("V0",v),("V1",v),("V2",pair)):
        offset=oracle.LAYOUT[name]
        record[offset:offset+16]=value
if severity_consumers(probe,seed,reference,result,oracle.LAYOUT)!={"V1","V2"}:
    raise ValueError("exact consumer propagation was not identified")
result[oracle.LAYOUT["V2"]]^=1
if severity_consumers(probe,seed,reference,result,oracle.LAYOUT)!={"V1"}:
    raise ValueError("arbitrary consumer corruption incorrectly downgraded")
result[oracle.LAYOUT["V1"]]^=1
if severity_consumers(probe,seed,reference,result,oracle.LAYOUT):
    raise ValueError("incorrect EOR result incorrectly downgraded")
print("Vector severity follows actual output lanes and exact consumer propagation.")

# CI-only checks: severity metadata never changes the raw comparison. Prove a
# real high-half error, an integer NaN-looking mask, QC loss and FZ-only grouping.
import vector, severity, guest_caps
# A saturated product and its exact neighbour give identical result bits.
# Both must reach each mode with QC initially clear as well as set.
for word, op, inputs in (("5e62b420", "sqdmulh", ((0x8000, 0x8000), (0x8000, 0x8001))),
                         ("5f089c20", "sqrshrn", ((0x7f7f,), (0x7f80,))),
                         ("7f089c20", "uqrshrn", ((0xff7f,), (0xff80,)))):
    assert (op, int(word, 16)) in set(vector.scalar_saturation_words())
    cases=vector.scalar_qc_cases({"word":word, "form":op}, bytes(oracle.RECORD), oracle.LAYOUT)
    for i, pair in enumerate(inputs):
        for qc in (0, 1):
            case=cases[2*i+qc]
            for j, value in enumerate(pair, 1):
                assert struct.unpack_from("<H", case, oracle.LAYOUT[f"V{j}"])[0]==value
            assert struct.unpack_from("<I", case, oracle.LAYOUT["FPSR"])[0]==(qc << 27 | 0x91)
seed=bytearray(oracle.RECORD)
reference=bytearray(seed); result=bytearray(seed)
probe={"key":"0e20f400","word":"0e20f400","form":"fmax","asm":"fmax v0.2s, v1.2s, v2.2s"}
off=oracle.LAYOUT["V0"]
reference[off:off+4]=(0x7fc00001).to_bytes(4,"little")
result[off:off+4]=(0x7fc00002).to_bytes(4,"little")
if severity.classify(vector,probe,seed,reference,result,oracle.LAYOUT)["kind"]!="nan":
    raise ValueError("NaN lane representation misclassified")
result[off+12]=1
if severity.classify(vector,probe,seed,reference,result,oracle.LAYOUT)["kind"]!="value":
    raise ValueError("non-result high-half corruption classified as NaN")
result[off+12]=0
if severity.classify(vector,{**probe,"form":"fcmeq","asm":"fcmeq v0.2s,v1.2s,v2.2s"},seed,reference,result,oracle.LAYOUT)["kind"]!="value":
    raise ValueError("NaN-looking integer mask classified as floating result")
result[:]=reference
reference[oracle.LAYOUT["FPSR"]+3]=8
seed[oracle.LAYOUT["FPCR"]+3]=1
row=severity.classify(vector,probe,seed,reference,result,oracle.LAYOUT)
if row["kind"]!="flags" or not row["qc_lost"] or severity.fpcr_group(row["fpcr"])!="FZ":
    raise ValueError("QC/FZ classification incorrect")
fixed=vector.seeds(probe,54017,0x600000,False,{},oracle.LAYOUT)
other=vector.seeds(probe,12345,0x600000,False,{},oracle.LAYOUT)
weekly=vector.seeds(probe,12345,0x600000,True,{},oracle.LAYOUT)
if (other[:len(fixed)]!=fixed or weekly[:len(fixed)]!=fixed or
        len(other)-len(fixed)!=vector.tail_inputs(12345,False) or
        len(weekly)-len(fixed)!=vector.tail_inputs(12345,True)):
    raise ValueError("reviewed fixed vector inputs change when seed/weekly changes")
# Vector fixed-default extension: compare every legacy byte/case index and the
# replay-only tail at three seeds/run kinds. No fixture is executed on a
# developer host; these are the ordinary CI protocol checks.
from itertools import product
layout=oracle.LAYOUT
for case in (
        {"word":"0e20f400","form":"fmax","asm":"fmax v0.2s, v1.2s, v2.2s"},
        {"word":"0ef9d839","form":"frecpe","asm":"frecpe v25.4h, v1.4h"},
        {"word":"4e61f800","form":"frecpe","asm":"frecpe v0.2d, v1.2d"},
        {"word":"0ea16820","form":"bfcvtn","asm":"bfcvtn v0.4h, v1.4s"},
        {"word":"0e21d820","form":"scvtf","asm":"scvtf v0.2s, v1.2s"},
        {"word":"0e22f420","form":"fmax","asm":".inst 0x0e22f420"},
        {"word":"0e220c20","form":"sqadd","asm":"sqadd v0.8b, v1.8b, v2.8b"}):
    case["key"]=case["word"]
    added=vector.default_inputs(case,0x600000,layout)
    legacy_fixed=vector.legacy_seeds(case,54017,0x600000,False,{},layout)
    for seed,weekly in ((54017,False),(12345,False),(12345,True)):
        entry=case.copy()
        prior=vector.legacy_seeds(entry,seed,0x600000,weekly,{},layout)
        got=vector.seeds(entry,seed,0x600000,weekly,{},layout)
        end=len(prior)-vector.tail_inputs(seed,weekly)
        assert prior[:end]==legacy_fixed and got[:end]==prior[:end]
        assert got[end:end+len(added)]==added
        old_tail=prior[end:]
        if weekly and added:
            # New policy: explicitly set half of weekly FPCR controls to zero,
            # without changing any seed operands or non-FPCR input bytes.
            off,n=layout.offset["FPCR"]
            old_tail=[b[:off]+bytes(n)+b[off+n:] if i%2==0 else b
                      for i,b in enumerate(old_tail)]
            assert sum(severity.field(b,layout,"FPCR")==bytes(n) for b in old_tail)>=8
        rounding=vector.rounding_cases(entry,prior[0],layout)
        assert got[end+len(added):end+len(added)+len(rounding)]==rounding
        assert got[end+len(added)+len(rounding):]==old_tail
        assert len(got)<=vector.MAX_INPUTS
        if added:
            assert entry["added_fixed_start"]==end and len(added)>=32
            assert all(severity.field(b,layout,"FPCR")==bytes(8) for b in added)
        else:
            assert "added_fixed_start" not in entry and got==prior
    assert bool(added)==case["form"].startswith(("f","bf","scvtf"))

# Every pair of default boundary values occurs for *each* lane of the two
# physically distinct FP32 sources; no register is a repeated lane splat.
pair=vector.default_inputs({"word":"0e20f400","form":"fmax",
                            "asm":"fmax v0.2s, v1.2s, v2.2s"},0x600000,layout)
palette={x.to_bytes(4,"little") for x in vector.default_edges(32,True)}
assert len(pair)==vector.DEFAULT_P**2 and len(palette)==vector.DEFAULT_P
for lane in range(4):
    def lane_value(b,r): return severity.field(b,layout,r)[4*lane:4*lane+4]
    assert {(lane_value(b,"V1"),lane_value(b,"V2")) for b in pair}==set(product(palette,palette))
for b in pair:
    for r in ("V1","V2"):
        data=severity.field(b,layout,r)
        assert len({data[i:i+4] for i in range(0,16,4)})==4
assert len(set(vector.default_edges(8,True)))==17
assert all(len(set(row))==16 for row in vector.default_lanes(8,16,True,False))

# Explicit finite rounding boundaries, independent constants rather than the
# generator's own output. These inspect fixture inputs; ARM/QEMU still supply
# all of the actual arithmetic expected values in the matrix.
for mnemonic,asm,word,width,centers in (
        ("frinta","frinta v0.4s, v1.4s","6e218820",32,(0x3f000000,0x3fc00000,0x40200000)),
        ("frintn","frintn v0.4s, v1.4s","4e218820",32,(0x3f000000,0x3fc00000,0x40200000)),
        ("fcvtas","fcvtas v0.4s, v1.4s","4e21c820",32,(0x3f000000,0x3fc00000,0x40200000)),
        ("fcvtn","fcvtn v0.4h, v1.4s","0e216820",32,(0x3f801000,0x3f803000)),
        ("fcvtn2","fcvtn2 v0.8h, v1.4s","4e216820",32,(0x3f801000,0x3f803000)),
        ("fcvtxn","fcvtxn v0.2s, v1.2d","2e616820",64,(0x3ff0000010000000,0x3ff0000030000000)),
        ("bfcvtn","bfcvtn v0.4h, v1.4s","0ea16820",32,(0x3f808000,0x3f818000))):
    entry={"word":word,"key":word,"form":mnemonic,"asm":asm}
    expected={s | (c+d) for c in centers for s in (0,1<<(width-1)) for d in (-1,0,1)}
    prior=vector.prior_seeds(entry,54017,0x600000,False,{},layout)
    for seed,weekly in ((54017,False),(19,False),(19,True)):
        raw=vector.prior_seeds(entry,seed,0x600000,weekly,{},layout)
        got=vector.seeds(entry,seed,0x600000,weekly,{},layout)
        assert entry["rounding_fixed_start"]==len(prior) and got[:len(prior)]==prior
        end=len(got)-vector.tail_inputs(seed,weekly)
        added=got[len(prior):end]
        assert len(added)==len(expected) and len(got)<=vector.MAX_INPUTS
        assert all(severity.field(b,layout,"FPCR")==bytes(8) and
                   severity.field(b,layout,"FPSR")==bytes(8) for b in added)
        n=width//8
        for lane in range(16//n):
            assert {int.from_bytes(severity.field(b,layout,"V1")[lane*n:(lane+1)*n],"little")
                    for b in added}==expected
        assert all(severity.field(b,layout,"V0")==severity.field(prior[0],layout,"V0") for b in added)
        expected_tail=raw[len(prior):]
        if weekly:
            off,n=layout.offset["FPCR"]
            expected_tail=[b[:off]+bytes(n)+b[off+n:] if i%2==0 else b
                           for i,b in enumerate(expected_tail)]
        assert got[end:]==expected_tail
print("Vector rounding ties, independent lanes, historical fixed prefix and weekly FPCR controls validated.")

# A later request's precise guest fault must retain the global sample number,
# not be mistaken for an undefined instruction at the first formal input.
class ChunkFault(check.Worker):
    def __init__(self): self.requests=[]
    def ask(self,index,blobs,warm=0):
        if len(blobs)>oracle.MAX_CASES:
            return super().ask(index,blobs,warm)
        self.requests.append(len(blobs))
        if len(self.requests)==2: raise check.sigill_protocol.GuestFault(4,0x400000)
        return b"".join(blobs)
chunked=ChunkFault()
try: chunked.ask(0,[bytes(oracle.RECORD)]*(oracle.MAX_CASES+1))
except check.sigill_protocol.GuestFault as exc:
    assert exc.sample==oracle.MAX_CASES and chunked.requests==[oracle.MAX_CASES,1]
else: raise ValueError("later chunk SIGILL lost its global sample index")

# The top report groups by instruction name and counts distinct fixtures, not
# input observations or repeated modes. Only actual default value details
# belong there; complete input and differing bytes survive in the example.
from summary import default_value_table
example={"key":"same-key","encoding":"0e20f400","asm":"fmax v0.2s, v1.2s, v2.2s",
         "case":3,"mode":"interpret-only","tier":"I","group":"default","fpcr":0,
         "input_bytes":pair[0].hex(),"diffs":[{"field":"V0","expected":"01000000","actual":"02000000"}],
         "marks":[["V0","lane",False,False,False]]}
def report(d,source="native+qemu"): return {"source":source,"severity":{"details":[d,d]}}
table=default_value_table({"same-key":{"interpret-only":report(example),
                                      "two-gear":report(dict(example,mode="two-gear",tier="H"))},
                           "another":{"two-gear":report(dict(example,key="another",mode="two-gear",tier="H"),"qemu")},
                           "fz-only":{"two-gear":report(dict(example,key="fz-only",group="FZ",fpcr=1<<24))}})
assert sum(line.startswith("| fmax | 2 (1/1) | interpret-only, two-gear |") for line in table)==1
assert any("V1=" in line and "01000000" in line and "02000000" in line for line in table)
print("Default vector pairs, per-lane distinction, exact old prefix, random suffix, chunk fault index and top report validated.")
with tempfile.TemporaryDirectory() as tmp:
    path=Path(tmp)
    subprocess.run(["aarch64-linux-gnu-as","-o",path/"caps.o",Path(__file__).with_name("guest-caps.S")],check=True)
    subprocess.run(["aarch64-linux-gnu-ld","-static","-o",path/"caps",path/"caps.o"],check=True)
    receipt=guest_caps.parse(subprocess.check_output(["qemu-aarch64","-cpu","max",path/"caps"]))
    if guest_caps.claim(receipt,probe)["auxv"]!="yes":
        raise ValueError("guest capability probe missed QEMU's ARM64 ASIMD")
print("Strict vector severity, fixed seed retention and guest capability wire validated.")

# Exercise sparse section layout, real destinations and unchanged state before
# the costly build. Same bytes, same guest PCs, same invariants as the matrix.
import branch_condition
assert branch_condition.unreachable_reason(0x6a020020,2,{1})=="architecturally unreachable: ANDS/BICS always clear C and V"
assert branch_condition.unreachable_reason(0xea220020,6,{1})=="architecturally unreachable: ANDS/BICS always clear C and V"
assert branch_condition.unreachable_reason(0xf2400020,4,{1})=="architecturally unreachable: ANDS #1 always clears N (also C and V)"
assert branch_condition.unreachable_reason(0xb1000420,8,{1})=="architecturally unreachable: ADDS #1 cannot have C=1 and Z=0"
assert "not reached by deterministic" in branch_condition.unreachable_reason(0xb1000420,2,{1})
assert branch_condition.unreachable_reason(0xb1000420,2,set())==""
# Existing branch protocol continues below.
import branch
with tempfile.TemporaryDirectory() as tmp:
    path=Path(tmp)
    words=("10000001","9000001e","14000001","16000000","95ffffff","54000040",
           "b5ffffe3","b707ffe3","17ffffff","d61f0000","d63f03c0","d65f0020","d63f093f","d73f092a","d65f0bff","d63f0fdf")
    entries=[(w,w,False) for w in words]
    entries += [(f"{w:08x}-{name}",f"{w:08x}",{"flow":name}) for name,w in branch.branchflows.WORDS.items()]
    # Exercise all producer forms and the four individual flags in the quick
    # reference job before the full matrix compares all sixteen conditions.
    entries += [(f"{0x54000100|cc:08x}-flags-{prod:08x}",f"{0x54000100|cc:08x}",{"producer":prod})
                for prod in branch.flagchains.producers() for cc in (0,2,4,6)]
    heavy_only={"17ffffff"}
    fixture=branch.Fixture(entries,heavy_only)
    (path/"b.S").write_text(oracle.source(entries,heavy_only,fixture=fixture))
    (path/"b.ld").write_text(fixture.linker())
    subprocess.run(["aarch64-linux-gnu-as","-o",path/"b.o",path/"b.S"],check=True)
    subprocess.run(["aarch64-linux-gnu-ld","-static","-z","max-page-size=65536","-T",path/"b.ld",
                    "-o",path/"branch",path/"b.o"],check=True)
    symbols={}
    for line in subprocess.check_output(["aarch64-linux-gnu-nm",path/"branch"],text=True).splitlines():
        bits=line.split()
        if len(bits)==3: symbols[bits[2]]=int(bits[0],16)
    # The heavy tier follows a forward jump for up to 800 bytes, see Fixture.assembly.
    flow_ends=[]
    for i,(key,_,chain) in enumerate(entries):
        if isinstance(chain,dict) and "flow" in chain:
            if symbols[f"flow_start_{i}"]>=symbols[f"entry_{i}"]:raise AssertionError(f"{key}: forward jump to the flow")
            flow_ends.append(symbols[f"end_{i}"])
    if symbols["branch_land0"]-max(flow_ends)<4096:raise AssertionError("landing code close behind a flow")
    worker=check.Worker(["qemu-aarch64","-cpu","max",str(path/"branch")])
    worker.auth_indices={i for i,(_,w,_) in enumerate(entries) if branch.branch_auth.kind(int(w,16))}
    try:
        for i,(key,w,chain) in enumerate(entries):
            e={"key":key,"word":w,"chain":chain,"index":i,"pc":symbols[f"probe_{i}"]}
            inputs=branch.seeds(e,54017,symbols["safe_stack"],False,symbols,oracle.LAYOUT)
            values=worker.ask(i,inputs)
            branch.check_reference(e,inputs,values,oracle.LAYOUT,symbols)
            branch.condition_edges(e,inputs,values,oracle.LAYOUT)
            # A corrupted sentinel must fail even when the remaining bytes,
            # including the architectural result, exactly match.
            changed=bytearray(values);changed[oracle.LAYOUT["padding"]]^=1
            try: branch.check_reference(e,inputs,changed,oracle.LAYOUT,symbols)
            except ValueError as exc:
                if "padding" not in str(exc):raise
            else: raise ValueError(f"{w}: corrupt landing marker was accepted")
    finally: worker.stop()
    print("Sparse branch layout, maximum displacements, BLR X30 and sentinel negative control validated.")

# The only way a taken raw zero displacement reaches a result is the fixture's
# POSIX timer observing that exact PC. A fall-through has another marker.
import branch_zero
with tempfile.TemporaryDirectory() as tmp:
    path=Path(tmp)
    words=("14000000","94000000","54000000","34000000","35000000","37000010")
    entries=[(w,w,False) for w in words]
    fixture=branch.Fixture(entries,set())
    (path/"z.S").write_text(oracle.source(entries,fixture=fixture))
    subprocess.run(["aarch64-linux-gnu-as","-o",path/"z.o",path/"z.S"],check=True)
    subprocess.run(branch_zero.link("aarch64-linux-gnu-gcc",path/"z.o",path/"zero",entries,
                                    oracle.LAYOUT,oracle.HERE/"branch-zero.c"),check=True)
    syms={f[2]:int(f[0],16) for line in subprocess.check_output(
        ["aarch64-linux-gnu-nm",path/"zero"],text=True).splitlines()
        if len(f:=line.split())==3}
    worker=check.Worker(["qemu-aarch64","-cpu","max",str(path/"zero")])
    try:
        for index,w in enumerate(words):
            e={"key":w,"word":w,"chain":False,"index":index,"pc":syms[f"probe_{index}"]}
            inputs=branch.seeds(e,54017,syms["safe_stack"],False,syms,oracle.LAYOUT)
            values=worker.ask(index,inputs)
            branch.check_reference(e,inputs,values,oracle.LAYOUT,syms)
            if worker.ask(index,[inputs[0]],16)!=b"W":raise ValueError("self-loop warm failed")
    finally: worker.stop()
    print("Bounded exact-PC self-loops and independent fall-through capture validated.")

    # UDF #0 is an ordinary guaranteed illegal instruction in this separate
    # fixture-only control; it is not an entry in the branch coverage matrix.
    # Preparation must not exit early or publish a wire receipt. The formal
    # request still reports the actual target fault, as does a warm request.
    illegal_entries=[("fixture-udf","00000000",False)]
    (path/"ill.S").write_text(branch_zero.assembly(illegal_entries,set(),oracle.LAYOUT))
    subprocess.run(["aarch64-linux-gnu-as","-o",path/"ill.o",path/"ill.S"],check=True)
    subprocess.run(branch_zero.link("aarch64-linux-gnu-gcc",path/"ill.o",path/"zero-ill",illegal_entries,
                                    oracle.LAYOUT,oracle.HERE/"branch-zero.c"),check=True)
    ill_syms={f[2]:int(f[0],16) for line in subprocess.check_output(
        ["aarch64-linux-gnu-nm",path/"zero-ill"],text=True).splitlines()
        if len(f:=line.split())==3}
    arg=bytearray(oracle.RECORD)
    offset=oracle.LAYOUT["SP"]
    arg[offset:offset+8]=ill_syms["safe_stack"].to_bytes(8,"little")
    for warm in (0,16):
        illegal=check.Worker(["qemu-aarch64","-cpu","max",str(path/"zero-ill")])
        caught=None
        try: illegal.ask(0,[bytes(arg)],warm)
        except check.sigill_protocol.GuestFault as exc: caught=exc
        finally: code=illegal.stop()
        if (caught is None or caught.number!=4 or caught.address!=ill_syms["probe_0"]
                or caught.sample!=0 or code!=check.sigill_protocol.EXIT):
            raise ValueError(f"self-loop fixture lost real target SIGILL (warm={warm}, fault={caught}, exit={code})")
    print("Illegal self-loop fixture target reports its actual SIGILL after preparation and during warm-up.")

# The baseline audit uses synthetic table entries only. Retiring a row without
# scheduling its raw primary instruction must fail even if another variant exists.
before={"11111111":("example","synthetic")}
if oracle.compare_unlisted(before,{},{"11111111"})!={"11111111"}:
    raise ValueError("scheduled primary row could not retire its unlisted marker")
try: oracle.compare_unlisted(before,{},{"11111111-extra"})
except ValueError as exc:
    if "without formal tests" not in str(exc):raise
else:raise ValueError("deleted unlisted row accepted without a primary formal test")
