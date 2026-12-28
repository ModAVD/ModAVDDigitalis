# SPDX-License-Identifier: Apache-2.0
"""Architected exception signal frames: fixed UDF/BRK/HLT, each case isolated."""
import json
from pathlib import Path
import re
import signal
import subprocess
import time

HERE=Path(__file__).resolve().parent
CATEGORY="sys-traps"

def observed_optional(row,line):
    # A bad si_code must not erase the stronger fact that a capability
    # advertised by THIS guest faulted at the exact original instruction.
    # This function only annotates; the independent full-frame gate is unchanged.
    match=re.match(r"hwcap=([01]) cpuinfo=(-1|0|1) ",line)
    tag=re.search(r"(?:^| )runs=([01])(?: |$)",line)
    if not match or not tag:return
    hw,cpu=map(int,match.groups()); frame=row["last_signal"]
    family=row["form"]
    name=family[8:] if family.startswith("sme-ref-") else "sme" if family.startswith("svcr-") else family.split("-",1)[0]
    row.update(hwcap_claim=hw,cpuinfo_claim=cpu,feature_name=name)
    fault=(tag[1]=="0" and frame["signo"]==signal.SIGILL and frame["pc_offset"]==0)
    if fault:
        row["observed_undefined_at_site"]=True
        if hw or cpu==1: row["advertised_missing"]=True

