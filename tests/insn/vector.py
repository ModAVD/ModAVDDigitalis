# SPDX-License-Identifier: Apache-2.0
"""Advanced SIMD register-data probes. Only the CPU/QEMU supplies expected results."""
from dataclasses import dataclass
from functools import lru_cache
import random
from pathlib import Path
import re
import rounding_inputs
import word_lists

# Keep every shard below the Actions time budget without fragmenting instruction
# forms into separate CI jobs. Each word has exactly one stable owner.
# Record the tier actually executing each formal input (including NaN exits).
observe_tiers = True
# A formal vector comparison may span multiple bounded guest requests; do
# not enlarge the on-guest record buffer or move the already reviewed sites.
MAX_INPUTS = 1536
SHARDS = 12
CATEGORIES = tuple(f"vector-{i:02d}" for i in range(SHARDS))
CRYPTO = {"aesd", "aese", "aesimc", "aesmc", "pmull", "pmull2"}
VEC_BYTES = {0x0e, 0x2e, 0x4e, 0x6e, 0x0f, 0x2f, 0x4f, 0x6f}
# Advanced SIMD scalar *integer* instructions also read/write V registers.
# The FP lane owns scalar floating point/conversions; crypto is a later batch.
SCALAR_BYTES = {0x5e, 0x7e, 0x5f, 0x7f}
SCALAR_INT = set("""
    abs addp mov shl sqabs sqdmlal sqdmlsl sqdmulh sqdmull sqrdmlah sqrdmlsh
    sqshrn sqshrun sshl sshr uqrshl uqrshrn uqshl ushl
""".split())
WORD_MASK = (1 << 32) - 1
BITS = {"b": 8, "h": 16, "s": 32, "d": 64, "q": 128}
# These accumulator, merging and partial-write forms have three input values,
# not just the two registers following Vd. Operand-level lane writes also read
# surrounding lanes irrespective of the mnemonic that objdump uses for INS.
ACCUM = set("""
  bsl bit bif tbx mla mls fmla fmls fcmla sdot udot usdot sudot bfdot fdot
  bfmlalb bfmlalt bfmmla fmlal fmlal2 fmlsl fmlsl2 fmlalb fmlalt fmlalltb
  fmlalltt smlal smlal2 smlsl smlsl2 umlal umlal2 umlsl umlsl2
  sqdmlal sqdmlal2 sqdmlsl sqdmlsl2 sqrdmlah sqrdmlsh smmla ummla usmmla
  saba uaba sabal sabal2 uabal uabal2 sadalp uadalp sli sri ssra usra srsra
  ursra suqadd usqadd xtn2 sqxtn2 uqxtn2 sqxtun2 shrn2 rshrn2 sqshrn2
  uqshrn2 sqrshrn2 uqrshrn2 sqshrun2 sqrshrun2 addhn2 subhn2 raddhn2
  rsubhn2 fcvtn2 fcvtxn2 bfcvtn2
""".split())


@dataclass(frozen=True)
class Form:
    name: str
    category: str
    chain: bool = True


def shard(n):
    # Fibonacci multiplication folds register and opcode fields alike.
    v = n ^ (n >> 16)
    return CATEGORIES[(((v * 2654435761) & WORD_MASK) * SHARDS) >> 32]


def in_scope(n, mnemonic):
    return ((n >> 24 in VEC_BYTES and mnemonic not in CRYPTO) or
            (n >> 24 in SCALAR_BYTES and mnemonic in SCALAR_INT))


