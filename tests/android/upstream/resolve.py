#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Validate actual ARM64 dynamic symbol-resolution evidence."""
import argparse
from pathlib import Path
import re

HERE = Path(__file__).resolve().parent
PREFIX = re.compile(r"^resolve:(libc|libm|libandroid):([^:\s]+)$")


def selected():
    rows = (HERE / "resolve-selected.txt").read_text().splitlines()
    if not rows or len(set(rows)) != len(rows) or any(not PREFIX.fullmatch(x) for x in rows):
        raise ValueError("Malformed/duplicate selected resolve key")
    return set(rows)


def expected(key):
    return {"nonzero": True, "module": PREFIX.fullmatch(key).group(1) + ".so"}


def parse(raw):
    results = {}
    declared = selected()
    for line in raw.splitlines():
        if not line.startswith("C_RESOLVE\t"):
            continue
        cols = line.split("\t")
        if (len(cols) != 4 or cols[1] not in declared or cols[1] in results
                or not re.fullmatch(r"[0-9a-f]+", cols[2]) or not cols[3]):
            raise ValueError(f"Malformed/duplicate guest resolution receipt: {line}")
        results[cols[1]] = {"nonzero": int(cols[2], 16) != 0, "module": cols[3]}
    return results


def verify_inventory(inventory):
    advertised = {line for line in inventory.read_text().splitlines() if PREFIX.fullmatch(line)}
    if advertised != selected():
        raise ValueError(f"Selected resolution list differs from actual source; added={sorted(advertised-selected())} missing={sorted(selected()-advertised)}")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("inventory", type=Path)
    verify_inventory(parser.parse_args().inventory)