def build(args,entries,meta):
    out=args.output
    elf=out/"trap-probe"
    # Only the owned, fixed matrix-register words use streaming setup. Keep
    # the C compiler at its default baseline; advanced assembly is conditional.
    asm=[".arch armv9-a+sme",".text"]
    sme_bits={"sme_i16i64":24,"sme_f64f64":25,"sme_i8i32":26,"sme_f16f32":27,
              "sme_b16f32":28,"sme_f32f32":29, "sme":23, "sme2":37, "sve2p1-or-sme2":64,
              "sme_mop4":65,"sme_mop4_i16i64":66,"sme2_i16i64":67,"sme_f8f32":59,
              "sme_f8f16":58,"sme_b16b16":41,"sme_f16f16":42,
              "sme_stmop":68,"sme_stmop_f8f32":69,"sme_stmop_b16b16":70}
    memory={}
    for line in (HERE/"sme-memory.tsv").read_text().splitlines():
        if not line or line.startswith("#"):continue
        w,_,cap,rn,rm=line.split()
        memory[w]=(int(rn),int(rm),cap)
    for i,(_,word,_) in enumerate(entries):
        cssc=meta["trap_forms"][word].startswith("cssc-")
        sme=meta["trap_forms"][word].startswith("sme-ref-")
        mte=meta["trap_forms"][word].startswith("mte-")
        asm+=[".balign 16",f".global site_{i}",f"site_{i}:",f".inst 0x{word}"]
        lsfe=meta["trap_forms"][word].startswith("lsfe-")
        if lsfe: memory[word]=((int(word,16)>>5)&31,-1,"lsfe")
        zva=meta["trap_forms"][word]=="cache-zva"
        if zva: memory[word]=(0,-1,"cache-zva")
        svcr=meta["trap_forms"][word].startswith("svcr-")
        if svcr: asm.append("mrs x15,svcr")  # read actual SM/ZA immediately after the target
        if cssc or sme or mte or lsfe or zva or svcr: asm.append("brk #0")  # success witness one instruction later
        asm += [
              # Falling through a supposed trap is itself a failure. Never RET
              # through the deliberately seeded X30 or dispatch another opcode.
              "mov x0,#4","mov x8,#93","svc #0",f"start_{i}:",
              "mov x2,sp","adrp x1,initial_sp","str x2,[x1,:lo12:initial_sp]",
              "mov x0,#0xa0000000","msr nzcv,x0","mov x0,#0x400000","msr fpcr,x0",
              "mov x0,#0x8000000","msr fpsr,x0"]
        if sme:
            cap=meta["trap_forms"][word][8:]
            modevar=("mem_sme2" if cap=="sme2" else "mem_sve21" if cap=="sve2p1-or-sme2" else "have_sme")
            asm += [f"adrp x0,{modevar}",f"ldr w0,[x0,:lo12:{modevar}]",f"cbz w0,nonstr_{i}",
                    f"tbz w0,#0,normal_sve_{i}","smstart","zero {za}",f"normal_sve_{i}:"]
            asm += [f"ptrue p{p}.b" for p in range(8)]
            if word in memory and cap in ("sme2","sve2p1-or-sme2"):
                esz=(int(word,16)>>13)&3
                asm += [f".inst 0x{0x25207810|(esz<<22)|p:08x}" for p in range(8)]  # PTRUE PN8..15
            asm += [f"dup z{r}.b,#{r+1}" for r in range(32)]
            asm += [f"b regs_{i}",f"nonstr_{i}:"]
        asm += [f"movi v{r}.16b,#{0 if svcr else r+1}" for r in range(32)]
        if svcr:
            # Only prepare streaming state on a CPU that advertises it. Set
            # neutral vector inputs before entering streaming mode. Between
            # samples Linux enters the signal handler with SM=ZA=0.
            asm += ["adrp x0,have_sme","ldr w0,[x0,:lo12:have_sme]",f"cbz w0,svcr_ready_{i}",
                    "smstop","adrp x0,operand","ldr x0,[x0,:lo12:operand]",f"tbz x0,#0,svcr_za_{i}",
                    "smstart sm",f"svcr_za_{i}:",f"tbz x0,#1,svcr_ready_{i}","smstart za",f"svcr_ready_{i}:"]
        if sme: asm.append(f"regs_{i}:")
        if sme or svcr:
            asm += ["mov x0,#0xa0000000","msr nzcv,x0",
                    "mov x0,#0x400000","msr fpcr,x0","mov x0,#0x8000000","msr fpsr,x0"]
            # The state contract applies at the test site, after streaming
            # setup. Do not rely on the SM/ZA transition to preserve synthetic
            # values that were written before the mode changed.
        if lsfe:
            n=int(word,16); fpr=("h","h","s","d")[n>>30]+str((n>>16)&31)
            asm += ["adrp x0,operand",f"ldr {fpr},[x0,:lo12:operand]"]
        asm += [f"mov x{r},#{0x3100+r}" for r in range(31)]
        if cssc or mte:
            asm += ["adrp x1,operand","ldr x1,[x1,:lo12:operand]"]
        if mte: asm += ["adrp x2,operand2","ldr x2,[x2,:lo12:operand2]"]
        if word in memory:
            rn,rm,_=memory[word]
            if rm>=0 and rm!=rn: asm.append(f"mov x{rm},#0")
            carrier=rn if rn!=31 else 30
            asm += [f"adrp x{carrier},base_value",f"ldr x{carrier},[x{carrier},:lo12:base_value]"]
            if rn==31: asm += [f"mov sp,x{carrier}",f"mov x{carrier},#{0 if rm==carrier else 0x3100+carrier}"]
        asm += [f"b site_{i}"]
    for name,prefix in (("starts","start"),("sites","site")):
        asm+=[".section .rodata",".balign 8",f".global {name}",name+":"]
        asm += [f".quad {prefix}_{i}" for i in range(len(entries))]
    asm+=[".balign 4",".global operations","operations:"]
    for _,word,_ in entries:
        n=int(word,16); f=meta["trap_forms"][word]
        code=(((n>>10)&63) | (((n>>31)&1)<<8)) if f.startswith("cssc-") else (
            0x400+sme_bits[f.removeprefix("sme-ref-")] if f.startswith("sme-ref-") else 0)
        if f=="cache-zva": code=0x500
        if f.startswith("svcr-"): code=0x600+((n>>9)&3)+4*((n>>8)&1)
        if f.startswith("lsfe-"): code = 0x80000000 | ((n>>30)<<15) | (((n>>12)&7)<<12) | (((n>>16)&31)<<5) | (n&31)
        if f.startswith("mte-"): code=0x300+("mte-subp","mte-subps","mte-irg","mte-gmi").index(f)
        asm.append(f".word {code}")
    for label,field in (("base_regs",0),("index_regs",1)):
        asm+=[".balign 1",f".global {label}",label+":"]
        for _,w,_ in entries: asm.append(f".byte {memory.get(w,(-1,-1,None))[field]&255}")
    asm+=[".global address_shifts","address_shifts:"]
    for _,w,_ in entries:
        n=int(w,16);hi=n>>24
        shift=((((n>>22)&3)+int(hi==0xe1)) if hi>=0xe0 else ((n>>13)&3)) if w in memory else 0
        asm.append(f".byte {shift}")
    asm+=[".balign 4",".global case_count","case_count:",f".word {len(entries)}",'.section .note.GNU-stack,"",%progbits']
    source=out/"traps.S"; source.write_text("\n".join(asm)+"\n")
    subprocess.run(["cc","-O2","-static","-no-pie","-o",str(elf),str(HERE/"trap-frame.c"),str(source)],check=True)
    symbols=subprocess.check_output(["nm","-n",elf],text=True)
    sites={int(i):int(pc,16) for pc,i in re.findall(r"^([0-9a-f]+) T site_(\d+)$",symbols,re.M)}
    if len(sites)!=len(entries): raise ValueError("missing trap sites")
    meta["chunks"]=[{"elf":elf.name,"stack":0,"entries":[
        {"key":k,"word":w,"index":i,"pc":sites[i],"hot_pc":sites[i],"end_pc":sites[i]+4,
         "asm":f".inst 0x{w}","form":meta["trap_forms"][w],"original":w in meta["trap_original"]}
        for i,(k,w,_) in enumerate(entries)]}]
    del meta["trap_forms"],meta["trap_original"]
    (out/"manifest.json").write_text(json.dumps(meta,indent=2))

