# SPDX-License-Identifier: Apache-2.0
"""Independent application-level and register-invariant probes, on hosted CI."""
import argparse
import json
from pathlib import Path
import subprocess
import sys
import time

HERE = Path(__file__).resolve().parent
PROGRAMS = {"crypto-aes-poly":("algorithm-kat",), "sys-state-hints":("el0-properties",)}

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
                if name=="algorithm-kat": cmd+=["-lcrypto","-ldl","-pthread"]
                subprocess.run(cmd,check=True)
            prefix=[] if a.mode=="native" else ["qemu-aarch64","-cpu","max"] if a.mode=="qemu" else [
                   "bash",str(HERE/"run-guest.sh"),a.mode,str(a.root.resolve())]
            t=time.monotonic()
            run=subprocess.run(prefix+[str(exe)],text=True,stdout=subprocess.PIPE,stderr=subprocess.STDOUT,timeout=60)
            out[name]={"mode":a.mode,"exit":run.returncode,"seconds":time.monotonic()-t,"output":run.stdout}
            print(run.stdout,flush=True)
        except (OSError,subprocess.SubprocessError) as exc:
            out[name]={"mode":a.mode,"error":str(exc)}
    a.output.write_text(json.dumps(out,indent=2)+"\n")
    return int(any(x.get("exit")!=0 for x in out.values()))
if __name__=="__main__":
    sys.exit(main())
