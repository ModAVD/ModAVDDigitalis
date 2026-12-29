# SPDX-License-Identifier: Apache-2.0
"""Finite arithmetic input selection and non-gating rounding diagnostics.

Exact integer/Fraction arithmetic chooses halfway witnesses. Neither these
calculations nor the optional hypotheses replace the ARM/QEMU value oracle.
"""
from dataclasses import dataclass
from fractions import Fraction
from functools import lru_cache
import re


# (stored width, fraction bits, exponent bias)
FORMATS = {16: (16, 10, 15), 32: (32, 23, 127), 64: (64, 52, 1023)}
BF16 = (16, 7, 127)
BITS = {"b": 8, "h": 16, "s": 32, "d": 64, "w": 32, "x": 64}
OPERAND = re.compile(r"(?<!\w)(?:v(\d+)\.(\d*)([bhsd])(?:\[(\d+)\])?|([hsdwx])(\d+|zr))(?!\w)")


def pow2(e):
    return Fraction(1 << e) if e >= 0 else Fraction(1, 1 << -e)


def exponent(value):
    e = value.numerator.bit_length() - value.denominator.bit_length()
    return e - (value < pow2(e))


def nearest_integer(value):
    q, r = divmod(value.numerator, value.denominator)
    return q + (2*r > value.denominator or (2*r == value.denominator and q & 1))


def encode(value, fmt):
    """Finite rational -> RN-even raw bits; only input selection/hypotheses."""
    width, frac, bias = fmt
    value = Fraction(value)
    sign = (1 << (width-1)) if value < 0 else 0
    v = abs(value)
    if not v:
        return sign
    e = exponent(v)
    emin, emax = 1-bias, bias
    inf = (2*bias+1) << frac
    if e > emax:
        return sign | inf
    q = nearest_integer(v / pow2(max(e, emin)-frac))
    if e < emin:
        return sign | q  # includes the carry into the smallest normal
    if q == 1 << (frac+1):
        e += 1
        q >>= 1
    if e > emax:
        return sign | inf
    return sign | ((e+bias) << frac) | (q - (1 << frac))


def decode(raw, fmt):
    width, frac, bias = fmt
    sign = -1 if raw >> (width-1) else 1
    mantissa = raw & ((1 << frac)-1)
    e = (raw >> frac) & (2*bias+1)
    if e == 2*bias+1:
        raise ValueError("nonfinite hypothesis intermediate")
    if e:
        mantissa |= 1 << frac
    return sign * mantissa * pow2((e-bias if e else 1-bias)-frac)


def rounded(value, fmt):
    return decode(encode(value, fmt), fmt)


def exact(value, fmt):
    raw = encode(value, fmt)
    assert decode(raw, fmt) == value, "input is not exactly representable"
    return raw


@dataclass(frozen=True)
class Operand:
    register: str | None
    width: int
    lanes: int = 1
    index: int | None = None


@dataclass(frozen=True)
class Probe:
    values: tuple
    kind: str
    direct: int | None = None
    alternate: int | None = None
    alternative: str = ""
    extra_hypotheses: tuple = ()


def operands(entry):
    asm = entry.get("asm", "").lower().split("//", 1)[0].split(";", 1)[0]
    words = asm.split(None, 1)
    if len(words) != 2 or words[0].startswith("."):
        return "", (), 0
    args = []
    for m in OPERAND.finditer(words[1]):
        if m[1] is not None:
            args.append(Operand("V"+m[1], BITS[m[3]], int(m[2] or 1),
                                int(m[4]) if m[4] is not None else None))
        else:
            bank = "X" if m[5] in "wx" else "V"
            args.append(Operand(None if m[6] == "zr" else bank+m[6], BITS[m[5]]))
    fbits = re.search(r"#(0x[0-9a-f]+|[0-9]+)\b", words[1])
    return words[0], tuple(args), int(fbits[1], 16 if fbits[1].startswith("0x") else 10) if fbits else 0


def alternative_probe(values, kind, value, dest, mids):
    direct = encode(value, dest)
    for name, fmt in mids:
        try:
            staged = encode(rounded(value, fmt), dest)
        except ValueError:
            continue
        if direct != staged:
            return Probe(tuple(values), kind, direct, staged, name)
    return Probe(tuple(values), kind)