def mte_result(row,line,mode,folder,key,native,digitalis):
    parts=line.split()
    if len(parts)!=7 or parts[0] not in ("hwcap=0","hwcap=1") or parts[1] not in ("cpuinfo=-1","cpuinfo=0","cpuinfo=1") or parts[-1] not in ("runs=0","runs=1"):
        raise ValueError("invalid MTE frame: "+line)
    runs=parts[-1]=="runs=1"
    row.update(hwcap_claim=parts[0][6:],cpuinfo_claim=parts[1][8:],feature_name="mte")
    if not runs and (parts[0]=="hwcap=1" or parts[1]=="cpuinfo=1"):
        row["advertised_missing"]=True
        raise ValueError("advertised MTE operation faulted: "+line)
    vals=[]
    op=row["form"][4:]
    for i,base in enumerate((0x4200,0x4204,0x41fc,0x4210)):
        v=(base-0x4200)&((1<<64)-1) if op in ("subp","subps") else base if op=="irg" else 0x42|(1<<(1+3*i))
        flags=0xa0000000
        if runs and op=="subps":flags=((v>>63)<<31)|(int(v==0)<<30)|(int(base>=0x4200)<<29)
        if not runs:v=0x3100
        want=f"{v:016x}:{flags:08x}:1"
        if parts[2+i]!=want:raise ValueError(f"{op} case {i}: expected {want}, got {parts[2+i]}")
        vals.append(want)
    p=folder/(key+".json"); source="native"
    if mode=="qemu":
        prior=native.get(key,{})
        if not runs or prior.get("status") not in ("passed","native-unsupported"):
            raise ValueError("no independent MTE reference")
        if prior["status"]=="passed" and vals!=prior.get("mte_values"): raise ValueError("native/QEMU disagreement")
        source="qemu" if prior["status"]=="native-unsupported" else "native+qemu"
        p.write_text(json.dumps({"values":vals,"source":source}))
    elif digitalis:
        rr=json.loads(p.read_text());source=rr["source"]
        if runs and vals!=rr["values"]:raise ValueError("guest MTE values differ")
    row.update(status="passed" if runs else "undefined-confirmed" if digitalis else "native-unsupported",
               source=source,reference_supported=digitalis and not runs,mte_values=vals,
               hwcap_mte=parts[0],cpuinfo_mte=parts[1],case_count=4)

def known_mte_result(row,line,folder,key,record):
    # A listed translation error: both references must still give the listed
    # values, and only the complete listed guest frame is accepted. A corrected,
    # partly corrected or differently wrong result is red.
    reference=json.loads((folder/(key+".json")).read_text())
    if reference.get("source")!="native+qemu" or reference.get("values")!=record["reference_values"]:
        raise ValueError("listed MTE error lost its two agreeing references")
    row.update(source=reference["source"],case_count=4)
    if row["frame"]==record["actual_frame"]:
        row["status"]="known-failure"
        return
    if line.split()[2:-1]==record["reference_values"]:
        row["status"]="unexpected-pass"
    raise ValueError(f"{row['status']}: listed MTE error frame changed: {row['frame']}")

