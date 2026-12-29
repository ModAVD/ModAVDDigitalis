# SPDX-License-Identifier: Apache-2.0
"""Choose ordinary arithmetic do/do-not-take branch samples; record actual edges."""
from itertools import product

MASK=(1<<64)-1


def taken(nzcv,cc):
    n,z,c,v=(bool(nzcv&(1<<k)) for k in (3,2,1,0))
    yes=(z,c,n,v,c and not z,n==v,n==v and not z,True)[cc//2]
    return int(not yes if cc&1 and cc!=15 else yes)


def flags(p,a,b,initial):
    """The finite set of ordinary arithmetic producers used by flagchains."""
    width=64 if p>>31 else 32
    mask=(1<<width)-1
    sign=1<<(width-1)
    a&=mask
    b&=mask
    op=p&0x7fffffff
    if op in (0x72000020,0x72400020,0x6a020020,0x6a220020):
        r=a & (1 if op in (0x72000020,0x72400020) else
               b if op==0x6a020020 else ~b)
        return (8 if r&sign else 0)|(4 if r==0 else 0)
    sub=bool(op&(1<<30))
    base=op&~(1<<30)
    carry=1 if sub else 0
    if base==0x31000420:
        b=1
    elif base==0x2b224020:
        b&=0xffffffff
    elif base==0x3a020020:
        carry=(initial>>1)&1
    elif base in (0x3a42002a,0x3a42082a):
        if not initial&4:return p&15
        if base==0x3a42082a:b=2
    elif base!=0x2b020020:
        raise ValueError(f"unmodeled branch flag producer {p:08x}")
    rhs=(~b&mask) if sub else b
    u=a+rhs+carry
    signed=lambda x:x-(1<<width) if x&sign else x
    s=signed(a)+signed(rhs)+carry
    r=u&mask
    return ((8 if r&sign else 0)|(4 if r==0 else 0)|
            (2 if u>mask else 0)|(1 if not -sign<=s<sign else 0))


def producer(entry):
    chain=entry.get("chain")
    return chain.get("producer") if isinstance(chain,dict) else None


def read64(record,layout,name):
    at,size=layout.offset[name]
    return int.from_bytes(record[at:at+size],"little")


def expected_edge(entry,blob,layout):
    p=producer(entry)
    return taken(flags(p,read64(blob,layout,"X1"),read64(blob,layout,"X2"),
                       read64(blob,layout,"NZCV")>>28),int(entry["word"],16)&15)


def targeted(entry,fixed,layout):
    """Keep every canonical input. Append only missing outcomes, if reachable
    by a deterministic finite ordinary operand search, before any random tail.
    """
    p=producer(entry)
    if p is None:return []
    missing={0,1}-{expected_edge(entry,b,layout) for b in fixed}
    if not missing:return []
    width=64 if p>>31 else 32
    sign=1<<(width-1)
    m=(1<<width)-1
    vals=tuple(dict.fromkeys((0,1,2,3,sign-2,sign-1,sign,sign+1,m-1,m,
                              0x7fffffff,0x80000000,0xffffffff,0x100000000,MASK)))
    added=[]
    cc=int(entry["word"],16)&15
    for a,b,nzcv in product(vals,vals,range(16)):
        edge=taken(flags(p,a,b,nzcv),cc)
        if edge not in missing:continue
        sample=bytearray(fixed[0])
        for name,value in (("X1",a),("X2",b),("NZCV",nzcv<<28)):
            at,size=layout.offset[name]
            sample[at:at+size]=value.to_bytes(size,"little")
        added.append(bytes(sample))
        missing.remove(edge)
        if not missing:break
    return added


def unreachable_reason(p, cc, missing):
    """Use architectural arithmetic restrictions, not a finite search miss."""
    if not missing:
        return ""
    if cc>=14:
        return "AL/NV always takes the branch"
    op=p&0x7fffffff
    if op in (0x6a020020,0x6a220020):
        possible=(0,4,8)  # ANDS/BICS: N and Z from result, C=V=0.
        reason="architecturally unreachable: ANDS/BICS always clear C and V"
    elif op in (0x72000020,0x72400020):
        possible=(0,4)  # ANDS #1: result 0/1, N=C=V=0.
        reason="architecturally unreachable: ANDS #1 always clears N (also C and V)"
    elif op==0x31000420:
        possible=(0,8,9,6)  # ADDS #1: carry occurs only at wrap to zero.
        reason="architecturally unreachable: ADDS #1 cannot have C=1 and Z=0"
    else:
        return "other edge not reached by deterministic operand/NZCV search (not counted)"
    if {0,1}-{taken(f,cc) for f in possible}==missing:
        return reason
    return "other edge not reached by deterministic operand/NZCV search (not counted)"


def disposition(entry, edges):
    """Independently verify architecture exemptions; prose proves nothing."""
    p=producer(entry)
    cc=int(entry["word"],16)&15
    if not edges or edges.get("producer")!=f"{p:08x}" or edges.get("condition")!=cc:
        return "invalid"
    observed=set(edges.get("observed",()))
    missing=set(edges.get("missing",()))
    if (edges.get("expected")!=edges.get("observed") or not observed or
            observed|missing!={0,1} or observed&missing):
        return "invalid"
    reason=edges.get("reason", "")
    if not missing:
        return "complete" if not reason else "invalid"
    if cc>=14:
        # AL/NV are unconditionally taken, not missed conditional outcomes.
        return "unconditional" if observed=={1} and reason=="AL/NV always takes the branch" else "invalid"
    calculated=unreachable_reason(p,cc,missing)
    if reason!=calculated:
        return "invalid"
    if calculated in ("architecturally unreachable: ANDS/BICS always clear C and V",
                      "architecturally unreachable: ANDS #1 always clears N (also C and V)",
                      "architecturally unreachable: ADDS #1 cannot have C=1 and Z=0"):
        return "architectural"
    return "unproven"


def read_search_baseline(path):
    rows=set()
    for line in path.read_text().splitlines():
        if not line or line.startswith(("#","key\t")):
            continue
        key,mode,missing=line.split("\t")
        if (key,mode,missing) in rows or missing not in ("0","1"):
            raise ValueError(f"invalid duplicate branch search baseline: {line}")
        rows.add((key,mode,missing))
    return rows


def new_search_misses(current,baseline):
    # Compare identities, not just totals (a new miss cannot cancel an old fix).
    return set(current)-set(baseline)


def receipt(entry,blobs,raw,layout):
    """Read the actual landing slot for each formal input, not a planned count."""
    p=producer(entry)
    if p is None:return None
    if len(raw)!=len(blobs)*layout.size:raise ValueError("incomplete branch coverage record")
    expected=set()
    observed=set()
    for i,blob in enumerate(blobs):
        want=expected_edge(entry,blob,layout)
        got=read64(raw[i*layout.size:(i+1)*layout.size],layout,"padding")
        if got!=want:raise ValueError(f"{entry['key']} input {i}: expected edge {want}, actual {got}")
        expected.add(want)
        observed.add(got)
    cc=int(entry["word"],16)&15
    missing={0,1}-observed
    reason=unreachable_reason(p,cc,missing)
    return {"producer":f"{p:08x}","condition":cc,"expected":sorted(expected),
            "observed":sorted(observed),"missing":sorted(missing),"reason":reason}
