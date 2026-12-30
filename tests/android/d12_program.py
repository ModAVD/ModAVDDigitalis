# SPDX-License-Identifier: Apache-2.0
"""The D12 ARM64 program cases. Each one is a process of its own."""
import hashlib
import re
import subprocess as sp

import d12_known

VALUES = {"fdsan": "owned=173", "linker": "linker=183", "lib": "lib=163"}
CASES = ("cpu", *VALUES)
MUTANT = {"exit": 0, "output": "lib=22"}


def keys():
    return {"d12:program:" + case for case in CASES}


def valid(case, text):
    if case == "cpu":
        m = re.fullmatch(r"cpu=([1-9][0-9]*),([1-9][0-9]*),([1-9][0-9]*)", text)
        return bool(m and len(set(m.groups())) == 1)
    return text == VALUES[case]


def exit_and_output(adb, *args, **options):
    """Exit code and output of a program in adb shell.

    adb() raises for every code but 0. Take the code back out of its message, so
    that a wrong exit or a fault of the program can be told from a lost
    connection, which has no such message or no known fault behind it.
    """
    try:
        return 0, adb("shell", *args, **options)
    except ValueError as error:
        match = re.fullmatch(r"adb shell returned ([0-9]+): (.*)", str(error), re.S)
        if match is None:
            raise
        return int(match[1]), match[2]


def run(root, adb, stable):
    blob = root / "d12-program"
    digest, filename = (root / "d12-program.sha256").read_text().strip().split("  ")
    if filename != blob.name or not re.fullmatch(r"[a-f0-9]{64}", digest) or hashlib.sha256(blob.read_bytes()).hexdigest() != digest:
        raise ValueError("D12 program input digest mismatch")
    remote = "/data/local/tmp/digitalis-d12-probe"
    adb("push", blob, remote)
    adb("shell", "chmod", "755", remote)
    if adb("shell", "sha256sum", remote).split()[0] != digest:
        raise ValueError("D12 guest executable changed")
    rows = {}
    for case in (*CASES, "lib-mutant"):
        try:
            before = stable()
            code, output = exit_and_output(adb, remote, case, log=f"d12-program-{case}.txt")
            if stable() != before:
                raise ValueError("platform identity changed")
            rows[case] = {"exit": code, "output": output.strip()}
        except (ValueError, OSError, sp.SubprocessError) as err:
            rows[case] = {"error": str(err)}
    return rows


def result(case, row):
    """Status and receipt of one case from its recorded row."""
    if set(row) != {"exit", "output"}:
        raise ValueError(row.get("error", "no recorded result"))
    if row["exit"] == 0 and valid(case, row["output"]):
        return "observed", None
    if row["exit"] >= 124:
        return "signal", d12_known.fault(row["exit"])
    return "mismatch", {"kind": "value", "exit": row["exit"], "actual": row["output"]}


def problems(rows, entries):
    if set(rows) != {*CASES, "lib-mutant"}:
        return [f"D12 program cases missing: {rows.get('setup', sorted(rows))}"]
    bad = []
    for case in CASES:
        key = "d12:program:" + case
        try:
            status, receipt = result(case, rows[case])
        except ValueError as error:
            bad.append(f"{key}: {error}")
            continue
        state = d12_known.verdict(key, status, receipt, entries)
        d12_known.describe(key, status, receipt, state, entries)
        if state not in d12_known.ACCEPTED:
            bad.append(f"{key}: {state}")
    if rows["lib-mutant"] != MUTANT or valid("lib", MUTANT["output"]):
        bad.append(f"lib-mutant: the changed file did not give its own byte: {rows['lib-mutant']}")
    return bad