def svcr_result(row,line,mode,folder,key,native,digitalis):
    # QEMU trans_MSR_i_SVCR, LLVM MC AArch64/SME/{smstart,smstop}.s:
    # 447f stops ZA only, 467f stops both, 477f starts both.
    fields=line.split()
    if len(fields)!=7 or fields[0] not in ("hwcap=0","hwcap=1") or fields[1] not in ("cpuinfo=-1","cpuinfo=0","cpuinfo=1") or fields[-1] not in ("runs=0","runs=1"):
        raise ValueError("invalid SVCR observations: "+line)
    hw,cpu=int(fields[0][6:]),int(fields[1][8:]); runs=fields[-1]=="runs=1"
    row.update(feature_name="sme",hwcap_claim=hw,cpuinfo_claim=cpu)
    if not runs and (hw or cpu==1):
        row["advertised_missing"]=True;raise ValueError("advertised SME state transition did not run")
    mask=2 if key=="d503447f" else 3; setting=key=="d503477f"
    for i,field in enumerate(fields[2:-1]):
        expected=((i&~mask)|(mask if setting else 0)) if runs else 0x310f
        fpsr=0x0800009f if runs and ((expected^i)&1) else 0x08000000
        expected_field=f"{i}:{expected:016x}:{fpsr:08x}:1:1"
        if field!=expected_field:
            raise ValueError(f"SVCR state or frame mismatch: {field}, expected {expected_field}")
    p=folder/(key+".json"); source="native"
    if mode=="qemu":
        prior=native.get(key,{})
        if not runs or prior.get("status") not in ("passed","native-unsupported"):
            raise ValueError("no independent SVCR execution")
        source="qemu" if prior["status"]=="native-unsupported" else "native+qemu"
        p.write_text(json.dumps({"executes":True,"source":source,"values":fields[2:-1]}))
    elif digitalis:
        rr=json.loads(p.read_text());source=rr["source"]
        if runs and rr["values"]!=fields[2:-1]:raise ValueError("guest SVCR transition differs from independent result")
    row.update(status="passed" if runs else "undefined-confirmed" if digitalis else "native-unsupported",
               source=source,reference_supported=digitalis and not runs,case_count=4,values=fields[2:-1])

def zva_result(row,line,mode,folder,key,native,digitalis):
    # DCZID_EL0 is model-dependent. Both the line size and the DZP contract
    # are checked in-process; don't demand the host and guest use equal sizes.
    m=re.fullmatch(r"dcz-bs=(\d+) dzp=([01]) runs=([01]) signo=(\d+) code=(-?\d+) pc=1 addr=1 preserved=1 exact-bytes=(\d+)",line)
    if not m: raise ValueError("invalid DC ZVA frame, changed canary or stale bytes: "+line)
    bs,prohibited,runs,signo,code,size=map(int,m.groups())
    if not 0<=bs<=15 or runs==prohibited or code!=1 or signo!=(signal.SIGTRAP if runs else signal.SIGILL) or size!=(4<<bs if runs else 0):
        raise ValueError("DC ZVA disagrees with this process's DCZID or signal ABI: "+line)
    p=folder/(key+".json")
    if mode=="qemu":
        if native.get(key,{}).get("status") not in ("passed","native-unsupported"):
            raise ValueError("missing native DC ZVA relative invariant")
        p.write_text(json.dumps({"contract":"complete-private-block-and-both-sentinels","reference_runs":bool(runs or native[key]["status"]=="passed")}))
    if digitalis:
        r=json.loads(p.read_text())
        if r.get("contract")!="complete-private-block-and-both-sentinels": raise ValueError("missing verified DC ZVA contract")
        row["reference_supported"]=r["reference_runs"] and not runs
    row.update(status="passed" if runs else "undefined-confirmed" if digitalis else "native-unsupported",
               source="native" if mode=="native" else "native+qemu/model-relative",dcz_bytes=4<<bs,dcz_prohibited=prohibited)

