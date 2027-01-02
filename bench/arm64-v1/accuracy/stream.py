"""Bounded decoding of one complete fixed-size XZ capture."""

import lzma


def decompress(path, name, count):
    expected = count * 20
    if path.stat().st_size > 2 * expected:
        raise ValueError("unexpected capture size")
    dec = lzma.LZMADecompressor(format=lzma.FORMAT_XZ, memlimit=96 * 1024**2)
    buf = dec.decompress(path.read_bytes(), max_length=expected + 1)
    if len(buf) != expected or not dec.eof or dec.unused_data:
        raise ValueError("invalid record stream for " + name)
    return buf
