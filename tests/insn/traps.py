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

def build(args,entries,meta):
    out=args.output
    elf=out/"trap-probe"
    asm=[".text"]
    for i,(_,word,_) in enumerate(entries):
        asm+=[".balign 16",f".global site_{i}",f"site_{i}:",f".inst 0x{word}",
              # Falling through a supposed trap is itself a failure. Never RET
              # through the deliberately seeded X30 or dispatch another opcode.
              "mov x0,#4","mov x8,#93","svc #0",f"start_{i}:",
              "mov x2,sp","adrp x1,initial_sp","str x2,[x1,:lo12:initial_sp]",
              "mov x0,#0xa0000000","msr nzcv,x0","mov x0,#0x400000","msr fpcr,x0",
              "mov x0,#0x8000000","msr fpsr,x0"]
        asm += [f"movi v{r}.16b,#{r+1}" for r in range(32)]
        asm += [f"mov x{r},#{0x3100+r}" for r in range(31)]
        asm += [f"b site_{i}"]
    for name,prefix in (("starts","start"),("sites","site")):
        asm+=[".section .rodata",".balign 8",f".global {name}",name+":"]
        asm += [f".quad {prefix}_{i}" for i in range(len(entries))]
    asm+=[".global case_count","case_count:",f".word {len(entries)}",'.section .note.GNU-stack,"",%progbits']
    source=out/"traps.S"; source.write_text("\n".join(asm)+"\n")
    subprocess.run(["cc","-O2","-static","-no-pie","-o",str(elf),str(HERE/"trap-frame.c"),str(source)],check=True)
    symbols=subprocess.check_output(["nm","-n",elf],text=True)
    sites={int(i):int(pc,16) for pc,i in re.findall(r"^([0-9a-f]+) T site_(\d+)$",symbols,re.M)}
    if len(sites)!=len(entries): raise ValueError("missing trap sites")
    meta["chunks"]=[{"elf":elf.name,"stack":0,"entries":[
        {"key":k,"word":w,"index":i,"pc":sites[i],"hot_pc":sites[i],"end_pc":sites[i]+4,
         "asm":f".inst 0x{w}","form":meta["trap_forms"][w],"original":True}
        for i,(k,w,_) in enumerate(entries)]}]
    del meta["trap_forms"]
    (out/"manifest.json").write_text(json.dumps(meta,indent=2))

def run(args,meta,receipts):
    import check, oracle
    mode=args.mode; digitalis=mode in oracle.MODES
    answer_dir=args.reference/"answers"; answer_dir.mkdir(exist_ok=True)
    native_file=args.reference/"native.json"
    native=json.loads(native_file.read_text())["rows"] if mode=="qemu" else {}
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
                if profile: row["tier_after"]=worker.require(entry["pc"],wanted)
                sig=signal.SIGTRAP if entry["form"]=="brk" else signal.SIGILL
                expected=f"signo={int(sig)} code=1 pc=1 address=1 sp=1 nzcv=a0000000 fpsimd=1 fpcr=400000 fpsr=8000000 registers=exact"
                if args.negative=="wrong-value":
                    if line!=expected: raise check.ProbeError("negative precondition failed")
                    mutated=expected.replace("pc=1","pc=0")
                    if line!=mutated:
                        print("negative control: wrong trap PC rejected",file=__import__("sys").stderr)
                        raise SystemExit(1)
                    raise check.ProbeError("corrupted trap PC was accepted")
                if line!=expected: raise check.ProbeError("wrong signal frame: expected "+expected)
                ref=answer_dir/(k+".json")
                if mode=="qemu":
                    if native.get(k,{}).get("frame")!=line: raise check.ProbeError("native/QEMU signal frame differs")
                    ref.write_text(json.dumps({"frame":line,"source":"native+qemu"}))
                if digitalis and json.loads(ref.read_text())["frame"]!=line:
                    raise check.ProbeError("guest signal frame differs from reference")
                row["source"]="native+qemu" if mode!="native" else "native"
                row["status"]="undefined-confirmed" if not defined and sig==signal.SIGILL else "passed"
                row["reference_supported"]=False  # independent references faulted, too
            except (check.ProbeError,OSError,ValueError) as err:
                row["error"]=str(err);print(k,row["error"],flush=True)
            finally:
                if worker: worker.stop()
    if not rows: raise ValueError("no trap results")
    args.results.write_text(json.dumps({"mode":mode,"category":CATEGORY,"seed":meta["seed"],"elapsed":time.monotonic()-started,"rows":rows},indent=2))
    if args.negative or any(r["status"]=="failed" for r in rows.values()): raise SystemExit(1)
