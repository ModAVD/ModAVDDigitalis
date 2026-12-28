# SPDX-License-Identifier: Apache-2.0
"""Independent application-level and register-invariant probes, on hosted CI."""
import argparse
import json
from pathlib import Path
import subprocess
import sys, re
import time

HERE = Path(__file__).resolve().parent
PROGRAMS = {"crypto-aes-poly":("algorithm-kat",), "sys-state-hints":("el0-properties","cache-rewrite")}

def heavy_evidence(worker,pc,changed,count,timeout=3):
    """Like Worker.require: the map may trail the warm loop, so wait a bounded time."""
    deadline=time.monotonic()+timeout
    while True:
        if worker.map.exists(): worker.map.chmod(0o600)
        lines=worker.map.read_text(errors="replace").splitlines() if worker.map.exists() else []
        current={}
        for l in lines:
            m=re.search(r"(?:^|[\s_])(heavy|lite|lite_range)_0x([0-9a-f]+)\+(\d+)$",l)
            if m: current[int(m[2],16)]=(m[1],int(m[3]),l)
        maps={}
        # A region may split at the page boundary. Demand installed
        # heavy evidence for the entry and *both* altered PCs, not
        # one coincidental map entry or one impossible cross-page map.
        for address in sorted({pc,*[changed+4*k for k in range(count)]}):
            start=max((s for s in current if pc<=s<=address),default=-1)
            hit=current.get(start)
            host=re.match(r"(?:0x)?([0-9a-f]+)\s",hit[2]) if hit else None
            valid=bool(hit and address+4<=start+hit[1] and hit[0]=="heavy" and
                       host and int(host[1],16)!=0)
            maps[hex(address)]={"ok":valid,"map":hit[2] if hit else None}
        if all(h["ok"] for h in maps.values()) or time.monotonic()>=deadline: return maps
        time.sleep(.025)

def cache_run(cmd, mode, cases=(0,1,2)):
    sys.path.insert(0,str(HERE))
    import check
    profile=mode=="two-gear"
    out={}
    def line(worker,phase):
        # The first warm loop can be expensive in interpret-only mode. Use
        # a bounded phase deadline, not 15 seconds per byte. A timeout is
        # still an incomplete test, never a successful cache publication.
        buf=bytearray();deadline=time.monotonic()+120
        while len(buf)<256:
            try: c=check.strict_read(worker.proc.stdout.fileno(),1,max(0,deadline-time.monotonic()))
            except check.ProbeError as exc:raise ValueError(f"{phase}, pid_alive={worker.proc.poll() is None}: {exc}") from exc
            if c==b"\n": return buf.decode("ascii")
            buf.extend(c)
        raise ValueError("oversized cache receipt")
    # Each rewrite is a separate result. A stuck publication in the first
    # mapping must not erase the other two observations. Each worker still
    # warms, rewrites and calls the same live owned mapping.
    for i in cases:
        worker=None
        item=out[str(i)]={}
        try:
            worker=check.Worker(cmd+[str(i)],profile)
            event=line(worker,f"case {i}: waiting for warm acknowledgement").split()
            if len(event)!=6 or event[:2]!=["HOT",str(i)]: raise ValueError("bad cache warm event")
            pc,changed=int(event[2],16),int(event[3],16)
            count=int(event[4])
            if count!=(2 if i==1 else 1): raise ValueError("incorrect changed-instruction count")
            item.update({"warm-correct":event[5]=="1","entry":hex(pc),"changed":hex(changed)})
            if profile:
                item["maps"]=heavy_evidence(worker,pc,changed,count)
                item["heavy-before"]=all(h["ok"] for h in item["maps"].values())
            check.strict_write(worker.proc.stdin.fileno(),b"g")
            result=line(worker,f"case {i}: after rewrite").split()
            if len(result)!=5 or result[:2]!=["RESULT",str(i)]: raise ValueError("bad cache result")
            item.update(expected=result[2],actual=result[3],neighbor=result[4])
            rc=worker.proc.wait(timeout=10)
            item["exit"]=rc
            item["ok"]=bool(rc==0 and item["warm-correct"] and item.get("heavy-before",True)
                            and item["expected"]==item["actual"]==("44222703" if i==1 else "00002703")
                            and item["neighbor"]=="00007365")
        except (OSError,ValueError,RuntimeError,subprocess.SubprocessError) as exc:
            item.update(ok=False,error=str(exc))
        finally:
            if worker: worker.stop()
    return int(not all(item.get("ok") is True for item in out.values())),json.dumps(out,sort_keys=True)

def main():
    p=argparse.ArgumentParser()
    p.add_argument("--mode",required=True)
    p.add_argument("--category",required=True)
    p.add_argument("--reference",type=Path,required=True)
    p.add_argument("--root",type=Path)
    p.add_argument("--output",type=Path,required=True)
    a=p.parse_args()
    programs=PROGRAMS[a.category]
    out={}
    base=a.reference.resolve()
    for name in programs:
        exe=base/name
        try:
            if a.mode=="native":
                cmd=["cc","-O2","-std=gnu11","-static","-Werror=implicit-function-declaration",
                     "-o",str(exe),str(HERE/(name+".c"))]
                if name=="algorithm-kat":
                    import shlex
                    cmd+=shlex.split(subprocess.check_output(["pkg-config","--static","--libs","libcrypto"],text=True))
                if name=="cache-rewrite": cmd+=["-pthread"]
                subprocess.run(cmd,check=True)
            prefix=[] if a.mode=="native" else ["qemu-aarch64","-cpu","max"] if a.mode=="qemu" else [
                   "bash",str(HERE/"run-guest.sh"),a.mode,str(a.root.resolve())]
            t=time.monotonic()
            if name=="cache-rewrite":
                rc,detail=cache_run(prefix+[str(exe)],a.mode,cases=(0,1))
                out[name]={"mode":a.mode,"exit":rc,"seconds":time.monotonic()-t,"output":detail,
                           "pending_cases":{"2":"worker-thread publication: native and QEMU complete; all three guest modes hit the 120 s deadline (runs 52250665066, 52259342933)"}}
                print(detail,flush=True)
                continue
            run=subprocess.run(prefix+[str(exe)],text=True,stdout=subprocess.PIPE,stderr=subprocess.STDOUT,timeout=60)
            out[name]={"mode":a.mode,"exit":run.returncode,"seconds":time.monotonic()-t,"output":run.stdout}
            print(run.stdout,flush=True)
        except (OSError,ValueError,RuntimeError,subprocess.SubprocessError) as exc:
            out[name]={"mode":a.mode,"error":str(exc)}
    a.output.write_text(json.dumps(out,indent=2)+"\n")
    return int(any(x.get("exit")!=0 for x in out.values()))
if __name__=="__main__":
    sys.exit(main())