def scalar_saturation_words():
    # The decoder corpus has indexed SQDMULH but no ordinary three-register
    # scalar form. Check both a distinct destination and in-place narrowing.
    for size in range(4):
        for op, base in (("sqadd", 0x5e220c20), ("uqadd", 0x7e220c20),
                         ("sqsub", 0x5e222c20), ("uqsub", 0x7e222c20)):
            yield op, base | size << 22
        if size in (1, 2):
            yield "sqdmulh", 0x5e22b420 | size << 22
            yield "sqrdmulh", 0x7e22b420 | size << 22
        if size == 3:
            continue
        for op, base in (("sqxtn", 0x5e214820), ("uqxtn", 0x7e214820), ("sqxtun", 0x7e212820)):
            yield op, base | size << 22
        # Shift by one and by the full destination width. At the latter
        # boundary rounding alone can turn a fitting value into saturation.
        width = 8 << size
        for shift in (1, width):
            for op, base in (("sqshrn", 0x5f009420), ("uqshrn", 0x7f009420),
                             ("sqshrun", 0x7f008420), ("sqrshrn", 0x5f009c20),
                             ("uqrshrn", 0x7f009c20), ("sqrshrun", 0x7f008c20)):
                yield op, base | (2*width-shift) << 16


def inventory(rows):
    selected = {word: Form(mnemonic, shard(int(word, 16)))
                for word, mnemonic in rows.items() if in_scope(int(word, 16), mnemonic)}
    originals = set(selected)
    examples = {}
    for word, form in sorted(selected.items()):
        n = int(word, 16)
        # One exemplar per arrangement and opcode. Never mutate encoding fields
        # that double as an immediate, lane selector or table length.
        examples.setdefault((form.name, n >> 22, n >> 11 & 31), (n, form))
    for n, form in examples.values():
        if form.name.startswith("luti"):
            continue  # tuple operands on newer extensions: corpus encodings only
        for dest in (0, 31, n >> 5 & 31, n >> 16 & 31):
            x = (n & ~31) | dest
            word = f"{x:08x}"
            # Preserve the disassembler's canonical alias for harvested words.
            selected.setdefault(word, Form(rows.get(word, form.name), shard(x)))
    # Register aliases and both Q values for widely decoded core forms, even
    # when the selected physical arrangement does not occur in the corpus.
    # The operation encoding (including size) stays fixed. No raw-word sweep.
    for op, base in (("mla", 0x0e209400), ("bsl", 0x2e601c00),
                     ("tbx", 0x0e001000), ("sqadd", 0x0e200c00),
                     ("uqsub", 0x2e202c00), ("zip1", 0x0e003800)):
        for q in (0, 1 << 30):
            for d, a, b in ((17, 8, 24), (8, 8, 24), (24, 8, 24),
                            (31, 31, 31), (17, 31, 31)):
                n = base | q | b << 16 | a << 5 | d
                w = f"{n:08x}"
                selected.setdefault(w, Form(rows.get(w, op), shard(n)))
    # The reviewed one-reference-only failures stay pending, rather than being
    # accepted as numerical comparisons. Keep synthesis and chain selection on
    # the original complete set so a deferred head cannot create a new chain.
    deferred = {word for word, (_, reason) in word_lists.deferred().items()
                if reason.startswith("vector-single-reference-")}
    # The same for the words that are not tested on purpose. Each must still be one of ours.
    excluded = {word for word, (name, scope, _) in word_lists.not_tested().items()
                if scope != "scenario" and in_scope(int(word, 16), name)}
    if excluded - selected.keys():
        raise ValueError(f"not-tested.tsv: unknown vector words {sorted(excluded - selected.keys())[:20]}")
    deferred |= excluded
    if selected.keys() & deferred:
        heads = {w for cat in CATEGORIES
                 for key, w, _ in entries({w: f for w, f in selected.items()
                                           if f.category == cat}, cat)
                 if key.endswith("-chain")}
        selected = {w: Form(f.name, f.category, w in heads)
                    for w, f in selected.items() if w not in deferred}
        originals -= deferred
    # Do not let the new words replace existing consumer-chain heads.
    for op, base in scalar_saturation_words():
        for n in (base, base | 1):
            word = f"{n:08x}"
            if word not in rows:
                selected.setdefault(word, Form(op, shard(n), chain=False))
    return selected, originals


def general_dest(n):
    # Advanced SIMD copy (element to GPR), imm4=0101 SMOV / 0111 UMOV.
    return n & 0x9fe08400 == 0x0e000400 and (n >> 11 & 15) in (5, 7) and not (n >> 29 & 1)