@lru_cache(maxsize=None)
def integer_palette(source, dest_width, signed, fbits):
    """Target ULP halfway values before integer->FP conversion and scaling."""
    dest = FORMATS[dest_width]
    _, frac, bias = dest
    p = frac+1
    max_exp = min(source-(2 if signed else 1), fbits+bias-1)
    min_exp = max(p, fbits+1-bias)
    if min_exp > max_exp:
        return ()  # every finite normal integer conversion is exact in this range
    # Extra exponents put +/-1 integer neighbours inside a hypothetical
    # wider intermediate's rounding interval, not merely at the first tie.
    intermediates = [("via-FP32", FORMATS[32]), ("via-FP64", FORMATS[64])]
    intermediates = [(name, f) for name, f in intermediates if f[1] > frac]
    exponents = {min_exp}
    for _, f in intermediates:
        e = max(min_exp, f[1]+2)
        if e <= max_exp:
            exponents.add(e)
    # Cover high-bit unsigned inputs as ordinary positive integers; unsigned
    # conversion has no negative operands. Signed variants exercise both signs.
    exponents.add(max_exp)
    mask = (1 << source)-1
    probes = {}
    for e in sorted(exponents):
        ulp = 1 << (e-frac)
        for odd in (0, 1):
            halfway = (1 << e) + (2*odd+1)*(ulp//2)
            for sign in ((1, -1) if signed else (1,)):
                for delta in (-1, 0, 1):
                    value = sign*(halfway+delta)
                    raw = value & mask
                    label = f"integer-{'odd' if odd else 'even'}-lower-{delta:+d}"
                    probes[raw] = alternative_probe((raw,), label, Fraction(value)*pow2(-fbits),
                                                   dest, intermediates)
    return tuple(probes.values())


@lru_cache(maxsize=None)
def narrow_palette(op, source, dest_width):
    if source not in FORMATS or dest_width not in FORMATS or source <= dest_width:
        return ()
    src = FORMATS[source]
    dest = BF16 if op.startswith("bf") else FORMATS[dest_width]
    if src[1] <= dest[1]:
        return ()
    mids = []
    if source > 32 and dest[1] < FORMATS[32][1]:
        mids.append(("via-FP32", FORMATS[32]))
    if op.startswith("bf") and source == 32:
        mids.append(("via-FP16", FORMATS[16]))
    elif source==64 and dest_width==32:
        # No standard binary precision lies between these two formats. This
        # mathematical reduced-precision hypothesis is explicit, not a claim
        # that a real intermediate format or implementation route exists.
        mids.append(("via-p40-hypothetical", (48,39,127)))
    elif source==32 and dest_width==16:
        mids.append(("via-p16-hypothetical", (24,15,127)))
    result = []
    # #67 already covers the exact neighbours near 1. Adjacent normal
    # exponent bands distinguish staged rounding without replacing that prefix.
    for e in (-2, 2):
        one = (src[2]+e) << src[1]
        step = 1 << (src[1]-dest[1]-1)
        for odd in (0, 1):
            center = one+(2*odd+1)*step
            for sign in (0, 1 << (source-1)):
                for delta in (-1, 0, 1):
                    raw = sign | (center+delta)
                    label = f"narrow-{'odd' if odd else 'even'}-lower-{delta:+d}"
                    if op.startswith("fcvtxn"):
                        # Round-to-odd is not an RN-even hypothesis.
                        result.append(Probe((raw,), "narrow-round-to-odd-neighbour"))
                    else:
                        result.append(alternative_probe((raw,), label, decode(raw, src), dest, mids))
    return tuple(result)


def half_arithmetic(op, values):
    a, b = values
    return {"fadd": lambda: a+b, "fsub": lambda: a-b,
            "fmul": lambda: a*b, "fmulx": lambda: a*b,
            "fdiv": lambda: a/b}[op]()


@lru_cache(maxsize=None)
def near_product_or_ratio(op):
    """Build deterministic rational neighbours of both half destination ties."""
    fmt = FORMATS[16]
    u = pow2(-10)
    out = []
    for odd in (0, 1):
        midpoint = 1 + Fraction(2*odd+1, 2)*u
        nearest = {}
        for a_int in range(1024, 2048):
            a = Fraction(a_int, 1024)
            b_goal = a/midpoint if op == "fdiv" else midpoint/a
            b0 = encode(b_goal, fmt)
            for raw_b in (b0-1, b0, b0+1):
                b = decode(raw_b, fmt)
                result = a/b if op == "fdiv" else a*b
                delta = result-midpoint
                side = (delta > 0) - (delta < 0)
                if side not in nearest or abs(delta) < nearest[side][0]:
                    nearest[side] = (abs(delta), a, b)
        for _, a, b in nearest.values():
            for sign in (1, -1):
                x = sign*a
                raw = (exact(x, fmt), exact(b, fmt))
                out.append(alternative_probe(raw, "half-rational-neighbour", half_arithmetic(op, (x,b)),
                                               fmt, [("via-FP32", FORMATS[32])]))
    return tuple(out)


def square_root_bits(value, fmt):
    """RN sqrt of a positive rational; compare squared representable midpoints."""
    lo, hi = 0, ((2*fmt[2]+1) << fmt[1])-1
    while hi-lo>1:
        mid = (lo+hi)//2
        if decode(mid, fmt)**2 <= value:
            lo = mid
        else:
            hi = mid
    midpoint = (decode(lo, fmt)+decode(hi, fmt))/2
    return hi if value > midpoint**2 or (value == midpoint**2 and lo&1) else lo


@lru_cache(maxsize=None)
def half_palette(op):
    fmt = FORMATS[16]
    extra = []
    if op in ("fmul", "fmulx", "fdiv"):
        extra.extend(near_product_or_ratio(op))
        # Also stress halfway into the first two subnormal H results. The
        # operands stay finite, with one representable source-neighbour step.
        for odd in (0,1):
            if op=="fdiv":
                a=(2*odd+1)*pow2(-24)
                center=exact(Fraction(2),fmt)
            else:
                a=pow2(-14)
                center=exact((2*odd+1)*pow2(-11),fmt)
            for raw in (center-1,center,center+1):
                for sign in (1,-1):
                    x,b=sign*a,decode(raw,fmt)
                    extra.append(alternative_probe((exact(x,fmt),exact(b,fmt)),"half-subnormal-neighbour",
                                 half_arithmetic(op,(x,b)),fmt,[("via-FP32",FORMATS[32])]))
        return tuple(extra)
    if op == "fsqrt":
        for odd in (0, 1):
            midpoint = 1 + Fraction(2*odd+1, 2)*pow2(-10)
            center = encode(midpoint**2, fmt)
            for raw in (center-1, center, center+1):
                value = decode(raw, fmt)
                direct = square_root_bits(value, fmt)
                staged = encode(decode(square_root_bits(value, FORMATS[32]), FORMATS[32]),fmt)
                extra.append(Probe((raw,), "half-sqrt-neighbour", direct, staged, "via-FP32")
                             if direct != staged else Probe((raw,), "half-sqrt-neighbour"))
        return tuple(extra)
    if op in ("fadd", "fsub"):
        for odd in (0, 1):
            a = 1+odd*pow2(-10)
            center = exact(pow2(-11), fmt)
            for raw in (center-1, center, center+1):
                for sign in (1,-1):
                    x, b = sign*a, signed_rhs(sign, decode(raw,fmt), op=="fsub")
                    extra.append(alternative_probe((exact(x,fmt), exact(b,fmt)), "half-add-sub-neighbour",
                                 half_arithmetic(op,(x,b)),fmt,[("via-FP32",FORMATS[32])]))
        # Finite operands on either side of the RN overflow threshold.
        center=exact(Fraction(16),fmt)
        for raw in (center-1,center,center+1):
            for sign in (1,-1):
                x,b=sign*Fraction(65504),signed_rhs(sign,decode(raw,fmt),op=="fsub")
                extra.append(alternative_probe((exact(x,fmt),exact(b,fmt)),"half-overflow-neighbour",
                             half_arithmetic(op,(x,b)),fmt,[("via-FP32",FORMATS[32])]))
        return tuple(extra)
    return ()


def signed_rhs(sign, value, subtract):
    return (-sign if subtract else sign)*value


def fused_hypothesis(raw, width, acc_sign, product_sign):
    fmt=FORMATS[width]
    acc,a,b=(decode(v,fmt) for v in raw)
    value=acc_sign*acc+product_sign*a*b
    direct=encode(value,fmt)
    separate=encode(acc_sign*acc+product_sign*rounded(a*b,fmt),fmt)
    if width==16:
        via=encode(rounded(value,FORMATS[32]),fmt)
        if via!=direct:
            return Probe(raw,"fused-half-midpoint",direct,via,"via-FP32")
    if separate!=direct:
        return Probe(raw,"fused-cancellation",direct,separate,"rounded-product")
    return Probe(raw,"fused-neighbour")


@lru_cache(maxsize=None)
def fused_palette(op, width):
    fmt = FORMATS[width]
    u = pow2(-fmt[1])
    pairs = []
    if op in ("frecps", "frsqrts"):
        base = 2 if op == "frecps" else 3
        scale = 1 if op == "frecps" else 2
        for a,b in ((1+u,2-2*u),(1+u,3-2*u),(1+u,3-4*u),(1+3*u,1+3*u)):
            value = (base-a*b)/scale
            direct, separate = encode(value,fmt), encode((base-rounded(a*b,fmt))/scale,fmt)
            raw = (exact(a,fmt),exact(b,fmt))
            if direct != separate:
                pairs.append(Probe(raw,"reciprocal-step-cancellation",direct,separate,"rounded-product"))
            else:
                pairs.append(Probe(raw,"reciprocal-step-neighbour"))
        return tuple(pairs)
    # Logical order is accumulator, multiplicand, multiplier. Both signs
    # provide cancellation for add/subtract and complex-rotation arrangements.
    candidates = [(Fraction(-1),1+u,1-u),(Fraction(1),1+u,1-u),
                  (-(1+2*u),1+u,1+u),(1+2*u,1+u,1+u),
                  (1+u,1+u,-1+u),(1+u,-1+u,1+u),
                  (1+u,1+u,1-u),(1+u,1-u,1+u),
                  (1+3*u,1+3*u,1+3*u),(1+u,1+u,1+u)]
    if width == 16:
        # 1.5*(1+u) is exactly a half-format midpoint; the smallest half
        # subnormal moves it by half an FP32 ULP. RN-even via FP32 can
        # erase that contribution before narrowing, unlike one rounding.
        tiny = pow2(-24)
        candidates += [(tiny, Fraction(3,2),1+u),(-tiny,Fraction(3,2),1+u)]
    for acc,a,b in candidates:
        raw = tuple(exact(v,fmt) for v in (acc,a,b))
        if op=="fcmla":
            # Complex rotation hypotheses are resolved per destination lane.
            pairs.append(Probe(raw,"complex-fused-cancellation"))
        else:
            signs={"fmla":(1,1),"fmadd":(1,1),"fmls":(1,-1),"fmsub":(1,-1),
                   "fnmadd":(-1,-1),"fnmsub":(-1,1)}[op]
            pairs.append(fused_hypothesis(raw,width,*signs))
    return tuple(dict.fromkeys(pairs))


def probes(entry):
    op,args,fbits = operands(entry)
    if len(args)<2 or args[0].register is None:
        return (), (), ()
    dst, srcs = args[0], args[1:]
    src = srcs[0]
    if op in ("scvtf","ucvtf") and dst.width in FORMATS and src.width in FORMATS:
        return dst,(src,),integer_palette(src.width,dst.width,op=="scvtf",fbits)
    if op in ("fcvt","fcvtn","fcvtn2","fcvtxn","fcvtxn2","bfcvt","bfcvtn","bfcvtn2"):
        if op.endswith("2"):
            dst = Operand(dst.register,dst.width,src.lanes,dst.lanes-src.lanes)
        return dst,(src,),narrow_palette(op,src.width,dst.width)
    if dst.width == 16 and op in ("fadd","fsub","fmul","fmulx","fdiv","fsqrt"):
        palette=half_palette(op)
        return dst,srcs[:1 if op=="fsqrt" else 2],palette
    if dst.width in FORMATS and op in ("fmla","fmls","fcmla","fmadd","fmsub","fnmadd","fnmsub","frecps","frsqrts"):
        if op in ("frecps","frsqrts"):
            roles=srcs[:2]
        elif op in ("fmadd","fmsub","fnmadd","fnmsub") and len(srcs)==3:
            roles=(srcs[2],srcs[0],srcs[1])
        elif op in ("fmla","fmls","fcmla") and len(srcs)>=2:
            roles=(dst,srcs[0],srcs[1])
        else:
            return (),(),()
        if any(r.width != dst.width for r in roles):
            return (),(),()
        return dst,roles,fused_palette(op,dst.width)
    return (),(),()


def hypotheses(probe):
    """The legacy primary hypothesis, followed by any distinct refinements."""
    primary = ((probe.alternative, probe.direct, probe.alternate),) if probe.alternate is not None else ()
    return primary + probe.extra_hypotheses


def refinement_probe(raw, kind, value, fmt, alternatives):
    """Record every distinguishable arithmetic candidate, never an oracle."""
    direct = encode(value, fmt)
    differences = []
    for name, result in alternatives:
        candidate = encode(result, fmt)
        if candidate != direct:
            differences.append((name, direct, candidate))
    if not differences:
        return Probe(raw, kind)
    name, direct, other = differences[0]
    return Probe(raw, kind, direct, other, name, tuple(differences[1:]))


@lru_cache(maxsize=None)
def integer_half_refinement(source, signed, fbits):
    """Finite/overflow boundary and subnormal integer-scaled midpoints.

    The integer source range, not a rounded floating surrogate, determines
    whether an exact midpoint is expressible. A source width may preclude it.
    """
    lo = -(1 << (source-1)) if signed else 0
    hi = (1 << (source-(1 if signed else 0)))-1
    mask = (1 << source)-1
    fmt = FORMATS[16]
    out = {}
    values = [(v << fbits, "half-overflow-integer") for v in (65519,65520,65521)]
    if fbits >= 25:
        # Half subnormal spacing is 2^-24, including the first normal
        # boundary. Midpoint numerator is odd, scaled exactly to an integer.
        for lower in (0,1,1022,1023):
            center = (2*lower+1) << (fbits-25)
            for delta in (-1,0,1):
                values.append((center+delta, f"half-subnormal-integer-{lower}-{delta:+d}"))
    for v, label in values:
        for sign in ((1,-1) if signed else (1,)):
            n = sign*v
            if lo <= n <= hi:
                raw = n & mask
                out[raw] = alternative_probe((raw,), label, Fraction(n)*pow2(-fbits),
                                            fmt, [("via-FP32",FORMATS[32]),("via-FP64",FORMATS[64])])
    return tuple(out.values())


def step_value(op, a, b):
    base, scale = (2,1) if op=="frecps" else (3,2)
    return (base-a*b)/scale


def step_refined_hypotheses(op, raw, width, kind):
    fmt = FORMATS[width]
    a,b = (decode(v,fmt) for v in raw)
    value = step_value(op,a,b)
    # A wider rounded fused value is not a separately rounded product.
    alternatives = []
    if width in (16,32):
        mid = width*2
        alternatives.append((f"via-FP{mid}",rounded(value,FORMATS[mid])))
    try:
        base,scale = (2,1) if op=="frecps" else (3,2)
        alternatives.append(("rounded-product",(base-rounded(a*b,fmt))/scale))
    except ValueError:
        pass
    return refinement_probe(raw,kind,value,fmt,alternatives)


@lru_cache(maxsize=None)
def step_refinement(op,width):
    """Construct exact witnesses above/below the nearest four result ties.

    In H, one product just above a power-of-two target is supplied by the
    independently specified finite examples. Scaling the second operand by
    a power of two carries it to the opposite-product-sign boundary exactly.
    The two other ties need a product just below 3 times a power of two:
    (1+2u)*(1-2u)*P = P*(1-4u^2). Each factor is an exact source value
    when P has significand 1.5. Adjacent representable second operands provide
    both sides of each midpoint. S has the latter construction for FP64.
    """
    if width not in (16,32):
        return ()
    fmt=FORMATS[width]
    base,scale=(2,1) if op=="frecps" else (3,2)
    center=exact(Fraction(base,scale),fmt)
    u=pow2(-fmt[1])
    out={}
    sign_bit=1<<(width-1)
    first_target=Fraction(base)-scale*(decode(center-1,fmt)+decode(center,fmt))/2
    for lower in (center-2,center-1,center,center+1):
        midpoint=(decode(lower,fmt)+decode(lower+1,fmt))/2
        target=Fraction(base)-scale*midpoint
        magnitude=abs(target)
        if width==16 and lower in (center-1,center):
            a=decode(0x3c14,fmt)
            b=decode(0x0fd9 if op=="frecps" else 0x13d9,fmt)*magnitude/first_target
        elif lower in (center-2,center+1):
            a=1+2*u
            b=magnitude*(1-2*u)
        else:
            # No assertion about a staged match where no special S pair is
            # constructed; the two exact S candidates above do distinguish.
            continue
        a_raw=exact(a,fmt)
        b_center=exact(b,fmt)
        for b_abs in (b_center,b_center-1,b_center+1):
            b_raw=b_abs|(sign_bit if target<0 else 0)
            for mirror in (0,sign_bit):
                raw=(a_raw^mirror,b_raw^mirror)
                actual=step_value(op,*(decode(v,fmt) for v in raw))
                side=(actual>midpoint)-(actual<midpoint)
                kind=f"step-{'same' if target>0 else 'opposite'}-{'odd' if lower&1 else 'even'}-side-{side:+d}"
                out[raw]=step_refined_hypotheses(op,raw,width,kind)
        if target>0:
            # When the two physical source registers alias, distinct source
            # values cannot be installed. Equal-source neighbours are still
            # ordinary valid probes, with a staged hypothesis only if the
            # exact square construction actually distinguishes it.
            middle=square_root_bits(magnitude,fmt)
            for raw in (middle-1,middle,middle+1):
                for mirror in (0,sign_bit):
                    pair=(raw^mirror,raw^mirror)
                    out.setdefault(pair,step_refined_hypotheses(op,pair,width,"step-equal-source-neighbour"))
    return tuple(out.values())


def fused_refined_hypothesis(raw,width,acc_sign,product_sign):
    fmt=FORMATS[width]
    acc,a,b=(decode(v,fmt) for v in raw)
    value=acc_sign*acc+product_sign*a*b
    alternatives=[]
    if width in (16,32):
        mid=width*2
        alternatives.append((f"via-FP{mid}",rounded(value,FORMATS[mid])))
    alternatives.append(("rounded-product",acc_sign*acc+product_sign*rounded(a*b,fmt)))
    return refinement_probe(raw,"fused-refined-midpoint",value,fmt,alternatives)


@lru_cache(maxsize=None)
def fused_refinement(op,width):
    if op in ("frecps","frsqrts"):
        return step_refinement(op,width)
    if width not in (16,32):
        return ()
    fmt=FORMATS[width]
    u=pow2(-fmt[1])
    tiny=pow2(-FORMATS[width*2][1]-1)
    signs=(1,1) if op=="fcmla" else {
        "fmla":(1,1),"fmadd":(1,1),"fmls":(1,-1),"fmsub":(1,-1),
        "fnmadd":(-1,-1),"fnmsub":(-1,1)}[op]
    out=[]
    for increment in (1,3):
        # 1.5 * (1+u) is the odd-lower midpoint; 1.5 * (1+3u)
        # is even-lower. The tiny addend is half the next precision's ULP.
        for sign in (1,-1):
            for side in (-1,1):
                raw=tuple(exact(v,fmt) for v in
                          (sign*side*tiny*signs[0],sign*Fraction(3,2)*signs[1],1+increment*u))
                if op=="fcmla":
                    # Rotation changes the sign lane by lane; the complete
                    # set is evaluated from the actual source values below.
                    out.append(Probe(raw,"complex-fused-refined-midpoint"))
                else:
                    out.append(fused_refined_hypothesis(raw,width,*signs))
    return tuple(out)


def refinement_probes(entry):
    op,args,fbits=operands(entry)
    dst,roles,old=probes(entry)
    if not roles:
        return dst,roles,()
    if op in ("scvtf","ucvtf") and dst.width==16:
        palette=integer_half_refinement(roles[0].width,op=="scvtf",fbits)
    elif op in ("fmla","fmls","fcmla","fmadd","fmsub","fnmadd","fnmsub","frecps","frsqrts"):
        palette=fused_refinement(op,dst.width)
    else:
        return dst,roles,()
    # Existing inputs, including their order and original primary hypothesis,
    # are not rewritten. Append only new source tuples, independently of
    # the current registry or reference result.
    old_values={p.values for p in old}
    return dst,roles,tuple(p for p in palette if p.values not in old_values)

def append(entry, first, layout, boundary, *, refinement=False):
    """Return extra fixed probes only, with optional diagnostic by result lane."""
    if not refinement:
        entry.pop("double_rounding_witnesses",None)
    dst,roles,palette=(refinement_probes(entry) if refinement else probes(entry))
    mnemonic,_,rotation=operands(entry)
    if not palette or not roles or any(r.register is None for r in roles):
        return []
    cases=[]
    diagnostics=[]
    for i,probe in enumerate(palette):
        if len(probe.values)!=len(roles):
            continue
        block=bytearray(first)
        for name in ("FPCR","FPSR","NZCV"):
            off,n=layout.offset[name]
            block[off:off+n]=bytes(n)
        assigned={}
        conflict=False
        for j,r in enumerate(roles):
            off,n=layout.offset[r.register]
            size=r.width//8
            if len(roles)==1 and r.lanes>1 and r.index is None:
                # Rotated unary palette: every *actual* source lane sees
                # every integer/rounding input, including both tie parities.
                lane_values=[palette[(i+l)%len(palette)].values[0] for l in range(n//size)]
            elif r.index is not None:
                # Also covers both components of an indexed complex pair.
                lane_values=[probe.values[j]]*(n//size)
            else:
                lane_values=[probe.values[j]]*r.lanes
            for lane,raw in enumerate(lane_values):
                for k,byte in enumerate(raw.to_bytes(size,"little")):
                    at=off+lane*size+k
                    if at>=off+n:
                        raise ValueError("rounding probe exceeds its explicit operand width")
                    if at in assigned and assigned[at]!=byte:
                        conflict=True
                    assigned[at]=byte
        if conflict:
            continue  # physically aliased operands cannot have different bytes
        for at,byte in assigned.items():
            block[at]=byte
        if entry.get("key")==entry.get("word") and dst.register is not None:
            offset=dst.index or 0
            for lane in range(dst.lanes):
                witness=palette[(i+lane)%len(palette)] if len(roles)==1 and roles[0].lanes>1 else probe
                if mnemonic=="fcmla" and rotation in (0,90,180,270):
                    # With splatted complex inputs, the two selected products
                    # differ only by rotation sign. Reference values must
                    # agree before this diagnostic calls a staged match.
                    sign={0:(1,1),90:(-1,1),180:(-1,-1),270:(1,-1)}[rotation][lane%2]
                    resolver=fused_refined_hypothesis if refinement else fused_hypothesis
                    witness=resolver(probe.values,dst.width,1,sign)
                for alternative,direct,staged in hypotheses(witness):
                    if direct!=staged:
                        diagnostics.append((boundary+len(cases),dst.register,offset+lane,dst.width,
                                            witness.kind,alternative,direct,staged))
        cases.append(bytes(block))
    if diagnostics:
        prior=entry.get("double_rounding_witnesses",[]) if refinement else []
        entry["double_rounding_witnesses"]=prior+diagnostics
    return cases


def diagnose(entry, expected, actual, layout, source):
    """Only compare the measured reference/result to distinguishable hypotheses.

    This is descriptive evidence, never a pass/allowance or replacement oracle.
    """
    out=[]
    if source!="native+qemu":
        return out
    for case,reg,lane,width,kind,alternative,direct,staged in entry.get("double_rounding_witnesses",()):
        size=width//8
        base,reg_size=layout.offset[reg]
        if (direct==staged or lane<0 or (lane+1)*size>reg_size or case<0 or
                (case+1)*layout.size>len(expected) or len(expected)!=len(actual)):
            raise ValueError("invalid measured rounding-hypothesis lane receipt")
        offset=case*layout.size+base+lane*size
        e=int.from_bytes(expected[offset:offset+width//8],"little")
        a=int.from_bytes(actual[offset:offset+width//8],"little")
        result=("reference-other" if e!=direct else "direct" if a==direct else
                "alternative-match" if a==staged else "other")
        out.append({"case":case,"register":reg,"lane":lane,"width":width,"kind":kind,
                    "alternative":alternative,"direct":direct,"staged":staged,
                    "reference":e,"actual":a,"result":result})
    return out
