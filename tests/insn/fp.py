# SPDX-License-Identifier: Apache-2.0
"""A64 scalar FP operand descriptions. Expected bytes only come from native ARM / QEMU."""
from dataclasses import dataclass
import random
import re
import rounding_inputs

CATEGORIES = ("fp-arithmetic", "fp-fused", "fp-convert", "fp-compare", "fp-scalar-simd")
ARITH, FUSED, CONVERT, COMPARE, SIMD = CATEGORIES
observe_tiers = True
MAX_INPUTS = 768  # sent to the fixed, bounded guest protocol in chunks
FPWIDTH = {0: 32, 1: 64, 3: 16}


@dataclass(frozen=True)
class Role:
    bank: str
    reg: int
    width: int
    lane: int = 0
    integral: bool = False


@dataclass(frozen=True)
class Form:
    name: str
    category: str
    roles: tuple
    # Destination for a dependent instruction, not a purported expected value.
    result: str = "v"


def form_for(n):
    top = n >> 24
    rn, rm, ra, rd = (n >> i & 31 for i in (5, 16, 10, 0))
    fmt = n >> 22 & 3
    w = FPWIDTH.get(fmt)
    g = 64 if n >> 31 else 32

    def v(reg, bits=w, lane=0, integer=False):
        return Role("V", reg, bits, lane, integer)

    def x(reg):
        return Role("X", reg, g, 0, True)

    def form(name, cat, *roles, dst="v"):
        return Form(name, cat, tuple(r for r in roles if r.bank != "X" or r.reg != 31), dst)

    if top == 0x1f and w:
        return form("fused", FUSED, v(rn), v(rm), v(ra))
    if top in (0x1e, 0x9e):
        op = n >> 16 & 7
        if not (n & 1 << 21) or n >> 10 & 63 == 0:
            fixed = not (n & 1 << 21)
            if fmt == 2:  # FMOV Xd,Vn.D[1] / Vd.D[1],Xn
                if fixed or op not in (6, 7):
                    return None
                return (form("move-high-to-x", CONVERT, v(rn, 64, 1), dst="x") if op == 6 else
                        form("move-x-to-high", CONVERT, x(rn)))
            if op in (2, 3, 7) and n >> 19 & 3 == 0:
                return form("fixed-from-int" if fixed else "from-int", CONVERT, x(rn))
            return form("fixed-to-int" if fixed else "to-int", CONVERT, v(rn), dst="x")
        if w is None or top == 0x9e:
            return None
        if n >> 10 & 31 == 16:
            opcode = n >> 15 & 63
            if n & ~0x3ff == 0x1e634000:  # BFCVT Hd, Sn has an explicit S source
                return form("bfcvt", CONVERT, v(rn, 32))
            return form("one-source", CONVERT if opcode in (4, 5, 6, 7) else ARITH, v(rn))
        if n >> 10 & 7 == 4:
            return form("move-imm", ARITH)
        if n >> 10 & 3 == 2:
            return form("two-source", ARITH, v(rn), v(rm))
        if n >> 10 & 15 == 8:
            return form("compare-zero", COMPARE, v(rn), dst="flags") if n & 8 else form(
                "compare", COMPARE, v(rn), v(rm), dst="flags")
        if n >> 10 & 3 == 1:
            return form("cond-compare", COMPARE, v(rn), v(rm), dst="flags")
        if n >> 10 & 3 == 3:
            return form("cond-select", COMPARE, v(rn), v(rm))
        return None

    if top not in (0x5e, 0x7e, 0x5f, 0x7f):
        return None
    u, sz, op5 = n >> 29 & 1, n >> 22 & 3, n >> 11 & 31
    bits = 64 if sz & 1 else 32
    if top & 1:
        if n & 1024:
            immh = n >> 19 & 15
            if op5 not in (28, 31) or immh < 2:
                return None
            return form("simd-fixed", SIMD, v(rn, 8 << (immh.bit_length()-1), integer=op5 == 28))
        op = n >> 12 & 15
        if sz not in (0, 2, 3) or op not in (1, 5, 9) or (u and op != 9):
            return None
        h, l, m = n >> 11 & 1, n >> 21 & 1, n >> 20 & 1
        width, reg, lane = ((16, rm & 15, h*4+l*2+m) if sz == 0 else
                            (32, rm, h*2+l) if sz == 2 else (64, rm, h))
        accum = (v(rd, width),) if op != 9 else ()
        return form("simd-indexed", SIMD, v(rn, width), v(reg, width, lane), *accum)
    group, op = n >> 17 & 31, n >> 12 & 31
    if group == 24 and n >> 10 & 3 == 2 and op in (12, 13, 15):
        bits = bits if u else 16
        return form("simd-pair", SIMD, v(rn, bits), v(rn, bits, 1))
    if group == 16 and n >> 10 & 3 == 2:
        if op not in (12, 13, 14, 22, 26, 27, 28, 29, 31):
            return None
        return form("simd-unary", SIMD, v(rn, bits, integer=op == 29 and sz < 2))
    if sz & 1 and not (n & 1 << 21) and not (n & 0xc000) and n & 1024:
        return form("simd-half-binary", SIMD, v(rn, 16), v(rm, 16))
    if n & 1 << 21 and n & 1024 and op5 in (26, 27, 28, 29, 31):
        return form("simd-binary", SIMD, v(rn, bits), v(rm, bits))
    return None