def entries(selected, category):
    seen = set()
    def priority(item):
        word, form = item
        # The existing per-category CI negative-control step uses the first
        # key. Prefer a base-ISA narrow-Q saturating producer: it has both
        # cleared upper lanes and an architecturally observable QC flag.
        n = int(word, 16)
        return (not (form.name == "sqadd" and not (n & (1 << 30))), word)
    for word, form in sorted(selected.items(), key=priority):
        n = int(word, 16)
        # The production gear-up policy counts at least 20 guest instructions
        # for FP32 FMLA/FMLS (including indexed elements). The target and
        # consumer stay adjacent; neutral tail instructions do not modify any
        # saved register, memory, or FP status.
        padded = ((n & 0xbf60fc00) == 0x0e20cc00 or
                  (n & 0xafc0b400) == 0x0f801000)
        tail = (".inst 0xaa1f03ff",)*20 if padded else ()
        yield word, word, tail or False
        key = (form.name, n >> 30, general_dest(n))
        d = n & 31
        if not form.chain or key in seen or (general_dest(n) and d == 31):
            continue
        seen.add(key)
        # Read the producer's actual result in the very next instruction.
        # Leave Vd (including any cleared upper bits) intact for full-state
        # comparison; consumers write fresh registers different from Vd.
        other, last = (d + 1) & 31, (d + 2) & 31
        if general_dest(n):
            chain = (f"eor x{(d+1)%31},x{(d+1)%31},x{d}",)
        else:
            chain = (f"eor v{other}.16b,v{other}.16b,v{d}.16b",
                     f"addp v{last}.4s,v{other}.4s,v{d}.4s")
        yield word + "-chain", word, chain + tail


REG = re.compile(r"(?<![a-z0-9_])(?:(v)([0-9]+)\.(?:[0-9]+)?([bhsdq])"
                 r"|([qdsbhwx])([0-9]+|zr))(?:\[([0-9]+)\])?(?![a-z0-9_])")
RANGE = re.compile(r"v(\d+)(\.\d*[bhsd])\s*-\s*v(\d+)\2")


def expand_range(match):
    start, end = int(match[1]), int(match[3])
    return ", ".join(f"v{(start+i)&31}{match[2]}" for i in range(((end-start) & 31) + 1))


def operands(entry):
    """Use the *assembled* lane type, not bits 23:22 (wrong e.g. for INS)."""
    text = RANGE.sub(expand_range, entry["asm"].lower())
    args = list(REG.finditer(text.split("//", 1)[0].split(";", 1)[0]))
    result = []
    for m in args:
        if m[1]:
            result.append(("V" + m[2], BITS[m[3]], m[6] is not None))
        elif m[5] != "zr":
            k = m[4]
            result.append((("X" if k in "xw" else "V") + m[5],
                           (64 if k == "x" else 32) if k in "xw" else BITS[k],
                           m[6] is not None))
        else:
            result.append((None, 64 if m[4] == "x" else 32, False))
    return result


INT_P = 13
MASK64 = (1 << 64) - 1