def lsfe_result(row,line,mode,folder,key,native,digitalis):
    import struct
    m=re.fullmatch(r"hwcap=([01]) cpuinfo=(-1|0|1) ([0-9a-f]{16}):([0-9a-f]{16}):1:1 ([0-9a-f]{16}):([0-9a-f]{16}):1:1 runs=([01])",line)
    if not m: raise ValueError("invalid scalar atomic result, precise frame or memory guard: "+line)
    hw,cpu=int(m[1]),int(m[2]); runs=m[7]=="1"
    row.update(hwcap_claim=hw,cpuinfo_claim=cpu,feature_name="lsfe")
    if not runs and (hw or cpu==1):
        row["advertised_missing"]=True; raise ValueError("advertised LSFE operation faulted")
    n=int(row["word"],16); width=n>>30; src=(n>>16)&31; dst=n&31; sz=(2,2,4,8)[width]
    def fp(v):
        data=struct.pack(("<f","<e","<f","<d")[width],float(v))
        return int.from_bytes(data[2:] if width==0 else data,"little")
    mnemonic=row["form"]
    for ix,(old,operand) in enumerate(((1,2),(2,1))):
        result=old+operand if "add" in mnemonic else max(old,operand) if "max" in mnemonic else min(old,operand)
        dest=fp(old) if runs else fp(operand) if dst==src else int.from_bytes(bytes([dst+1])*sz,"little")
        if (int(m[3+2*ix],16),int(m[4+2*ix],16))!=(fp(result) if runs else fp(old),dest):
            raise ValueError(f"{mnemonic}: memory or old scalar differs at pair {ix}: {line}")
    src="native"; p=folder/(key+".json"); ref_supported=False
    if mode=="qemu":
        prior=native.get(key,{})
        if prior.get("status") not in ("passed","native-unsupported"): raise ValueError("missing native LSFE result")
        prior_runs=prior["status"]=="passed"
        src="native+qemu" if prior_runs and runs else "native" if prior_runs else "qemu" if runs else "native+qemu-undefined"
        p.write_text(json.dumps({"source":src,"executes":bool(prior_runs or runs)}))
    if digitalis:
        rr=json.loads(p.read_text());src=rr["source"];ref_supported=rr["executes"] and not runs
    row.update(status="passed" if runs else "undefined-confirmed" if digitalis else "native-unsupported" if mode=="native" else "reference-unsupported",
               source=src,reference_supported=ref_supported,case_count=2)

def sme_result(row,line,mode,folder,key,native,digitalis):
    # This tests the absence of the exact feature, not the numerical ZA result
    # of a supported implementation. A newly executing Digitalis word is red
    # until its owning lane supplies a full numerical test.
    m=re.fullmatch(r"hwcap=([01]) cpuinfo=(-1|0|1) runs=([01]) illegal=([01]) code=1 addr=1 state=1 base=([01])",line)
    if not m: raise ValueError("unexpected SME trap site, code, ucontext or address: "+line)
    hw,cpu,runs,ill,base=map(int,m.groups())
    row.update(hwcap_claim=hw,cpuinfo_claim=cpu,feature_name=row["form"][8:])
    if runs==ill: raise ValueError("inconsistent SME execution witness: "+line)
    if (hw or cpu==1) and not runs:
        row["advertised_missing"]=True
        raise ValueError("advertised SME operation did not execute: "+line)
    if runs and not base: raise ValueError("operation ran without streaming state preparation: "+line)
    p=folder/(key+".json")
    source="native"
    if mode=="qemu":
        optional=row["form"] in ("sme-ref-sme_stmop","sme-ref-sme_stmop_f8f32","sme-ref-sme_stmop_b16b16")
        if not runs and not optional: raise ValueError("pinned max-QEMU failed to execute the allocated SME operation")
        prior=native.get(key,{})
        if prior.get("status") not in ("passed","native-unsupported"):
            raise ValueError("no independent native receipt")
        native_ran=prior["status"]=="passed"
        source=("native+qemu" if runs and native_ran else "qemu" if runs else "native" if native_ran else "native+qemu-undefined")
        p.write_text(json.dumps({"source":source,"executes":bool(runs or native_ran)}))
    reference_supported=False
    if digitalis:
        reference=json.loads(p.read_text());source=reference["source"];reference_supported=reference["executes"]
        if runs: raise ValueError("guest executes a formerly undefined word; dedicated ZA numerical/tier oracle required")
    row.update(status="undefined-confirmed" if digitalis else "passed" if runs else "native-unsupported" if mode=="native" else "reference-unsupported",
               source=source,reference_supported=reference_supported,hwcap_feature=hw,cpuinfo_feature=cpu)

