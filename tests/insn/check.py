# SPDX-License-Identifier: Apache-2.0
"""Compare Digitalis to independently generated native answers and QEMU's max CPU."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import re
import select
import subprocess
import sys
import time

sys.path.insert(0,str(Path(__file__).resolve().parent))
import oracle


def heavy(command, sym):
    env = dict(os.environ, BERBERIS_PROFILING="1")
    proc = subprocess.Popen([*command,"warm"],env=env,stdin=subprocess.PIPE,stdout=subprocess.PIPE)
    path = Path(f"/data/local/tmp/perf-{proc.pid}.map")
    try:
        if not select.select([proc.stdout],[],[],60)[0] or proc.stdout.read(1) != b"W":
            raise RuntimeError("two-gear warmup failed or timed out")
        until = time.monotonic()+10
        entry = None
        while time.monotonic() < until:
            if path.exists():
                # Upstream creates its map S_IWUSR (0200); this process owns it.
                path.chmod(0o600)
                lines = path.read_text(errors="replace").splitlines()
                for line in lines:
                    match = re.search(r"heavy_0x([0-9a-f]+)\+(\d+)$",line)
                    if match:
                        start, size = int(match[1],16), int(match[2])
                        if start <= sym < start+size:
                            entry = line
                            break
            if entry:
                break
            time.sleep(0.1)
        if not entry:
            raise RuntimeError(f"no installed heavy region covering guest test instruction 0x{sym:x}")
        out, _ = proc.communicate(input=b"K",timeout=30)
        if proc.returncode:
            raise subprocess.CalledProcessError(proc.returncode,command)
        return out, entry
    finally:
        if proc.poll() is None:
            proc.kill()
            proc.wait()


def known(path):
    results={}
    for line in path.read_text().splitlines():
        if line.strip() and not line.startswith("#"):
            key, mode, digest, reason = line.split(maxsplit=3)
            if not re.fullmatch(r"[a-f\d]{8}",key) or mode not in oracle.MODES or not re.fullmatch(r"[a-f\d]{64}",digest):
                raise ValueError(f"invalid known failure record {key}, {mode}")
            if (key,mode) in results:
                raise ValueError(f"duplicate known failure {key}, {mode}")
            results[key,mode]=(digest,reason)
    return results


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--reference",type=Path,required=True)
    parser.add_argument("--root",type=Path,required=True)
    parser.add_argument("--mode",choices=oracle.MODES,required=True)
    parser.add_argument("--results",type=Path,required=True)
    parser.add_argument("--corrupt-expected",action="store_true",
                        help="negative control: flip the expected X0 low bit in the first case")
    args = parser.parse_args()
    meta = json.loads((args.reference/"manifest.json").read_text())
    failures=known(oracle.HERE.parent/"known-failures.txt")
    rows={}
    error=False
    for word in meta["words"]:
        elf=(args.reference/word).resolve()
        expected=elf.with_suffix(".ref").read_bytes()
        if not expected or len(expected)!=meta["rows"]*oracle.RECORD:
            raise ValueError(f"missing/truncated native data for {word}")
        info=json.loads(elf.with_suffix(".json").read_text())
        qemu=subprocess.check_output(["qemu-aarch64","-cpu","max",elf],timeout=30)
        oracle.compare(qemu,expected,word,info,"QEMU",meta["seed"])
        cmd=["bash",str(oracle.HERE/"run-guest.sh"),args.mode,args.root,elf]
        if args.mode=="two-gear":
            raw,evidence=heavy(cmd,info["pc"])
        else:
            raw=subprocess.check_output(cmd,timeout=30)
            evidence=None
        if args.corrupt_expected:
            clone=bytearray(expected)
            clone[0]^=1
            oracle.compare(raw,expected,word,info,args.mode,meta["seed"])
            try:
                oracle.compare(raw,bytes(clone),word,info,args.mode,meta["seed"])
            except ValueError as exc:
                print(f"deliberately flipped X0: {exc}",file=sys.stderr)
                raise SystemExit(1)
            raise RuntimeError("negative control unexpectedly passed")
        key=(word,args.mode)
        status="passed"
        try:
            oracle.compare(raw,expected,word,info,args.mode,meta["seed"])
        except ValueError as exc:
            print(exc,file=sys.stderr)
            # Never exempt a crash, truncated output, or a different mismatch.
            digest=hashlib.sha256(raw).hexdigest()
            if key not in failures or len(raw)!=len(expected) or failures[key][0]!=digest:
                status="failed"
                error=True
            else:
                status="known-failure"
            print(f"observed output sha256={digest}",file=sys.stderr)
        else:
            if key in failures:
                status="unexpected-pass"
                error=True
        rows[word]={"status":status,"cases":meta["rows"],"asm":info["asm"],"heavy":evidence}
    if {key for key,mode in failures if mode==args.mode} - rows.keys():
        raise ValueError("known failure missing from executable test selection")
    args.results.write_text(json.dumps({"mode":args.mode,"seed":meta["seed"],"rows":rows},indent=2))
    if error:
        raise SystemExit(1)


if __name__=="__main__":
    main()
