# SPDX-License-Identifier: Apache-2.0
"""Build a finite integer probe for each encoding; compare whole architectural records."""
import argparse
import hashlib
import json
from pathlib import Path
import random
import re
import struct
import subprocess
import sys

MASK = (1 << 64) - 1
EDGE = (0, MASK, 1, (1 << 63)-1, 1 << 63, (1 << 31)-1, 1 << 31,
        0x7ff0000000000000, 0x7ff0000000000001, 0x7ff8000000000001,
        0x8000000000000000, 0xfff0000000000000)
RECORD = 816
MODES = ("interpret-only", "lite-translate-or-interpret", "two-gear")
HERE = Path(__file__).resolve().parent


def read_corpus(path):
    rows = {}
    for line in path.read_text().splitlines():
        if not line or line.startswith("#"):
            continue
        key, value = line.split()
        if not re.fullmatch("[0-9a-f]{8}", key) or key in rows:
            raise ValueError(f"invalid or duplicate corpus key {key}")
        rows[key] = value
    if not rows:
        raise ValueError("empty corpus")
    return rows


def in_batch(n):
    # ADD Wd,Wn,Wm or ADD Xd,Xn,Xm, LSL #0 (no aliases involving SP).
    return n & 0x7fe0fc00 == 0x0b000000


def select(corpus):
    base = {int(word, 16) for word in corpus if in_batch(int(word, 16))}
    expanded = set(base)
    for n in base:
        rd, rn, rm = n & 31, n >> 5 & 31, n >> 16 & 31
        for d, a, b in ((rn,rn,rm),(rm,rn,rm),(rd,rn,rn),(31,rn,rm),(rd,31,rm)):
            expanded.add(n & ~0x1f03ff | d | a << 5 | b << 16)
    return {f"{n:08x}" for n in expanded}


def inputs(seed):
    # Per-register edge rotation plus one seeded independent bit-pattern vector.
    rng = random.Random(seed)
    cases = []
    for index in range(len(EDGE)+1):
        words = [EDGE[(index+i) % len(EDGE)] if index < len(EDGE) else rng.getrandbits(64)
                 for i in range(31)]
        nzcv = (index & 15) << 28
        fpsr = (index & 1) << 27 | (index & 0x1f)
        vec = [rng.getrandbits(64) for _ in range(64)]
        mem = [rng.getrandbits(64) for _ in range(4)]
        cases.append((words, nzcv, fpsr, vec, mem))
    return cases


def source(word, cases):
    # SP points to a fixed .bss region in a non-PIE ET_EXEC. The original process
    # stack (argv, auxv, ASLR) never enters a record. Scratch metadata is past it.
    out = [".global _start", ".global probe_site", ".text", "_start:",
           "ldr x2,[sp]", "adrp x0, frame", "add x0,x0,:lo12:frame", "mov sp,x0",
           "cmp x2,#1", "b.eq measured",
           "movz x0,#8,lsl #16", "str x0,[sp,#832]", "adr x0,warm_return",
           "str x0,[sp,#816]", "warm:", "b probe_site", "warm_return:",
           "ldr x0,[sp,#832]", "sub x0,x0,#1", "str x0,[sp,#832]", "cbnz x0,warm",
           # A deliberate barrier: verifier checks that the installed heavy region
           # covers probe_site BEFORE feeding K to start recording the comparisons.
           "mov x0,#1", "adr x1,warm_byte", "mov x2,#1", "mov x8,#64", "svc #0",
           "mov x0,#0", "add x1,sp,#840", "mov x2,#1", "mov x8,#63", "svc #0",
           "cmp x0,#1", "b.ne failed", "ldrb w0,[sp,#840]", "cmp w0,#75", "b.ne failed",
           "measured:", "adr x0,captured", "str x0,[sp,#816]", "adrp x0,seeds",
           "add x0,x0,:lo12:seeds", "str x0,[sp,#824]", "next_seed:",
           "ldr x30,[sp,#824]", "ldr x0,[x30,#248]", "msr nzcv,x0",
           "ldr x0,[x30,#256]", "msr fpsr,x0", "ldr q0,[x30,#784]",
           "ldr q1,[x30,#800]", "str q0,[sp,#784]", "str q1,[sp,#800]"]
    for i in range(0,32,2):
        out.append(f"ldp q{i},q{i+1},[x30,#{272+16*i}]")
    for i in range(0,30,2):
        out.append(f"ldp x{i},x{i+1},[x30,#{8*i}]")
    out += ["ldr x30,[x30,#240]", "b probe_site", ".balign 64", "probe_site:",
            f".inst 0x{word}", "str x30,[sp,#240]", "ldr x30,[sp,#816]", "ret",
            "captured:"]
    for i in range(0,30,2):
        out.append(f"stp x{i},x{i+1},[sp,#{8*i}]")
    out += ["mov x0,sp", "str x0,[sp,#248]", "mrs x0,nzcv", "str x0,[sp,#256]",
            "mrs x0,fpsr", "str x0,[sp,#264]"]
    for i in range(0,32,2):
        out.append(f"stp q{i},q{i+1},[sp,#{272+16*i}]")
    out += ["mov x0,#1", "mov x1,sp", "mov x2,#816", "mov x8,#64", "svc #0",
            "cmp x0,#816", "b.ne failed", "ldr x0,[sp,#824]", "add x0,x0,#816",
            "str x0,[sp,#824]", "adrp x1,seeds_end", "add x1,x1,:lo12:seeds_end",
            "cmp x0,x1", "b.lo next_seed", "mov x0,#0", "b quit", "failed:", "mov x0,#1",
            "quit:", "mov x8,#93", "svc #0", '.section .rodata', 'warm_byte: .ascii "W"',
            ".balign 16", "seeds:"]
    for regs, nzcv, fpsr, vec, mem in cases:
        out.append(".quad " + ",".join(hex(x) for x in (*regs,nzcv,fpsr,0,*vec,*mem)))
    out += ["seeds_end:", ".bss", ".balign 4096", "frame: .skip 4096",
            '.section .note.GNU-stack,"",%progbits']
    return "\n".join(out) + "\n"