def scalar_word(word, mnemonic):
    t = int(word[:2], 16)
    return t in (0x1e, 0x1f, 0x9e, 0x5e, 0x5f, 0x7e, 0x7f) and (
        mnemonic.startswith("f") or mnemonic in ("bfcvt", "scvtf", "ucvtf"))


def representatives():
    # Build allocated encoding families, including FP16 and instructions not seen in shipped ELFs.
    for typ, width in FPWIDTH.items():
        b = 0x1e200000 | typ << 22
        for op in range(9):  # FMUL..FNMUL
            yield b | 2 << 16 | op << 12 | 0x820
        for op in (0, 1, 2, 3, 4, 5, 7, 8, 9, 10, 11, 12, 14, 15, 16, 17, 18, 19):
            if (op in (4, 5, 7) and {4:32, 5:64, 7:16}[op] == width) or (width == 16 and op >= 16):
                continue
            yield b | op << 15 | 0x4020
        for imm in (0, 0x70, 0x80, 0xff):
            yield b | imm << 13 | 0x1000
        for op in (0, 8, 16, 24):
            yield b | (0 if op & 8 else 2 << 16) | 0x2020 | op
        for cond in range(16):
            for signaling in (0, 16):
                yield b | 2 << 16 | cond << 12 | 0x420 | signaling | ((cond + 5) & 15)
            yield b | 2 << 16 | cond << 12 | 0xc20
        for high in (0, 1 << 21):
            for neg in (0, 1 << 15):
                yield 0x1f000020 | typ << 22 | high | neg | 2 << 16 | 3 << 10
        for sf in (0, 1 << 31):
            g = 64 if sf else 32
            for op in (0, 1, 2, 3, 4, 5, 8, 9, 16, 17, 24, 25):
                yield sf | b | op << 16 | 0x20
            if width == g or width == 16:
                for op in (6, 7):
                    yield sf | b | op << 16 | 0x20
            for fbits in (1, g//2, g):
                for op in (2, 3, 24, 25):
                    yield sf | (b ^ (1 << 21)) | op << 16 | (64-fbits) << 10 | 0x20
    yield from (0x9eae0020, 0x9eaf0020, 0x1e634020, 0x1e7e0020)
    for sz in (0, 1, 2, 3):
        for u in (0, 1):
            b = 0x5e000020 | sz << 22 | u << 29
            for op in (26, 27, 28, 29, 31, 12, 13, 14, 22):
                if ((op == 28 and sz >= 2) or (op == 31 and (u or sz < 2)) or
                    (op in (12, 13, 14) and (sz < 2 or (u and op == 14))) or
                    (op == 22 and (not u or sz != 1))):
                    continue
                yield b | 0x200800 | op << 12
            for op in (12, 13, 15):
                if (not u and sz & 1) or (op == 13 and sz >= 2):
                    continue
                yield b | 0x300800 | op << 12
            for op in (26, 27, 28, 29, 31):
                hi = sz >> 1
                if ((op == 26 and not (u and hi)) or (op == 27 and (u or hi)) or
                    (op == 28 and not u and hi) or (op == 29 and not u) or (op == 31 and u)):
                    continue
                yield b | 0x220400 | op << 11
                yield (b & ~(3 << 22)) | (hi << 23) | (1 << 22) | 0x20400 | (op & 7) << 11
            if sz in (0, 2, 3):
                for op in ((9,) if u else (1, 5, 9)):
                    for h in (0, 1):
                        l = int(sz != 3)
                        yield (b + (1 << 24)) | 2 << 16 | l << 21 | h << 11 | op << 12
    for width in (16, 32, 64):
        for scale in (1, width):
            for u in (0, 1):
                for op in (28, 31):
                    yield 0x5f000420 | u << 29 | (width*2-scale) << 16 | op << 11


def inventory(rows):
    selected = {}
    for word, mnemonic in rows.items():
        if scalar_word(word, mnemonic):
            f = form_for(int(word, 16))
            if f is None:
                raise ValueError(f"unclassified scalar FP input {word} {mnemonic}")
            selected[word] = f
    for n in representatives():
        f = form_for(n)
        if f is None:
            raise ValueError(f"invalid FP representative {n:08x}")
        selected[f"{n:08x}"] = f
    return selected, rows.keys() & selected.keys()


def entries(selected, category):
    used = set()
    for word, f in sorted(selected.items()):
        n = int(word, 16)
        # Production deliberately declines short regions doing FP32 FMA (20 guest
        # instructions). Preserve all captured state while making the real production
        # threshold achievable; do not lower or override the engine's threshold.
        small_fma = n & 0xffc00000 == 0x1f000000 or n & 0xafc0b400 == 0x0f801000
        pad = (".inst 0xaa1f03ff",) * 20 if small_fma else ()
        yield word, word, pad
        # Keep the actual data consumer adjacent; any neutral tail comes after it.
        tag = (f.name, n >> 22 & 3, f.result)
        if tag in used:
            continue
        used.add(tag)
        rd = n & 31
        if f.result == "flags":
            chain = ("cset x24,vs", "cset x25,mi", "adc x26,x26,x27")
        elif f.result == "x":
            chain = (f"eor x25,x26,{'xzr' if rd == 31 else f'x{rd}'}",)
        else:
            chain = (f"eor v24.16b,v{rd}.16b,v25.16b",)
        yield word+"-consumer", word, chain + pad


def fp_edges(bits):
    exponent, fraction = {16:(5,10), 32:(8,23), 64:(11,52)}[bits]
    sign = 1 << (bits-1)
    tiny, inf = 1 << fraction, ((1 << exponent)-1) << fraction
    one = ((1 << (exponent-1))-1) << fraction
    quiet = 1 << (fraction-1)
    # First input is ordinary finite data for warming, never the only measurement.
    return (one, sign|one, 0, sign, 1, sign|1, tiny-1, tiny, sign|tiny, inf-1,
            sign|(inf-1), inf, sign|inf, inf|quiet|3, sign|inf|quiet|23,
            inf|1, sign|inf|29, one-(1 << fraction), one|quiet, sign|one|quiet,
            one+1, one-1, one+(1 << fraction))


def integer_edges(bits):
    m = (1 << bits)-1
    s = 1 << (bits-1)
    return (1, m, 0, s, s-1, s+1, m-1, 2, 3, 5, 15, 128, 255,
            *[(min(1 << k, s)-1+j) & m for k in (11, 24, 53) for j in (0, 1, 2)],
            s//2+1)


def edges_for(role):
    return integer_edges(role.width) if role.integral else fp_edges(role.width)


def tail_inputs(seed, weekly):
    """How many trailing inputs depend on the requested seed. The others never change."""
    return 10 if weekly else 2 if seed != 54017 else 0


def prior_seeds(entry, seed, stack, weekly, symbols, layout):
    n = int(entry["word"], 16)
    form = form_for(n)
    rng = random.Random(48059)
    initial = bytearray(layout.size)
    for name, (off, size) in layout.offset.items():
        if name != "padding":
            initial[off:off+size] = rng.getrandbits(size*8).to_bytes(size, "little")

    def put(block, name, value):
        off, size = layout.offset[name]
        block[off:off+size] = value.to_bytes(size, "little")

    put(initial, "SP", stack)
    # Preserve the physical alias relation when multiple roles name the same lane.
    roles = tuple(dict.fromkeys(form.roles))
    cases = []
    def add(controls, flags, sticky, indexes, random_values=None):
        block = bytearray(initial)
        put(block, "FPCR", ((controls & 3) << 22) | ((controls >> 2 & 1) << 24) |
            ((controls >> 3 & 1) << 25) | ((controls >> 4 & 1) << 19))
        put(block, "NZCV", (flags & 15) << 28)
        put(block, "FPSR", sticky)
        for j,r in enumerate(roles):
            values = edges_for(r)
            value = values[indexes[j] % len(values)] if random_values is None else random_values.getrandbits(r.width)
            off = layout[r.bank+str(r.reg)]+r.lane*(r.width//8)
            size = r.width//8
            block[off:off+size] = value.to_bytes(size, "little")
        cases.append(bytes(block))

    all_sticky = (1 << 27) | 0x9f  # QC, IDC, IXC, UFC, OFC, DZC, IOC
    add(0, 0, 0, [0]*len(roles))
    for j in range(len(roles)):
        for edge in range(len(edges_for(roles[j]))):
            # Put all edge classes in each role with the other inputs ordinary.
            # Distinct signed NaN payloads, selected Rm lane and Ra tested as actual sources.
            indexes = [0 if k != j else edge for k in range(len(roles))]
            add(edge % 32, edge, 0, indexes)
    # Strength-two covering array over 23 boundary values. Since 23 is prime,
    # (a,b,a+b) covers every pair of values in every pair of distinct source
    # lanes, including FMA's accumulator. Aliased lanes retain a single value.
    if len(roles) >= 2:
        for a in range(23):
            for b in range(23):
                add((a + 9*b) % 32, a+b, 0, (a, b, (a+b) % 23))
    for i in range(32):
        # Exercise all 32 rounding/FZ/DN/FZ16 combinations on rounding-sensitive,
        # subnormal and payload-bearing inputs rather than changing irrelevant FPCR fields.
        for pattern in ((18,20,19), (4,8,6), (13,16,15)):
            add(i, i//2, all_sticky if i&1 else 0, pattern)
    for i, bit in enumerate((0,1,2,3,4,7,27)):
        add(0, i, 1 << bit, [0]*len(roles))
    # A conditional consumer always sees both expressible sides of its condition.
    for nzcv in range(16):
        add(0, nzcv, 0, (13,0,1))
    # Conversion thresholds near both signed and unsigned 32/64-bit limits.
    # +/-1 representable-ULP around the power of two, not a host float conversion.
    if form.category == CONVERT:
        for j, r in enumerate(roles):
            if r.integral:
                continue
            exp, frac = {16:(5,10), 32:(8,23), 64:(11,52)}[r.width]
            for k in (31,32,63,64):
                exponent = (1 << (exp-1))-1+k
                if exponent >= (1 << exp)-1:
                    continue
                for delta in (-1, 0, 1):
                    for sign in (0, 1):
                        add(0, 0, 0, [0]*len(roles))
                        val = (sign << (r.width-1)) | ((exponent << frac)+delta)
                        off = layout[r.bank+str(r.reg)]+r.lane*(r.width//8)
                        b = bytearray(cases[-1]); b[off:off+r.width//8] = val.to_bytes(r.width//8, "little")
                        cases[-1] = bytes(b)
    # The reviewed PR examples remain present in weekly/replay runs. A separate
    # tail explores the requested seed; check.py judges it apart from the fixed inputs.
    for s, count in ((54017,2),):
        rng = random.Random((s << 32) ^ n)
        for _ in range(count):
            add(rng.randrange(32), rng.randrange(16), rng.getrandbits(32)&all_sticky, (), rng)
    # Append fixed evidence *after* every historical fixed case. Earlier IDs
    # and fingerprints stay stable; the replay-only seed tail remains last.
    entry["added_fixed_start"]=len(cases)
    if len(roles)==1:
        r=roles[0]
        def exact(value, rounding):
            add(rounding,0,0,(0,))
            b=bytearray(cases[-1]); off=layout[r.bank+str(r.reg)]+r.lane*(r.width//8)
            b[off:off+r.width//8]=(value% (1<<r.width)).to_bytes(r.width//8,"little")
            cases[-1]=bytes(b)
        for rounding in range(4):
            if r.integral:
                # Odd integer just beyond the destination significand; conversion
                # of a negative value distinguishes RM from RZ (including SCVTF).
                for precision in (11,24,53):
                    if precision+1<r.width:
                        for sign in (-1,1):
                            exact(sign*((1<<precision)+1),rounding)
                exact(0,rounding)
            else:
                edges=fp_edges(r.width)
                for i in (2,3,11,12,15,16,19): # +0,-0,+inf,-inf,+sNaN,-sNaN,-1.5
                    exact(edges[i],rounding)
        if form.category==CONVERT and r.width==64 and not r.integral:
            for value in (0x47f0000000000000,0xc7f0000000000000):
                exact(value,0)  # +/-2^128: FCVT S,D overflows in round-to-nearest
    if n in (0x1ee24020, 0x1ee2c020):  # FCVT S0,H1 and D0,H1
        # With AHP, exponent 31 encodes finite numbers even with DN set.
        # Vary FZ16 separately to check the smallest subnormal as well.
        for value in (1, 0x7bff, 0x7c00, 0x7c01, 0x7fff, 0xfc00, 0xfc01, 0xffff):
            for dn in (0, 1 << 25):
                for fz16 in (0, 1 << 19):
                    block = bytearray(cases[0])
                    put(block, "FPCR", (1 << 26) | dn | fz16)
                    block[layout["V1"]:layout["V1"]+2] = value.to_bytes(2, "little")
                    cases.append(bytes(block))
    # Append non-exact *narrowing* inputs after all formerly fixed cases
    # (including the #41 additions). Widening has no rounding error.
    # Preserve the #41 transition boundary independently of this new one.
    if form.name == "one-source" and form.category == CONVERT:
        opcode = n >> 15 & 63
        dest_width = {4:32, 5:64, 7:16}.get(opcode)
        if dest_width is not None and roles[0].width > dest_width:
            entry["narrow_fixed_start"] = len(cases)
            source_width = roles[0].width
            magnitude = {
                (64,32): 0x3ff0000000000001, # 1 + 2^-52
                (64,16): 0x3ff0000020000000, # exactly 1 + 2^-23
                (32,16): 0x3f800001,         # exactly 1 + 2^-23
            }[source_width,dest_width]
            for rounding in range(4):
                for sign in (0, 1 << (source_width-1)):
                    exact(magnitude | sign, rounding)
    # Keep the original NaN sign cases in the native and QEMU corpus.
    # FRECPS negates its first input, even when its quiet bit is the
    # only set fraction bit. Change DN independently of the operands.
    if n in (0x5e22fc20, 0x5e62fc20):  # frecps s0,s1,s2 or d0,d1,d2
        width = 8 if n == 0x5e62fc20 else 4
        qnan = 0x7ff8000000000000 if width == 8 else 0x7fc00000
        for factor in (1, 2):
            rhs = (1022 + factor) << 52 if width == 8 else (126 + factor) << 23
            for dn in (0, 1 << 25):
                block = bytearray(cases[0])
                put(block, "FPCR", dn)
                for reg, value in (("V1", qnan), ("V2", rhs)):
                    start = layout[reg]
                    block[start:start+width] = value.to_bytes(width, "little")
                cases.append(bytes(block))
    rng=random.Random((seed<<32)^n)
    for _ in range(tail_inputs(seed,weekly)):
        add(rng.randrange(32),rng.randrange(16),rng.getrandbits(32)&all_sticky,(),rng)
    return cases


def rounding_cases(entry, first, layout):
    args = rounding_inputs.scalar_operands(entry.get("asm", ""))
    if args is None:
        return []
    op, width, dest, reg = args
    palette = rounding_inputs.values(op, width, dest)
    if not palette:
        return []
    off, _ = layout.offset[reg]
    size = width//8
    out = []
    for value in palette:
        block = bytearray(first)
        for name in ("FPCR", "FPSR", "NZCV"):
            start, n = layout.offset[name]
            block[start:start+n] = bytes(n)
        block[off:off+size] = value.to_bytes(size, "little")
        out.append(bytes(block))
    return out


def seeds(entry, seed, stack, weekly, symbols, layout):
    prior = prior_seeds(entry, seed, stack, weekly, symbols, layout)
    end = len(prior)-tail_inputs(seed, weekly)
    added = rounding_cases(entry, prior[0], layout)
    if added:
        entry["rounding_fixed_start"] = end
    return prior[:end] + added + prior[end:]


def source_operands(entry, blob, layout):
    """Report each real source lane's input bits, including aliased operands."""
    form = form_for(int(entry["word"], 16))
    operands = []
    for r in dict.fromkeys(form.roles):
        name = r.bank + str(r.reg)
        off = layout[name] + r.lane * (r.width // 8)
        value = int.from_bytes(blob[off:off+r.width//8], "little")
        operands.append({"register": name, "lane": r.lane, "bits": r.width,
                         "value": f"0x{value:0{r.width//4}x}"})
    return operands


def severity_lanes(entry):
    # The scalar result type comes from the independently disassembled
    # destination, not from a guessed input format or NaN-looking masks.
    match=re.match(r"^\s*(\w+)\s+([hsd])(\d+)\b",entry["asm"].lower())
    if not match: return {}
    op,size,reg=match.groups()
    if (op=="fmov" or op.startswith(("fcmp","fccmp","fcme","fcmg","fcml","facg","fjcvt")) or
            re.fullmatch(r"fcvt[amnpsz][su]",op)):
        return {}
    if not (op.startswith(("f","scvtf","ucvtf")) or op=="bfcvt"): return {}
    return {"V"+reg:[(0,2,"bf16") if op=="bfcvt" else (0,{"h":2,"s":4,"d":8}[size])]}


def severity_flag_consumers(entry,blob,e,a,layout):
    chain=entry.get("chain",())
    if tuple(chain[:3])!=("cset x24,vs","cset x25,mi","adc x26,x26,x27"): return set()
    def read(record,field):
        off,size=layout.offset[field]
        return int.from_bytes(record[off:off+size],"little")
    if read(e,"NZCV")==read(a,"NZCV"): return set()
    ok=set()
    for field in ("X24","X25","X26"):
        def proves(record):
            f=read(record,"NZCV")
            want={"X24":(f>>28)&1,"X25":(f>>31)&1,
                  "X26":(read(blob,"X26")+read(blob,"X27")+((f>>29)&1))&((1<<64)-1)}
            return read(record,field)==want[field]
        if proves(e) and proves(a): ok.add(field)
    return ok