def cssc_result(row,line,mode,folder,key,native,digitalis):
    # A Digitalis process may expose host-x86 /proc/cpuinfo. Absent ARM
    # Features is unknown (-1), never fabricate a feature bit from host flags.
    parts=line.split()
    if len(parts)!=12 or not re.fullmatch(r"hwcap=[01]",parts[0]) or not re.fullmatch(r"cpuinfo=(-1|0|1)",parts[1]) or parts[-1] not in ("runs=0","runs=1"):
        raise ValueError(f"invalid CSSC frame: {line}")
    hw=int(parts[0][6:]); cpu=int(parts[1][8:]); runs=parts[-1]=="runs=1"
    row.update(hwcap_claim=hw,cpuinfo_claim=cpu,feature_name="cssc")
    if not runs and (hw==1 or cpu==1):
        row["advertised_missing"]=True
        raise ValueError(f"process advertises CSSC but {key} raised SIGILL at its own PC")
    n=int(row["word"],16); width=64 if n>>31 else 32; mask=(1<<width)-1
    inputs=(0,1,16,2**64-1,2**31,2**63,2**64-4,0xaaaaaaaa55555555,0x0123456789abcdef)
    results=[]
    for field,src in zip(parts[2:-1],inputs,strict=True):
        m=re.fullmatch(r"([0-9a-f]{16}):([0-9a-f]{16}):([0-9a-f]{16}):1:1",field)
        if not m or int(m[1],16)!=src: raise ValueError(f"incorrect input, signal PC, fault metadata or saved registers: {field}")
        op=row["form"]; v=src&mask
        want=((v&-v).bit_length()-1 if v else width) if op=="cssc-ctz" else v.bit_count() if op=="cssc-cnt" else (-v)&mask if v>>(width-1) else v
        if not runs: want=0x3100
        if int(m[2],16)!=want or int(m[3],16)!=want: raise ValueError(f"expected {want:016x}, observed {field}")
        results.append(m[3])
    ref=folder/(key+".json")
    source="native"
    if mode=="qemu":
        if not runs: raise ValueError("the pinned max-CPU reference did not execute a CSSC operation")
        nr=native.get(key,{})
        if nr.get("status")=="passed":
            if nr.get("cssc_values")!=results: raise ValueError("native/QEMU CSSC value difference")
            source="native+qemu"
        elif nr.get("status")=="native-unsupported": source="qemu"
        else: raise ValueError("missing trustworthy native result")
        ref.write_text(json.dumps({"values":results,"source":source}))
    elif digitalis:
        rr=json.loads(ref.read_text()); source=rr["source"]
        if runs and rr["values"]!=results: raise ValueError("CSSC result differs from the independent reference")
    row.update(status="passed" if runs else "undefined-confirmed" if digitalis else "native-unsupported",
               source=source,reference_supported=digitalis and not runs,cssc_values=results,
               case_count=len(inputs),hwcap_cssc=hw,cpuinfo_cssc=cpu)

