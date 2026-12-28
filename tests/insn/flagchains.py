# SPDX-License-Identifier: Apache-2.0
"""Flag producer/consumer families; preserve adjacent consumers before any use of data."""

CONDITIONS=("eq","ne","cs","cc","mi","pl","vs","vc",
            "hi","ls","ge","lt","gt","le","al","nv")


def producers():
    for sf in (0,1<<31):
        for sub in (0,1<<30):
            # ADD/SUB immediate, shifted, extended and carry, each S=1.
            yield sf|0x31000420|sub
            yield sf|0x2b020020|sub
            yield sf|0x2b224020|sub
            yield sf|0x3a020020|sub
        # ANDS immediate (N=sf), ANDS/BICS shifted.
        yield sf|0x72000020|((sf>>31)<<22)
        yield sf|0x6a020020
        yield sf|0x6a220020
        for neg in (0,1<<30):
            # CCMN/CCMP, register and immediate, condition EQ, NZCV=10.
            yield sf|0x3a42002a|neg
            yield sf|0x3a42082a|neg


def chains():
    """Each flag-producing operation/form/width meets all specified consumers.

    Conditions 14 and 15 are included as encodings, not assembler aliases that
    might reject NV. The tested producer uses registers one and two; consumers
    use those same inputs so the pairwise seed array exercises their operands.

    The lite translator hands the host carry straight to ADC/SBC only when the
    consumer sets flags itself or the flags die after it; otherwise it stores
    them first. ADCS/SBCS and the "-dead" variants (CMP overwrites NZCV later)
    reach the direct path, plain ADC/SBC the stored one.
    """
    for word in producers():
        sf=word&(1<<31)
        key=f"{word:08x}"
        entries=[("adc",sf|0x1a020023),("sbc",sf|0x5a020023),
                 ("adc-dead",sf|0x1a020023),("sbc-dead",sf|0x5a020023),
                 ("adcs",sf|0x3a020023),("sbcs",sf|0x7a020023)]
        for cond,name in enumerate(CONDITIONS):
            entries.extend((
                ("csel-"+name,sf|0x1a820023|cond<<12),
                ("csinc-"+name,sf|0x1a820423|cond<<12),
                ("ccmp-"+name,sf|0x7a420025|cond<<12),
            ))
        for consumer,inst in entries:
            for gap,between in (("adjacent",()),("mov",("mov x22,x23",)),
                                 ("writeback",("eor x22,x22,x23",))):
                # Dependent arithmetic follows the consumer, never precedes it.
                after=("adc x26,x26,x27",) if consumer.startswith("ccmp-") else ("eor x25,x25,x3",)
                if consumer.endswith("-dead"): after+=("cmp x25,x26",)
                body=(*between,f".inst 0x{inst:08x}",*after)
                yield key+"-chain-"+consumer+"-"+gap,key,body
