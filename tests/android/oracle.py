#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Independent numeric oracle. A mismatch is a failing command, including in CI."""
import argparse
from pathlib import Path
import sys


def expect(a, b):
    return f"{(3 * a + b) ^ 0x5a:02x}\n".encode("ascii")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("a", type=int, choices=range(10))
    parser.add_argument("b", type=int, choices=range(10))
    parser.add_argument("actual", type=Path)
    args = parser.parse_args()
    got = args.actual.read_bytes()
    want = expect(args.a, args.b)
    if got != want:
        print(f"ARM result: expected {want!r}, got {got!r}", file=sys.stderr)
        return 1
    sys.stdout.buffer.write(want)
    return 0


if __name__ == "__main__":
    sys.exit(main())
