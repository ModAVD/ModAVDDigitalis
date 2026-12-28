# SPDX-License-Identifier: Apache-2.0
"""Fast independent QEMU test of the probe protocol before the expensive component build."""
import subprocess
from pathlib import Path
import tempfile
import sys
sys.path.insert(0,str(Path(__file__).resolve().parent))
import check
import oracle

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

# CI-only terminal-diagnostic regression: do not confuse a hung runner after
# an unhandled guest signal with a protocol timeout or with an OS SIGILL exit.
# The synthetic children are ours and are always stopped by Worker.stop().
worker=check.Worker([sys.executable,"-c",
    "import sys,time; print('Undefined arm64 instruction 0x0e000020 at 0x1234',file=sys.stderr,flush=True); print('Guest signal 4 (fault_addr=0x1234, pc=0x1234) has no guest handler',file=sys.stderr,flush=True); time.sleep(60)"],
    terminal_diagnostics=True)
try:
    try:
        check.strict_read(worker.proc.stdout.fileno(),1,timeout=5,stalled=worker.check_terminal)
    except check.GuestFault as exc:
        if exc.guest_signal!=4 or exc.guest_pc!=0x1234 or worker.proc.poll() is not None:
            raise ValueError("terminal guest diagnostic was confused with host process exit")
        probe={"word":"0e000020","pc":0x1234}
        receipt=exc.evidence
        if not check.unsupported_guest_rejection(False,receipt,probe):
            raise ValueError("exact unsupported diagnostic was not recognized")
        negatives=(
            (True,receipt,probe),                         # decoder says supported
            (False,receipt,{**probe,"word":"0e000021"}), # wrong word
            (False,receipt,{**probe,"pc":0x1238}),        # wrong PC
            (False,{**receipt,"fault_addr":0x1238},probe),
            (False,{**receipt,"undefined_line":None},probe),
            (False,{**receipt,"signal_line":receipt["signal_line"].replace("fault_addr=0x1234","fault_addr=0x1238")},probe),
            (False,{**receipt,"signal":9},probe),         # host SIGKILL is not SIGILL
        )
        if any(check.unsupported_guest_rejection(*case) for case in negatives):
            raise ValueError("accepted a supported instruction or an inexact/absent guest fault")
    else:
        raise ValueError("unhandled guest signal was not detected while waiting for the result")
finally:
    worker.stop()
worker=check.Worker([sys.executable,"-c","import time; time.sleep(60)"],terminal_diagnostics=True)
try:
    try:
        check.strict_read(worker.proc.stdout.fileno(),1,timeout=.25,stalled=worker.check_terminal)
    except check.GuestFault as exc:
        raise ValueError("silent worker timeout incorrectly classified as a guest signal") from exc
    except check.ProbeError as exc:
        if str(exc)!="read timeout": raise
    else:
        raise ValueError("silent result timeout was not rejected")
finally:
    worker.stop()
print("Explicit guest fault is distinct from a silent timeout and the host return code.")