@lru_cache(maxsize=None)
def edges(width, floating, bfloat=False):
    high = 1 << (width-1)
    mask = (high << 1) - 1
    if not floating or width not in (16, 32, 64):
        return (0, 1, mask, high, high-1, high+1, mask-1, 2, high-2,
                mask//3, 2*(mask//3), width-1, width)
    frac = 7 if bfloat and width == 16 else {16: 10, 32: 23, 64: 52}[width]
    inf = high - (1 << frac)
    q = 1 << (frac-1)
    # Both signs of zero/subnormal/max finite/infinity, smallest normal, and
    # signed quiet/signalling NaNs with different payloads. Raw bits only.
    return (0, high, 1, high|1, 1 << frac, inf-1, high|(inf-1), inf,
            high|inf, inf|q|1, high|inf|q|5, inf|1, high|inf|3)


def put(block, layout, reg, value):
    off, size = layout.offset[reg]
    block[off:off+size] = value.to_bytes(size, "little")


@lru_cache(maxsize=256)
def lane_table(width, total, floating, bfloat):
    # Vector lanes are deliberately NOT splats: each independently walks all
    # boundaries. Rotating a register's lanes is therefore observable.
    w = min(width, total * 8)
    values = edges(w, floating, bfloat)
    return tuple(b"".join(values[(phase + 5*j) % INT_P].to_bytes(w//8, "little")
                          for j in range(total*8//w)) for phase in range(INT_P))


@lru_cache(maxsize=32)
def blank(layout, stack):
    rng = random.Random(0x71a90)
    block = bytearray(layout.size)
    for name, (off, size) in layout.offset.items():
        block[off:off+size] = rng.randbytes(size)
    put(block, layout, "SP", stack)
    return bytes(block)


def tail_inputs(seed, weekly):
    return 16 if weekly else 1 if seed != 54017 else 0


def input_roles(entry):
    n = int(entry["word"], 16)
    args = operands(entry)
    op = entry["form"]
    floating = op.startswith(("f", "bf")) or op in ("scvtf", "ucvtf")
    if args:
        dst, srcs = args[0], args[1:]
        merges = (op in ACCUM or dst[2] or
                  (op in ("orr", "bic") and len(srcs) == 0))
        candidate = ([dst] if merges else []) + srcs
    else:
        # Older objdump may print only the word for a new extension. Exercise
        # register fields under every lane interpretation; do not mark SIGILL
        # as a numeric answer (the shared runner records support separately).
        dst = ("V" + str(n & 31), 8, False)
        candidate = [dst, ("V" + str(n >> 5 & 31), 8, False),
                     ("V" + str(n >> 16 & 31), 8, False)]
    roles = {}
    for reg, width, _ in candidate:
        if reg is not None:
            roles.setdefault(reg, set()).add(width)
    # Distinct table registers in {Vn...} and the index register are all
    # operands. Physical aliases naturally share one value; for mixed widths,
    # take turns seeding each real lane interpretation.
    widths = {r: sorted(w) for r, w in roles.items()}
    fp_source = floating and op not in ("scvtf", "ucvtf")
    return n, args, op, floating, roles, widths, fp_source


def legacy_seeds(entry, seed, stack, weekly, symbols, layout):
    # This entire old fixed generator, including the 54017 witness, is kept
    # unchanged. Its replay-only suffix is spliced after the new fixed inputs.
    n, args, op, floating, roles, widths, fp_source = input_roles(entry)
    blobs = []
    base = blank(layout, stack)
    rng = random.Random(54017 ^ n)
    rng_tail = random.Random((seed << 32) ^ n ^ 0x71a90)
    if floating:
        # Worker warms a site with blobs[0]. A payload NaN in that first
        # vector might exit translated code during every warm iteration; put
        # an ordinary finite, exception-free control first, then retain all
        # formal NaN/subnormal/FPCR combinations below.
        finite = bytearray(base)
        put(finite, layout, "NZCV", 0)
        put(finite, layout, "FPSR", 0)
        put(finite, layout, "FPCR", 0)
        for r, ws in widths.items():
            off, size = layout.offset[r]
            k = min(ws[0], size*8)
            frac = 7 if op.startswith("bf") and k == 16 else {16:10, 32:23, 64:52}.get(k)
            value = ((((1 << (k-frac-1))-1)//2) << frac) if frac and fp_source else 1
            finite[off:off+size] = value.to_bytes(k//8, "little")*(size*8//k)
        blobs.append(bytes(finite))
    fixed = INT_P * INT_P if len(roles) >= 2 else INT_P * 2
    table = op in ("tbl", "tbx", "luti2", "luti4")
    saturating = op.startswith(("sq", "uq")) or op in ("suqadd", "usqadd")
    extra = 32 if floating else (16 if table or saturating else 4)
    walk_start = fixed + extra
    random_start = walk_start + 32
    for i in range(random_start + 1 + tail_inputs(seed,weekly)):
        block = bytearray(base)
        a, b = divmod(i, INT_P)
        phase = i % 32
        put(block, layout, "NZCV", (i & 15) << 28)
        # Include IDC and independently exercise QC already set/already clear.
        put(block, layout, "FPSR", ((i & 1) << 27) | ((i >> 1 & 1) << 7) |
            ((i * 11) & 0x1f))
        put(block, layout, "FPCR", ((phase & 3) << 22) | ((phase >> 2 & 1) << 24) |
            ((phase >> 3 & 1) << 25) | ((phase >> 4 & 1) << 19))
        for j, (r, ws) in enumerate(widths.items()):
            off, size = layout.offset[r]
            w = ws[(i // INT_P) % len(ws)] if args else (8 << (i % 4))
            if i < fixed:
                # The slopes differ for each real source. Since 13 is prime,
                # every pair sees every pair of edge patterns in each lane.
                p = (a+j*b+j*3) % INT_P if len(roles) >= 2 else i % INT_P
                value = lane_table(w, size, fp_source and r.startswith("V"),
                                   op.startswith("bf"))[p]
            elif i >= random_start:
                value = (rng if i == random_start else rng_tail).randbytes(size)
            elif i >= walk_start:
                # The 13 boundary patterns above can repeat within a 16-byte
                # vector. Change a single lane at a time against both a zero
                # background and an all-ones background, so e.g. lanes 0
                # and 13 are also distinguishable in deterministic cases.
                t = i-walk_start
                k = max(8, min(w, size*8))
                lane_bytes, lanes = k//8, size*8//k
                background = 0xff if t >= 16 else 0
                walked = bytearray([background]*size)
                lane = (t + 3*j) % lanes
                walked[lane*lane_bytes:(lane+1)*lane_bytes] = bytes(
                    [background ^ 0xff])*lane_bytes
                value = bytes(walked)
            elif table:
                t = i-fixed
                if args and r == args[-1][0]:
                    limit = min(64, max(1, len(args)-2)*16)
                    indices = (0, 1, 15, 16, 31, 32, 47, 48, 63, 64,
                               limit-1, limit, 0x80, 0xff)
                    value = bytes(indices[(j0+t) % len(indices)] for j0 in range(size))
                else:
                    value = bytes((n + j*37 + t*7 + j0) & 255 for j0 in range(size))
            elif saturating:
                # Pair nonsaturating/all-zero and overflowing operands with
                # both incoming QC values. Other fixed cases already vary each
                # lane independently and span all pairwise operand edges.
                k = min(w, size*8)
                vmax = (1 << k)-1 if op.startswith("u") else (1 << (k-1))-1
                t = (i-fixed)//2 % 4
                raw = (0, vmax, 1 if j else vmax, vmax-1)[t]
                value = raw.to_bytes(k//8, "little") * (size*8//k)
            elif floating:
                # Reuse a finite normal halfway-neighbor pattern under *each*
                # combination of rounding/FZ/DN/FZ16, rather than coupling
                # every NaN to a single FPCR value.
                k = min(w, size*8)
                frac = 7 if op.startswith("bf") and k == 16 else {16:10, 32:23, 64:52}.get(k)
                if frac is not None and fp_source:
                    one = (((1 << (k-frac-1))-1)//2) << frac
                    bits = (one+1, (one | 1 << (k-1))-1, 1,
                            edges(k, True, op.startswith("bf"))[9+j%4])
                    value = b"".join(bits[(l+j)%4].to_bytes(k//8, "little")
                                     for l in range(size*8//k))
                else:
                    value = lane_table(w, size, False, False)[j % INT_P]
            else:
                value = lane_table(w, size, False, False)[(i-fixed+j*3) % INT_P]
            block[off:off+size] = value
        blobs.append(bytes(block))
    return blobs

# A prime-size set provides independent pairwise coverage for distinct physical
# operands. Seventeen distinct lane patterns also cover all 16 byte lanes
# without splats. The integer-to-FP forms exercise integer source values.
DEFAULT_P = 17


@lru_cache(maxsize=None)
def default_edges(width, floating, bfloat=False):
    if not floating or width not in (8, 16, 32, 64):
        return edges(width, False) + (3, 4, 5, 6)
    sign = 1 << (width-1)
    frac = 7 if bfloat and width == 16 else {8: 2, 16: 10, 32: 23, 64: 52}[width]
    inf = sign - (1 << frac)
    q = 1 << (frac-1)
    one = (((1 << (width-frac-1))-1)//2) << frac
    # Ordinary signed normals, both signed zeros, normal/subnormal boundaries,
    # infinity and both NaN classes, with distinguishable signs and payloads.
    # Byte-format words use the E5M2 patterns as raw input bits; another FP8
    # format may interpret them differently, so do not claim typed FP8 coverage.
    return (0, sign, one, sign|one|q, 1 << frac, sign|(1 << frac),
            inf-1, sign|(inf-1), 1, sign|((1 << frac)-1), (1 << frac)-1,
            inf, sign|inf, inf|q|1, sign|inf|q|((5 & (q-1)) or 1),
            inf|1, sign|inf|((3 & (q-1)) or 1))


@lru_cache(maxsize=256)
def default_lanes(width, size, floating, bfloat):
    width = min(width, size*8)
    values = default_edges(width, floating, bfloat)
    assert len(set(values)) == DEFAULT_P
    return tuple(b"".join(values[(phase+5*j)%DEFAULT_P].to_bytes(width//8, "little")
                          for j in range(size*8//width)) for phase in range(DEFAULT_P))


def default_inputs(entry, stack, layout):
    n, args, op, floating, _, widths, fp_source = input_roles(entry)
    if not floating:
        return []
    # Operands with different widths but the same physical register cannot be
    # set independently. Exercise each such interpretation in its own complete
    # array. With old objdump's raw .inst fallback, try all four widths without
    # treating the raw bits as proof of the specific operand semantics.
    if not args:
        widths = {r: [8, 16, 32, 64] for r in widths}
    passes = max(map(len, widths.values()), default=1)
    count = DEFAULT_P*DEFAULT_P if len(widths)>=2 else 2*DEFAULT_P
    base = blank(layout, stack)
    out = []
    for width_pass in range(passes):
        for i in range(count):
            case = width_pass*count+i
            block = bytearray(base)
            put(block, layout, "FPCR", 0)
            put(block, layout, "NZCV", (case&15)<<28)
            put(block, layout, "FPSR", ((case>>9&1)<<27) | ((case>>8&1)<<7) |
                ((case>>4)&0x1f))
            a, b = divmod(i, DEFAULT_P)
            for j, (r, ws) in enumerate(widths.items()):
                width = ws[width_pass%len(ws)]
                off, size = layout.offset[r]
                phase = (a+j*b+j*3)%DEFAULT_P if len(widths)>=2 else i%DEFAULT_P
                block[off:off+size] = default_lanes(width, size, fp_source and r.startswith("V"),
                                                   op.startswith("bf"))[phase]
            out.append(bytes(block))
    return out


def rounding_cases(entry, first, layout):
    args = operands(entry)
    if len(args) < 2:
        return []
    _, dest, _ = args[0]
    reg, width, _ = args[1]
    if reg is None or not reg.startswith("V"):
        return []
    palette = rounding_inputs.values(entry["form"], width, dest)
    if not palette:
        return []
    off, size = layout.offset[reg]
    lane = width // 8
    out = []
    for i in range(len(palette)):
        block = bytearray(first)
        put(block, layout, "FPCR", 0)
        put(block, layout, "FPSR", 0)
        put(block, layout, "NZCV", 0)
        # Every physical lane sees every tie and both neighbours. No splats;
        # differing lane results and narrow-high preserved halves stay visible.
        block[off:off+size] = b"".join(palette[(i+j)%len(palette)].to_bytes(lane, "little")
                                      for j in range(size//lane))
        out.append(bytes(block))
    return out


def prior_seeds(entry, seed, stack, weekly, symbols, layout):
    """Exactly the reviewed #59 inputs, before the rounding-boundary extension."""
    legacy = legacy_seeds(entry, seed, stack, weekly, symbols, layout)
    extra = default_inputs(entry, stack, layout)
    if not extra:
        return legacy
    end = len(legacy)-tail_inputs(seed, weekly)
    entry["added_fixed_start"] = end
    return legacy[:end] + extra + legacy[end:]


def scalar_qc_cases(entry, first, layout):
    # Equal clamped results on either side of the saturation threshold.
    # Keep the ignored upper lanes nonzero and vary the incoming sticky bit.
    word, op = int(entry["word"], 16), entry["form"]
    if word >> 24 in (0x5e, 0x7e) and op in ("sqdmulh", "sqrdmulh"):
        width = 8 << (word >> 22 & 3)
        minimum = 1 << (width-1)
        pairs = ((minimum, minimum), (minimum, minimum+1))
    elif word >> 24 in (0x5f, 0x7f) and op in ("sqrshrn", "uqrshrn"):
        imm = word >> 16 & 127
        width = 1 << imm.bit_length()
        shift = width - imm
        limit = 1 << (width//2 - int(op == "sqrshrn"))
        threshold = (2*limit-1) << (shift-1)
        pairs = ((threshold-1, None), (threshold, None))
    else:
        return []
    out = []
    for a, b in pairs:
        for qc in (0, 1 << 27):
            block = bytearray(first)
            put(block, layout, "FPSR", qc | 0x91)
            put(block, layout, "FPCR", 0)
            for reg, value in ((word >> 5 & 31, a), (word >> 16 & 31, b)):
                if value is not None:
                    poison = ((1 << 128) - 1) ^ ((1 << width) - 1)
                    put(block, layout, f"V{reg}", poison | value)
            out.append(bytes(block))
    return out


def seeds(entry, seed, stack, weekly, symbols, layout):
    prior = prior_seeds(entry, seed, stack, weekly, symbols, layout)
    tail = tail_inputs(seed, weekly)
    end = len(prior)-tail
    added = rounding_cases(entry, prior[0], layout)
    if added:
        entry["rounding_fixed_start"] = end
    added += scalar_qc_cases(entry, prior[0], layout)
    suffix = prior[end:]
    if weekly and "added_fixed_start" in entry:
        # Only the dedicated weekly tail changes. Preserve all operand bytes,
        # status inputs, RNG draws and all fixed/replay witness inputs.
        for i in range(0, len(suffix), 2):
            refreshed = bytearray(suffix[i])
            put(refreshed, layout, "FPCR", 0)
            suffix[i] = bytes(refreshed)
    if entry.get("key") in ("0e217800", "4e217800"):  # FCVTL/FCVTL2 in place
        # Under AHP even the exponent-31 patterns are finite. Use different
        # values in the opposite half to catch a reversed lane selection.
        start = layout["V0"] + (8 if entry["word"] == "4e217800" else 0)
        for lanes in ((0x7c00, 0xfc01, 0x7fff, 0xffff), (1, 0x8001, 0x7bff, 0xfc00)):
            for dn in (0, 1 << 25):
                for fz16 in (0, 1 << 19):
                    block = bytearray(prior[0])
                    put(block, layout, "FPCR", (1 << 26) | dn | fz16)
                    block[layout["V0"]:layout["V0"]+16] = b"\x01\x7c" * 8
                    block[start:start+8] = b"".join(x.to_bytes(2, "little") for x in lanes)
                    added.append(bytes(block))
    return prior[:end] + added + suffix


def negative_offsets(entry, layout):
    d = int(entry["word"], 16) & 31
    # Mutations are independent; flipping both in one run would not prove
    # that each field is actually checked. QC is bit 27 in little endian.
    return ((f"V{d} upper lane", layout[f"V{d}"] + 12, 0x80, f"V{d}"),
            ("FPSR.QC", layout["FPSR"] + 3, 0x08, "FPSR"))

# A mismatch is counted as a NaN representation difference only for bytes
# written with actual floating-point result semantics. Integer results/masks,
# bitwise moves, preserved/cleared high lanes and unknown encodings are data,
# even when their bits happen to be a valid NaN.
FLOAT_RESULTS = set("""
    bfcvtn bfcvtn2 bfdot bfmlalb bfmlalt bfmmla fabd fabs fadd faddp famax famin
    fcadd fcmla fcvt fcvtl fcvtl2 fcvtn fcvtn2 fcvtxn fcvtxn2 fdiv fdot fmax
    fmaxnm fmaxnmp fmaxnmv fmaxp fmaxv fmin fminnm fminnmp fminnmv fminp fminv
    fmla fmlal fmlal2 fmlalb fmlalltb fmlalltt fmlalt fmls fmlsl fmlsl2 fmadd fmsub fnmadd fnmsub fnmul fmul
    fmulx fneg frecpe frecps frint32x frint32z frint64x frint64z frinta frinti
    frintm frintn frintp frintx frintz frsqrte frsqrts fscale fsqrt fsub scvtf ucvtf
""".split())
RESULT_ARRANGEMENT = re.compile(r"^[a-z0-9]+\s+(?:v(\d+)\.(\d+)([hsd])|([hsd])(\d+))\s*(?:,|$)")


def severity_lanes(entry):
    op=entry["form"]
    if op not in FLOAT_RESULTS:
        return {}
    result=RESULT_ARRANGEMENT.match(entry["asm"].lower())
    if result is None:
        return {}  # No guessed FP8/undefined arrangement.
    if result[1] is not None:
        reg,count,kind=int(result[1]),int(result[2]),result[3]
    else:
        reg,count,kind=int(result[5]),1,result[4]
    size=BITS[kind]//8
    if count*size>16 or not 0<=reg<32:
        return {}
    # The *2 forms below preserve the previously stored low half; changes
    # there cannot be explained by this operation's produced NaN payload.
    narrow_high=op in ("fcvtn2","fcvtxn2","bfcvtn2")
    if narrow_high and count*size!=16:
        return {}
    first=8 if narrow_high else 0
    widths=[(off,size,"bf16") if op in ("bfcvtn","bfcvtn2") else (off,size)
            for off in range(first,count*size,size)]
    return {f"V{reg}":widths}


def severity_consumers(entry,blob,expected,actual,layout):
    """Return only explicitly proven bit/arithmetic propagation in our chain.

    This is informational classification, not a change to the bit comparator.
    For each side, EOR and integer ADDP must exactly equal the captured result
    of the primary operation with the original independent source bytes.
    """
    lanes=severity_lanes(entry)
    if len(lanes)!=1 or not entry["key"].endswith("-chain"):
        return set()
    name=next(iter(lanes))
    d=int(name[1:]); other=(d+1)&31; last=(d+2)&31
    chain=entry.get("chain")
    if not isinstance(chain,(tuple,list)) or tuple(chain[:2])!=(
            f"eor v{other}.16b,v{other}.16b,v{d}.16b",
            f"addp v{last}.4s,v{other}.4s,v{d}.4s"):
        return set()
    a,b=f"V{other}",f"V{last}"

    def value(record,reg):
        off,size=layout.offset[reg]
        return record[off:off+size]

    def xor(x,y):
        return bytes(i^j for i,j in zip(x,y))

    def pairwise(a,b):
        return b"".join(((int.from_bytes(v[i:i+4],"little")+
                          int.from_bytes(v[i+4:i+8],"little"))&0xffffffff).to_bytes(4,"little")
                         for v in (a,b) for i in (0,8))

    base=value(blob,a)
    ex_d,ac_d=value(expected,name),value(actual,name)
    ex_a,ac_a=xor(base,ex_d),xor(base,ac_d)
    if value(expected,a)!=ex_a or value(actual,a)!=ac_a:
        return set()
    derived={a}
    if (value(expected,b)==pairwise(ex_a,ex_d) and
            value(actual,b)==pairwise(ac_a,ac_d)):
        derived.add(b)
    return derived
