# SPDX-License-Identifier: Apache-2.0
"""Capability receipts from the guest itself, not the x86 host runner."""
from pathlib import Path
import re
import struct
import subprocess

HEAD=struct.Struct("<8s5Q")
# Linux arch/arm64/include/uapi/asm/hwcap.h. Map only known requirements;
# unknown extension encodings retain the raw capabilities without guessing.
HWCAPS={"fp":(0,0),"asimd":(0,1),"fphp":(0,9),"asimdhp":(0,10),
        "asimdrdm":(0,12),"jscvt":(0,13),"fcma":(0,14),"asimddp":(0,20),
        "asimdfhm":(0,23),"fprcvt":(0,34),"f8mm8":(0,35),"f8mm4":(0,36),
        "frint":(1,8),"i8mm":(1,13),"bf16":(1,14),"lut":(1,49),
        "f8cvt":(1,51),"f8fma":(1,52),"f8dp4":(1,53),"f8dp2":(1,54)}


def parse(data):
    if len(data)<HEAD.size: raise ValueError("short guest capability receipt")
    magic,presence,*words=HEAD.unpack_from(data)
    if magic!=b"INSNCAP1" or presence&~15 or not presence&1:
        raise ValueError("invalid guest capability receipt")
    text=data[HEAD.size:].decode(errors="replace")
    features=next((line.split(":" ,1)[1].split() for line in text.splitlines()
                   if re.match(r"^\s*Features\s*:",line,re.I)),None)
    source="AArch64 Features" if features is not None else "no AArch64 Features line" if text else "unavailable"
    return {"presence":presence,"hwcap":words,"cpuinfo":source,"features":features}


def observe(mode,root,elf):
    cmd=["bash",str(Path(__file__).with_name("run-guest.sh")),mode,str(root.resolve()),str(elf.resolve())]
    try:
        p=subprocess.run(cmd,capture_output=True,timeout=15,check=True)
        return parse(p.stdout)
    except (OSError,ValueError,subprocess.SubprocessError) as exc:
        return {"error":str(exc)}


def required(entry):
    op=entry["asm"].split()[0].lower()
    n=int(entry["word"],16)
    # Advanced FP conversions from FEAT_FPRCVT: FCVTMU Dd,Hn (this corpus encoding).
    if n & ~0x3ff == 0x9ef50000: return ["fp","fphp","fprcvt"]
    vector=n>>24 in (0x0e,0x2e,0x4e,0x6e,0x0f,0x2f,0x4f,0x6f,0x5e,0x7e,0x5f,0x7f)
    flags={"asimd" if vector else "fp"}
    if op==".inst":
        op=entry["form"]
        if op.startswith("fmlall"): flags.add("f8fma")
        elif op.startswith("luti"): flags.add("lut")
        else: return None
    elif op.startswith("bf"): flags.add("bf16")
    elif op.startswith(("fcmla","fcadd")): flags.add("fcma")
    elif op in ("sudot","usdot","smmla","ummla","usmmla"): flags.add("i8mm")
    elif op in ("sdot","udot"): flags.add("asimddp")
    elif op in ("sqrdmlah","sqrdmlsh"): flags.add("asimdrdm")
    elif op in ("fmlal","fmlal2","fmlsl","fmlsl2"): flags.add("asimdfhm")
    elif op=="fjcvtzs": flags.add("jscvt")
    elif op.startswith(("frint32","frint64")): flags.add("frint")
    elif op.startswith("luti"): flags.add("lut")
    # Baseline FCVT H<->S/D converts storage formats without FP16
    # arithmetic. QEMU trans_FCVT_s_{hs,sh,hd,dh} checks FP access, not FPHP.
    base_half_conversion=op=="fcvt" and not vector
    if not base_half_conversion and op.startswith(("f","scvtf","ucvtf")) and re.search(r"\b(?:v\d+\.\d*h|h\d+)\b",entry["asm"]):
        flags.add("asimdhp" if vector else "fphp")
    return sorted(flags)


def claim(caps,entry):
    need=required(entry)
    if caps is None or "error" in caps or need is None:
        return {"required":need,"auxv":"unknown","cpuinfo":"unknown","claimed":False}
    test=[]
    missing=False
    for name in need:
        word,bit=HWCAPS[name]
        if not caps["presence"]&(1<<word): missing=True
        test.append(bool(caps["hwcap"][word]&(1<<bit)))
    auxv="unknown" if missing else "yes" if all(test) else "no"
    features=caps.get("features")
    cpuinfo="unknown" if features is None else "yes" if set(need)<=set(features) else "no"
    return {"required":need,"auxv":auxv,"cpuinfo":cpuinfo,"claimed":auxv=="yes" or cpuinfo=="yes"}
