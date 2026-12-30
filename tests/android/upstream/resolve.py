#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Validate actual ARM64 dynamic symbol-resolution evidence and variable contents."""
import argparse
from functools import lru_cache
from pathlib import Path
import re
import sys

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE.parent))
from coverage import names, not_tested_items, not_tested_rows, returned_rows, verify_deferred_inventory

# Libraries an application can open, all in the component with an ARM64 stub and a proxy.
LIBS = ("libc", "libm", "libandroid",
        "libEGL", "libGLESv1_CM", "libGLESv2", "libGLESv3", "libOpenMAXAL", "libOpenSLES", "libaaudio",
        "libamidi", "libbinder_ndk", "libcamera2ndk", "libjnigraphics", "libmediandk", "libnativehelper",
        "libnativewindow", "libneuralnetworks", "libvulkan", "libwebviewchromium_plat_support")
KEY = re.compile(r"^(resolve|var):(" + "|".join(LIBS) + r"):([^:\s]+)$")
ENVIRON = "var:libc:environ"


@lru_cache(maxsize=1)
def variables():
    """Expected contents of the variables, from the AOSP sources (see variables.tsv)."""
    result = {ENVIRON: {"kind": "environ", "value": "DIGITALIS_ENVIRON_PROBE=resolve-probe"}}
    for line in (HERE / "variables.tsv").read_text().splitlines():
        if not line or line.startswith("#"):
            continue
        key, kind, value = line.split("\t")
        if (key in result or not key.startswith("var:") or not KEY.fullmatch(key) or not value
                or kind not in {"string", "uuid"} or (kind == "uuid" and not re.fullmatch(r"[0-9a-f]{32}", value))):
            raise ValueError(f"Malformed or duplicate variable: {line}")
        result[key] = {"kind": kind, "value": value}
    return result


def selected():
    rows = (HERE / "resolve-selected.txt").read_text().splitlines()
    if not rows or len(set(rows)) != len(rows) or any(not KEY.fullmatch(x) for x in rows):
        raise ValueError("Malformed/duplicate selected resolve key")
    return set(rows)


def candidates(root=HERE.parent):
    """Pending names of these libraries. They are looked up too, but do not count until they move to
    checked.txt and resolve-selected.txt. A name that was checked before needs its deferral row instead."""
    pending = names((root / "not-yet-tested.txt").read_text(), "pending")
    returned = {key for key, _, _ in returned_rows((root / "returned.tsv").read_text(), "returned")}
    return {key for key in pending if KEY.fullmatch(key)} - returned


def expected(key):
    kind, lib, _ = KEY.fullmatch(key).groups()
    module = lib + ".so"
    return dict(variables()[key], module=module) if kind == "var" else {"nonzero": True, "module": module}


def request_lines(keys):
    return "".join(f"{key}\t{variables()[key]['kind'] if key.startswith('var:') else 'symbol'}\n" for key in sorted(keys))


def parse(raw, declared=None):
    declared = selected() if declared is None else declared
    results = {}
    for line in raw.splitlines():
        cols = line.split("\t")
        if cols[0] not in {"C_RESOLVE", "C_VARIABLE"}:
            continue
        key = cols[1] if len(cols) > 1 else ""
        kind = "resolve" if cols[0] == "C_RESOLVE" else "var"
        if key not in declared or key in results or not key.startswith(kind + ":"):
            raise ValueError(f"Malformed/duplicate guest resolution receipt: {line}")
        if kind == "resolve":
            if len(cols) != 4 or not re.fullmatch(r"[0-9a-f]+", cols[2]) or not cols[3]:
                raise ValueError(f"Malformed guest resolution receipt: {line}")
            results[key] = {"nonzero": int(cols[2], 16) != 0, "module": cols[3]}
        else:
            if len(cols) != 5 or not cols[2] or not re.fullmatch(r"(?:[0-9a-f]{2})+|-|", cols[4]):
                raise ValueError(f"Malformed guest variable receipt: {line}")
            value = cols[4]
            if cols[3] != "uuid" and value != "-":
                value = bytes.fromhex(value).decode("utf-8", "backslashreplace")
            results[key] = {"kind": cols[3], "value": value, "module": cols[2]}
    return results


def candidate_report(raw, keys):
    """One line per candidate: whether it could be registered now, and what was seen."""
    report = {}
    for line in raw.splitlines():
        try:
            for key, actual in parse(line, keys).items():
                report[key] = ("repeated" if key in report else
                               "match" if actual == expected(key) else "differs", actual)
        except ValueError as error:
            print(error, file=sys.stderr)
    return {key: report.get(key, ("missing", None)) for key in sorted(keys)}


def candidate_summary(report):
    counts = {state: sum(row[0] == state for row in report.values()) for state in ("match", "differs", "repeated", "missing")}
    return "\n".join(["Resolver candidates, still pending: " + " ".join(f"{k}={v}" for k, v in counts.items()),
                      *(f"  {state}: {key} {actual}" for key, (state, actual) in report.items() if state != "match")][:60])


def verify_inventory(inventory, declared=None, deferred_path=None):
    if declared is None:
        declared = selected()
    if deferred_path is None:
        deferred_path = HERE / "resolve-deferred.tsv"
    root = deferred_path.parent.parent
    lines = set(inventory.read_text().splitlines())
    excluded, errors = not_tested_items(not_tested_rows((root / "not-tested.tsv").read_text(), "not-tested"), lines)
    if errors:
        raise ValueError("; ".join(errors))
    advertised = {line for line in lines - excluded if KEY.fullmatch(line)}
    waiting = candidates(root)
    unknown = {key for key in advertised if key.startswith("var:")} - variables().keys()
    if unknown:
        raise ValueError(f"No expected contents for {sorted(unknown)}")
    if waiting - advertised:
        raise ValueError(f"Pending names not advertised: {sorted(waiting - advertised)[:5]}")
    return verify_deferred_inventory(advertised - waiting, declared, deferred_path)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("inventory", type=Path)
    deferred = verify_inventory(parser.parse_args().inventory)
    print(f"Resolver catalog: {len(selected())} selected, {len(deferred)} deferred, {len(candidates())} candidates")
