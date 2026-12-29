# SPDX-License-Identifier: Apache-2.0
"""The D12 cases of the app, program and NDK shards as items of the coverage list.

An item has the name of its case in d12_known.py. The frame that is read back
is the older item gfx:gles-readback. Each value is taken from the raw file that
the case left in its shard, and has to agree with the shard's receipt. A known
error never counts: only the right value makes an item observed.
"""
import base64
import json
import re
import xml.etree.ElementTree as ET

import d12_oracle
import d12_program
from upstream import check, d12_ndk

FRAME = "gfx:gles-readback"
SHARDS = ("app", "program", "upstream-ndk")


def items(shard):
    """Item of the coverage list -> name of the case in this shard. The changed-input controls are not items."""
    if shard == "app":
        return {FRAME if case == "pixels" else f"d12:app:{case}": case for case in d12_oracle.VALUES}
    if shard == "program":
        return {f"d12:program:{case}": case for case in d12_program.CASES}
    if shard == "upstream-ndk":
        return {f"d12:ndk:{case}": case for case in d12_ndk.ACTIVE - {d12_ndk.MUTANT}}
    raise ValueError(f"No D12 cases in shard {shard}")


def app_case(directory, receipt, case):
    raw = (directory / f"jni-d12-{case}.txt").read_text(encoding="utf-8")
    values = re.findall(r"^INSTRUMENTATION_RESULT: value64=([A-Za-z0-9+/=]+)$", raw, re.M)
    if (re.findall(r"^INSTRUMENTATION_RESULT: case=(.*)$", raw, re.M) != ["d12-" + case] or len(values) != 1
            or not re.search(r"^INSTRUMENTATION_CODE: -1$", raw, re.M)):
        raise ValueError("the instrumentation did not finish with one value")
    actual = base64.b64decode(values[0], validate=True).decode("utf-8")
    if receipt["d12_candidates"][case] != {"actual": actual}:
        raise ValueError("raw output and receipt disagree")
    return d12_oracle.VALUES[case], actual


def program_case(directory, receipt, case):
    output = (directory / f"d12-program-{case}.txt").read_text(encoding="utf-8").strip()
    row = receipt["d12_program"][case]
    if set(row) != {"exit", "output"} or row["output"] != output:
        raise ValueError("raw output and receipt disagree")
    if case == "cpu":
        # The number of processors online, the ARM64 records and the different processor numbers.
        online = re.match(r"cpu=([1-9][0-9]*),", output)
        expected = "cpu=" + ",".join([online[1] if online else "<online>"] * 3)
    else:
        expected = d12_program.VALUES[case]
    return {"exit": 0, "output": expected}, row


def ndk_case(directory, receipt, case):
    actual = check.parse_xml((directory / f"d12-{case}.xml").read_bytes(), case)
    if receipt["d12_ndk"][case] != {"status": "observed", "receipt": None}:
        raise ValueError("result file and receipt disagree")
    return {"case": case, "gtest": "passed"}, actual


READ = {"app": app_case, "program": program_case, "upstream-ndk": ndk_case}


def receipts(directory, shard, accepted):
    """One row for each accepted item of this shard."""
    receipt = json.loads((directory / "receipt.json").read_text(encoding="utf-8"))
    for item, case in sorted(items(shard).items()):
        if item not in accepted:
            continue
        try:
            expected, actual = READ[shard](directory, receipt, case)
        except (ValueError, KeyError, TypeError, OSError, ET.ParseError) as error:
            yield {"entry": item, "status": "error", "expected": None, "actual": None, "diagnostic": str(error)}
        else:
            yield {"entry": item, "status": "observed", "expected": expected, "actual": actual}
