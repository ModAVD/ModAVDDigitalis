# SPDX-License-Identifier: Apache-2.0
"""Finite IEEE input bits around rounding boundaries (not reference results)."""
from functools import lru_cache
import re


FRAC = {16: 10, 32: 23, 64: 52}
BIAS = {16: 15, 32: 127, 64: 1023}
SIZE = {"h": 16, "s": 32, "d": 64, "b": 8}


def neighbours(width, centers):
    sign = 1 << (width - 1)
    return tuple(s | (v + delta) for v in centers for s in (0, sign)
                 for delta in (-1, 0, 1))


def to_integer(op):
    return op.startswith("frint") or bool(re.fullmatch(r"fcvt[amnpzs][su]|fjcvtzs", op))


@lru_cache(maxsize=None)
def integer_halves(width):
    """Both sides of +/-0.5, +/-1.5 and +/-2.5 in the *source* precision."""
    f, b = FRAC[width], BIAS[width]
    return neighbours(width, ((b-1) << f, (b << f) | (1 << (f-1)),
                              ((b+1) << f) | (1 << (f-2))))


@lru_cache(maxsize=None)
def narrowing_halves(width, precision):
    """Ties around 1 at even and odd destination significands; both signs.

    ``precision`` is the number of stored destination fraction bits, not the
    source width. The source ULP immediately below/above each tie is exact.
    """
    f = FRAC[width]
    assert 0 < precision < f
    one = BIAS[width] << f
    half = 1 << (f - precision - 1)
    return neighbours(width, (one + half, one + 3*half))


def values(op, source, dest):
    if source not in FRAC:
        return ()
    if to_integer(op):
        return integer_halves(source)
    if op in ("bfcvt", "bfcvtn", "bfcvtn2") and source == 32 and dest == 16:
        return narrowing_halves(source, 7)
    if op in ("fcvt", "fcvtn", "fcvtn2", "fcvtxn", "fcvtxn2"):
        if dest in FRAC and dest < source:
            return narrowing_halves(source, FRAC[dest])
        if dest == 8:
            # Both potential FP8 significand widths. These are raw finite
            # input patterns, not a claim about the configured FP8 format.
            return narrowing_halves(source, 2) + narrowing_halves(source, 3)
    return ()


def scalar_operands(asm):
    """Only explicit scalar FP operands; never infer a raw word's precision."""
    m = re.match(r"^\s*([a-z0-9]+)\s+([hsdwx])(?:[0-9]+|zr)\s*,\s*([hsd])(\d+)\b",
                 asm.lower())
    if m is None:
        return None
    op, dst, src, reg = m.groups()
    return op, SIZE[src], SIZE.get(dst), "V" + reg