def cmd_build(a):
    rows = read_corpus(a.corpus)
    words = sorted(select(rows))
    pending = read_corpus(HERE/"not-yet-tested.txt")
    missing = {k:v for k,v in rows.items() if k not in words}
    if set(missing.items()) != set(pending.items()):
        raise RuntimeError(f"missing-not-listed={sorted(set(missing)-set(pending))[:20]} "
                           f"tested-but-listed={sorted(set(pending)-set(missing))[:20]}")
    if a.base_list and a.base_list.exists():
        prev = read_corpus(a.base_list)
        if set(pending.items()) - set(prev.items()):
            raise RuntimeError("not-yet-tested.txt grew or changed existing entries")
    if a.only:
        if a.only not in words:
            raise ValueError(f"word outside batch: {a.only}")
        words = [a.only]
    if not words:
        raise ValueError("empty integer batch")
    a.output.mkdir(parents=True, exist_ok=True)
    cases = inputs(a.seed)
    for word in words:
        elf = a.output/word
        s = elf.with_suffix(".S")
        s.write_text(source(word, cases))
        obj = elf.with_suffix(".o")
        subprocess.run([a.prefix+"as","-o",obj,s],check=True)
        subprocess.run([a.prefix+"ld","-static","-o",elf,obj],check=True)
        asm = subprocess.check_output([a.prefix+"objdump","-d",elf],text=True)
        dis = re.search(r"^([0-9a-f]+) <probe_site>:\n\s*[0-9a-f]+:\s+[0-9a-f]+\s+([^\n]+)",asm,re.M)
        if not dis:
            raise ValueError(f"probe site missing: {elf}")
        elf.with_suffix(".json").write_text(json.dumps({"pc":int(dis[1],16),"asm":dis[2].strip()}))
        s.unlink()
        obj.unlink()
    (a.output/"manifest.json").write_text(json.dumps({"seed":a.seed,"words":words,"rows":len(cases),
                  "corpus":len(rows),"pending":len(pending),"corpus_tested":len(set(words)&rows.keys()),
                  "corpus_sha256":hashlib.sha256(a.corpus.read_bytes()).hexdigest()},indent=2))


def cmd_reference(a):
    meta = json.loads((a.output/"manifest.json").read_text())
    for word in meta["words"]:
        elf = (a.output/word).resolve()
        b = subprocess.check_output([elf],timeout=30)
        if len(b) != meta["rows"] * RECORD:
            raise ValueError(f"short reference {word}: {len(b)}")
        elf.with_suffix(".ref").write_bytes(b)


def field(i):
    if i < 248: return f"X{i//8}"
    if i < 256: return "SP"
    if i < 264: return "NZCV"
    if i < 272: return "FPSR"
    if i < 784: return f"V{(i-272)//16}"
    return "data memory"


def compare(raw, expected, word, info, mode, seed):
    if len(raw) != len(expected):
        raise ValueError(f"{word} {mode}: actual bytes {len(raw)} != expected {len(expected)}")
    if raw != expected:
        at = next(i for i, pair in enumerate(zip(raw,expected)) if pair[0]!=pair[1])
        edge, byte = divmod(at,RECORD)
        i = at - byte%8
        regs = inputs(seed)[edge][0]
        raise ValueError(f"{word} {info['asm']} mode={mode} seed={seed} case={edge} "
                         f"input X={[hex(x) for x in regs]} {field(byte)} "
                         f"expected={expected[i:i+8].hex()} actual={raw[i:i+8].hex()}\n"
                         f"Regenerate with: python3 tests/insn/oracle.py build --seed {seed} "
                         f"--only {word} --corpus <inventory/arm64_decoder_encodings.txt> --output reference")


if __name__ == "__main__":
    p=argparse.ArgumentParser()
    sub=p.add_subparsers(required=True)
    b=sub.add_parser("build")
    b.add_argument("--corpus",type=Path,required=True)
    b.add_argument("--base-list",type=Path)
    b.add_argument("--seed",type=int,default=54017)
    b.add_argument("--only")
    b.add_argument("--prefix",default="")
    b.add_argument("--output",type=Path,required=True)
    b.set_defaults(func=cmd_build)
    r=sub.add_parser("reference")
    r.add_argument("--output",type=Path,required=True)
    r.set_defaults(func=cmd_reference)
    args=p.parse_args()
    args.func(args)
