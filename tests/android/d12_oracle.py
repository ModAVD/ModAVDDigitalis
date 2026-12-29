# SPDX-License-Identifier: Apache-2.0
"""Expected values of the D12 app cases, separate from the registry until they are measured."""
import re

import d12_known

BLUE, RED, YELLOW, GREEN, BLACK = "0000ffff", "ff0000ff", "ffff00ff", "00ff00ff", "000000ff"
PIXELS = [BLUE, RED, YELLOW, BLUE, BLACK, GREEN, BLUE]
VALUES = {"pixels": ",".join(PIXELS), "asset": "digitalis-d12:asset:073",
          "bitmap": "12a43cff,7b39d6ff", "window": "73,41", "shared": "4096:39:ad", "pfd": "pfd:173"}
# Mutants change real inputs at the producer; unrelated render errors or crashes
# cannot earn credit as successful negative controls.
MUTANTS = {"pixels-mutant": ",".join([BLUE, RED, GREEN, BLUE, BLACK, GREEN, BLUE]),
           "asset-mutant": "digitalis-d12:asset:019"}


def keys():
    return {"d12:app:" + case for case in VALUES}


def failed_result(log, name):
    """What Android itself said about a case that ended without its value."""
    def field(key):
        found = re.findall(rf"^INSTRUMENTATION_RESULT: {key}=(.*)$", log, re.M)
        return found[0].strip() if len(found) == 1 else None

    if re.search(r"^INSTRUMENTATION_CODE: -1$", log, re.M):
        return None  # The case itself finished; something else went wrong.
    if field("case") == "d12-" + name and field("failure"):
        return {"kind": "value", "exit": 1, "actual": field("failure")}
    if field("shortMsg"):
        return {"kind": "crash", "short": field("shortMsg"), "long": field("longMsg") or ""}
    return None


def result(name, row):
    """Status and receipt of one case from its recorded row."""
    if not isinstance(row, dict) or len(row) != 1:
        raise ValueError("no recorded result")
    if "actual" in row:
        if row["actual"] == VALUES[name]:
            return "observed", None
        return "mismatch", {"kind": "value", "exit": 0, "actual": row["actual"]}
    if "failed" in row:
        return ("crash" if row["failed"]["kind"] == "crash" else "mismatch"), row["failed"]
    raise ValueError(row.get("error", "no recorded result"))


def problems(rows, entries):
    if set(rows) != set(VALUES) | set(MUTANTS):
        return [f"D12 app cases missing or extra: {sorted(set(rows) ^ (set(VALUES) | set(MUTANTS)))}"]
    bad = []
    for name in VALUES:
        key = "d12:app:" + name
        try:
            status, receipt = result(name, rows[name])
        except ValueError as error:
            bad.append(f"{key}: {error}")
            continue
        state = d12_known.verdict(key, status, receipt, entries)
        d12_known.describe(key, status, receipt, state, entries)
        if state not in d12_known.ACCEPTED:
            bad.append(f"{key}: {state}")
    for name, wrong in MUTANTS.items():
        if rows[name] != {"actual": wrong} or wrong == VALUES[name.removesuffix("-mutant")]:
            bad.append(f"{name}: the changed input did not give its own value: {rows[name]}")
    return bad