def run(args,meta,receipts,caps=None):
    import check, oracle
    mode=args.mode; digitalis=mode in oracle.MODES
    answer_dir=args.reference/"answers"; answer_dir.mkdir(exist_ok=True)
    native_file=args.reference/"native.json"
    native=json.loads(native_file.read_text())["rows"] if mode=="qemu" else {}
    optional_frames=check.a7_optional_frames()
    known=check.load_known() if digitalis else {}
    # A QEMU-only positive reference proves missing guest support, not a
    # two-reference implementation defect. Keep its exact frame as independent
    # reproducibility evidence, outside the two-reference discrepancy list.
    provisional={(r["key"],r["mode"]):r for r in check.table_records({
        "table":"a7-known-sme-frames.tsv","count":1164,"modes":list(oracle.MODES),
        "reason":"QEMU-only support; conditional guest signal ABI still pending"})} if digitalis else {}
    import sigill_protocol
    reviewed=sigill_protocol.read_known(HERE/"known-sigill.txt") if digitalis else {}
    rows={}; started=time.monotonic()
    for chunk in meta["chunks"]:
        exe=(args.reference/chunk["elf"]).resolve()
        cmd=[str(exe)] if mode=="native" else ["qemu-aarch64","-cpu","max",str(exe)] if mode=="qemu" else [
            "bash",str(HERE/"run-guest.sh"),mode,str(args.root.resolve()),str(exe)]
        for entry in chunk["entries"]:
            k=entry["key"]
            if args.only and args.only!=k: continue
            defined,lite,heavy=receipts[entry["word"]]
            tier=("heavy" if mode=="two-gear" and defined and heavy else "lite"
                  if mode in oracle.MODES[1:] and defined and lite else "interpreter" if defined else "undefined")
            row={**entry,"case_count":1,"heavy_only":defined and heavy and not lite,"expected_tier":tier,"status":"failed"}
            rows[k]=row
            worker=None
            try:
                # A warm loop is necessary only if the tier table permits a
                # translation. The C program checks every fault during warm-up.
                warm=oracle.WARM_COUNT if tier=="heavy" else 1 if tier=="lite" else 0
                profile=tier in ("heavy","lite")
                worker=check.Worker(cmd+[str(entry["index"]),str(warm)],profile)
                worker.elf=exe.name
                if check.strict_read(worker.proc.stdout.fileno(),1,30)!=b"W":
                    raise check.ProbeError("no per-site warm acknowledgement")
                wanted=("heavy",) if tier=="heavy" else ("lite","lite_range")
                if profile:
                    row["heavy_before" if tier=="heavy" else "lite_before"]=worker.require(entry["pc"],wanted)
                check.strict_write(worker.proc.stdin.fileno(),b"g")
                # stdout is one bounded, length-prefixed ASCII frame; the
                # program stays alive until after the post-measurement tier read.
                size=int.from_bytes(check.strict_read(worker.proc.stdout.fileno(),4,10),"little")
                if not 0<size<=2048: raise check.ProbeError("invalid signal record length")
                line=check.strict_read(worker.proc.stdout.fileno(),size,10).decode("ascii").strip()
                row["frame"]=line
                if " | " in line:
                    line,diag=line.split(" | ",1)
                    m=re.fullmatch(r"observed-signo=(\d+) observed-code=(-?\d+) pc-offset=(-?\d+) addr-matches-pc=([01])",diag)
                    if not m: raise ValueError("malformed normalized signal diagnosis")
                    row["last_signal"]=dict(zip(("signo","si_code","pc_offset","address_matches_pc"),map(int,m.groups()),strict=True))
                    observed_optional(row,line)
                    if digitalis and row.get("observed_undefined_at_site"):
                        ref=answer_dir/(k+".json")
                        if ref.is_file():
                            r=json.loads(ref.read_text())
                            # CSSC/MTE value tables are written only after a real
                            # positive QEMU result; SME/LSFE explicitly say whether
                            # an independent target executed or both also faulted.
                            ran=r.get("executes",r.get("reference_runs",bool(r.get("values"))))
                            if ran:
                                row["observed_positive_reference"]=r.get("source","independent")
                                if sigill_protocol.verdict(reviewed,k,mode,row["observed_positive_reference"])=="failed":
                                    raise ValueError("unregistered actual SIGILL at the target after a positive independent reference")
                if profile: row["tier_after"]=worker.require(entry["pc"],wanted)
                if digitalis and row.get("last_signal",{}).get("signo")==signal.SIGILL and row["last_signal"]["pc_offset"]==0:
                    row.update(guest_fault_pc=entry["pc"],guest_fault_stage="formal")
                if k in optional_frames:
                    kind,arm_frame,qemu_frame,guest_frame=optional_frames[k]
                    proof=answer_dir/(k+".optional-refs.json")
                    old_frame=row["frame"]
                    if entry["form"].startswith(("cssc-","lsfe-")):
                        # Keep the newer, more detailed fixture. Require intact
                        # state AND the exact per-input code before comparing its
                        # old-wire representation to the saved historical frames.
                        code=row["last_signal"]["si_code"]
                        parts=line.split()
                        if len(parts[2:-1])!=(9 if entry["form"].startswith("cssc-") else 2):
                            raise ValueError("partial optional input frame")
                        for i in range(2,len(parts)-1):
                            prefix,state,part_code=parts[i].rsplit(":",2)
                            if state!="1" or int(part_code)!=code: raise ValueError("optional per-input state or signal changed")
                            parts[i]=prefix+":"+str(int(code==1))
                        old_frame=" ".join(parts)+" | "+diag
                    row["archived_frame"]=old_frame
                    if mode=="native":
                        if old_frame!=arm_frame: raise ValueError("native optional frame changed")
                    elif mode=="qemu":
                        if old_frame!=qemu_frame or native.get(k,{}).get("archived_frame")!=arm_frame:
                            raise ValueError("independent optional reference frames changed")
                        proof.write_text(json.dumps([arm_frame,qemu_frame]))
                    elif digitalis:
                        if json.loads(proof.read_text())!=[arm_frame,qemu_frame]:
                            raise ValueError("both original independently measured frames are required")
                        if old_frame!=guest_frame:
                            raise ValueError("guest optional frame changed (including unexpected recovery)")
                        if kind=="dual":
                            if known.get((k,mode,0),{}).get("kind")!="a7-optional":
                                raise ValueError("missing dual-reference known discrepancy")
                            row.update(status="known-failure",expected_frame=arm_frame,source="native+qemu-undefined")
                        else:
                            if row.get("observed_positive_reference")!="qemu" or row.get("guest_fault_pc")!=entry["pc"]:
                                raise ValueError("missing positive QEMU and exact guest SIGILL site")
                            row.update(status="undefined-confirmed",frame_review_pending=True,source="qemu",reference_supported=True)
                        continue
                if entry["form"].startswith("svcr-"):
                    svcr_result(row,line,mode,answer_dir,k,native,digitalis)
                    continue
                if entry["form"]=="cache-zva":
                    zva_result(row,line,mode,answer_dir,k,native,digitalis)
                    continue
                if entry["form"].startswith("lsfe-"):
                    lsfe_result(row,line,mode,answer_dir,k,native,digitalis)
                    continue
                if entry["form"].startswith("mte-"):
                    record=known.get((k,mode,0))
                    if record and record.get("kind")=="mte-frame":
                        known_mte_result(row,line,answer_dir,k,record)
                    else:
                        mte_result(row,line,mode,answer_dir,k,native,digitalis)
                    continue
                if entry["form"].startswith("sme-ref-"):
                    record=provisional.get((k,mode))
                    if digitalis and record:
                        # Independent proof of reference execution and an actual
                        # guest signal at this precise instruction remain mandatory.
                        if (row.get("observed_positive_reference")!=record["reference_source"]
                                or row.get("guest_fault_pc")!=entry["pc"]):
                            raise ValueError("SME frame lost its positive reference or exact guest fault site")
                        verdict=check.judge_frame(row["frame"],record["expected_frame"],record)
                        if verdict!="known-failure":
                            raise ValueError(f"{verdict}: the recorded SME absence frame changed")
                        row.update(status="undefined-confirmed",expected_frame=record["expected_frame"],
                                   frame_review_pending=True,source=record["reference_source"],reference_supported=True)
                        continue
                    sme_result(row,line,mode,answer_dir,k,native,digitalis)
                    continue
                if entry["form"].startswith("cssc-"):
                    cssc_result(row,line,mode,answer_dir,k,native,digitalis)
                    continue
                sig=signal.SIGTRAP if entry["form"]=="brk" else signal.SIGILL
                expected=check.fixed_frame(int(sig),1)
                record=known.get((k,mode,0))
                verdict=check.judge_frame(line,expected,record)
                if verdict in ("failed","unexpected-pass"):
                    row["status"]=verdict
                    raise check.ProbeError(f"{verdict}: expected {expected}; actual {line}")
                ref=answer_dir/(k+".json")
                if mode=="qemu":
                    if native.get(k,{}).get("frame")!=line: raise check.ProbeError("native/QEMU signal frame differs")
                    ref.write_text(json.dumps({"frame":line,"source":"native+qemu"}))
                if digitalis and json.loads(ref.read_text())["frame"]!=expected:
                    raise check.ProbeError("missing exact independently verified expected signal frame")
                if args.negative=="wrong-value":
                    # Corrupt PC alone even when this particular site has an
                    # independently reproduced, narrowly recorded si_code error.
                    mutated=line.replace("pc=1","pc=0")
                    if check.judge_frame(mutated,expected,record)=="failed":
                        print("negative control: wrong trap PC rejected",file=__import__("sys").stderr)
                        raise SystemExit(1)
                    raise check.ProbeError("corrupted trap PC was accepted")
                row["source"]=("native+qemu-undefined" if sig==signal.SIGILL else "native+qemu") if mode!="native" else "native"
                row["status"]=verdict if verdict=="known-failure" else "undefined-confirmed" if sig==signal.SIGILL else "passed"
                if verdict=="known-failure": row["expected_frame"]=expected
                row["reference_supported"]=False  # independent references faulted, too
            except (check.ProbeError,OSError,ValueError) as err:
                row["error"]=str(err);print(k,row["error"],flush=True)
            finally:
                if worker: worker.stop()
    if not rows: raise ValueError("no trap results")
    args.results.write_text(json.dumps({"mode":mode,"category":CATEGORY,"seed":meta["seed"],"elapsed":time.monotonic()-started,"guest_caps":caps,"rows":rows},indent=2))
    if args.negative or any(r["status"] in ("failed","unexpected-pass") for r in rows.values()): raise SystemExit(1)
