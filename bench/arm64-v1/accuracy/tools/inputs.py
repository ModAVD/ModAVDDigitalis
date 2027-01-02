"""Reconstruct the 48-byte input records from the original seeds."""


class Bits:
    def __init__(self, seed):
        self.s = seed

    def next(self):
        x = self.s
        x ^= x << 13 & 0xFFFFFFFF
        x ^= x >> 17
        x ^= x << 5 & 0xFFFFFFFF
        self.s = x
        return x


def make_inputs(kind, bits, n):
    rng = Bits(0x675124AB ^ bits)
    sign = 1 << (bits - 1)
    frac = 23 if bits == 32 else 52
    emax = (1 << (bits - 1 - frac)) - 1
    one = (emax // 2) << frac
    inf = emax << frac
    tiny = 1 << frac
    mask = (1 << bits) - 1
    edges = [
        0,
        1,
        2,
        tiny // 2,
        tiny - 1,
        tiny,
        tiny + 1,
        one - tiny,
        one - 1,
        one,
        one + 1,
        one + tiny,
        one + (frac - 1) * tiny,
        one + frac * tiny,
        one + 31 * tiny,
        one + 63 * tiny,
        inf - 2,
        inf - 1,
        inf,
        inf + 0x111,
        inf + tiny // 2 + 0x123,
        tiny * 3 - 1,
    ]
    edges = edges + [sign | v for v in edges]
    ints = [
        0,
        1,
        2,
        3,
        7,
        8,
        15,
        16,
        31,
        32,
        63,
        64,
        65,
        127,
        128,
        255,
        256,
        0x5555555555555555,
        0xAAAAAAAAAAAAAAAA,
    ]
    for b in (7, 8, 15, 16, 31, 32, 63):
        ints.extend([(1 << b) - 1, 1 << b, (1 << b) + 1])
    ints += [(-v) & mask for v in ints]

    def val(i):
        raw = rng.next()
        if bits == 64:
            raw = raw << 32 | rng.next()
        w = rng.next()
        if kind == "typical":
            return (raw & sign) | (one + ((w % 9) - 4) * tiny) | (raw & (tiny - 1))
        if kind == "special":
            return edges[w % len(edges)] if i < 192 else raw
        if kind == "int":
            return (ints[w % len(ints)] if i < 256 else raw) & mask
        raise ValueError(kind)

    return b"".join(val(i).to_bytes(bits // 8, "little") for i in range(n) for _ in range(384 // bits))
