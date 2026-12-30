# SPDX-License-Identifier: Apache-2.0
"""The D12 guest GTests. ../d12_receipts.py takes the registered ones from their result files."""
import hashlib
import json
import re
import shlex
import subprocess as sp
import xml.etree.ElementTree as ET

import d12_known
from d12_program import exit_and_output
from . import check

FILE = frozenset(["File.Mkstemp","File.Mkstemps","File.Fdopen","File.ReadWrite","File.PReadWrite","File.fileno","File.Ftell","File.Lseek","File.Ftruncate","File.Reopen","File.ODirectoryFlag","File.TempFile","File.Stat","File.PrintfScanf","File.PositionalPrintf","File.FdPrintf","File.GetPut","File.Feof","File.Ungetc","File.Setvbuf","File.SetBuffer","File.StringPrintfScanf","File.Select","File.Pipe","File.TempDir","File.Readdir","File.Getdents","File.Readdir_r","File.Rewinddir","File.Scandir","File.FlockAlwaysSucceeds","File.Funopen","File.UmaskActsSanely"])
BIONIC = frozenset(["D12.Stack","D12.FrameWalk","D12.DetachedHandshake","D12.ThreadIdentity","D12.Scheduling","D12.SignalPayload","D12.Jumps","D12.Aligned","D12.Resize","D12.AllocatorXml","D12.Property","D12.TlsDtor","D12.HeapControlQuery","D12.CpuinfoThroughOtherNames","D12.OwnMapsShowTheGuestLinker","D12.ReadOnlyFileSystem","D12.CloseTwice","D12.AbortHandler","D12.AbortHandlerMutant","D12.Mutant"])
# D12.FrameWalk is how a guest reaches __get_thread_stack_top, which the ARM64
# libc.so does not export. That forward stands on this case, see ../derived.tsv.
# The stock suite includes ARM32-only getdents and fdprintf symbols.
# They are listed by GTest but neither exists in the supported ARM64 ABI.
ACTIVE = (FILE | BIONIC) - {"File.Getdents", "File.FdPrintf"}


# The changed-input controls, with what the one failed assertion of each has to say.
MUTANTS = {"D12.Mutant": "d12-owned-byte=86", "D12.AbortHandlerMutant": "d12-abort-status=18944"}
CASES = ACTIVE.difference(MUTANTS)


def keys():
    return {"d12:ndk:" + case for case in CASES}


def failure_messages(raw, case):
    """The failed assertions of the one case that ran, without the build directory."""
    ran = [row for row in ET.fromstring(raw).iter("testcase") if row.get("status") == "run"]
    if len(ran) != 1 or f"{ran[0].get('classname')}.{ran[0].get('name')}" != case:
        raise ValueError(f"{case}: the result file is about something else")
    messages = [re.sub(r"^\S*/([^/\s:]+:[0-9]+)$", r"\1", failure.get("message", ""), flags=re.M)
                for failure in ran[0].findall("failure")]
    if not messages or not all(message.strip() for message in messages):
        raise ValueError(f"{case}: no failed assertion in the result file")
    return messages


def measure(case, code, log, read_xml):
    """Status and receipt of one case from its exit code, output and result file."""
    if code == 0:
        check.parse_xml(read_xml(), case)
        return "observed", None
    if code == 1:
        return "failure", {"kind": "failure", "messages": failure_messages(read_xml(), case)}
    # The case must have started and not ended. 124 is this run's own time limit.
    name = re.escape(case)
    if (code <= 128 or len(re.findall(r"^\[\s*RUN\s*\] " + name + r"\s*$", log, re.M)) != 1
            or re.search(r"^\[\s*(?:OK|FAILED)\s*\] " + name + r" \(", log, re.M)):
        raise ValueError(f"{case}: ended with exit code {code}")
    return "signal", d12_known.fault(code)


def run(root, out, adb, stable):
    blob = root / "d12-ndk"
    digest, filename = (root / "d12-ndk.sha256").read_text().strip().split("  ")
    if filename != blob.name or not re.fullmatch(r"[a-f0-9]{64}", digest) or hashlib.sha256(blob.read_bytes()).hexdigest() != digest:
        raise ValueError("D12 NDK fixture digest mismatch")
    remote = check.REMOTE + "/d12-ndk"
    adb("push", blob, remote)
    adb("shell", "chmod", "755", remote)
    if adb("shell", "sha256sum", remote).split()[0] != digest:
        raise ValueError("D12 guest fixture digest mismatch")
    listed = check.parse_list(adb("shell", remote, "--gtest_list_tests", log="d12-ndk-list.txt"))
    if listed != sorted(FILE | BIONIC):
        raise ValueError("D12 binary list differs from the explicit source inventories")
    result = {}
    for case in sorted(ACTIVE):
        txt = "d12-" + case + ".txt"
        xml = check.REMOTE + "/d12-" + case + ".xml"

        def read_xml():
            adb("pull", xml, out / ("d12-" + case + ".xml"), timeout=20)
            return (out / ("d12-" + case + ".xml")).read_bytes()

        try:
            before = stable()
            command = ["timeout", "90", remote, "--gtest_color=no",
                       "--gtest_filter=" + case, "--gtest_output=xml:" + xml]
            # Stock File.Select tests stdout read/write readiness. A
            # write-only pipe is deterministic; do not make that test
            # depend on whether adb's forwarded stdin is at EOF.
            if case == "File.Select":
                command = ["set -o pipefail; " + shlex.join(command) + " | cat"]
            # Every case is a process of its own, so a fault ends only that one.
            code, _ = exit_and_output(adb, *command, timeout=120, log=txt)
            status, receipt = measure(case, code, (out / txt).read_text(encoding="utf-8"), read_xml)
            if stable() != before:
                raise ValueError("platform identity changed")
            result[case] = {"status": status, "receipt": receipt}
        except (ValueError, KeyError, OSError, sp.SubprocessError, ET.ParseError) as err:
            result[case] = {"status": "error", "error": str(err)}
        (out / "d12-ndk-statuses.json").write_text(json.dumps(result, indent=2) + "\n")
    return result


def problems(rows, entries):
    if set(rows) != ACTIVE:
        return [f"D12 NDK cases missing: {rows.get('setup', sorted(ACTIVE - set(rows)))}"]
    bad = []
    for case in sorted(CASES):
        key, row = "d12:ndk:" + case, rows[case]
        if row["status"] == "error":
            bad.append(f"{key}: {row['error']}")
            continue
        state = d12_known.verdict(key, row["status"], row["receipt"], entries)
        d12_known.describe(key, row["status"], row["receipt"], state, entries)
        if state not in d12_known.ACCEPTED:
            bad.append(f"{key}: {state}")
    # Each changes its own input. Only that one failed assertion is right.
    for case, wrong in MUTANTS.items():
        messages = (rows[case].get("receipt") or {}).get("messages", [])
        if rows[case]["status"] != "failure" or len(messages) != 1 or wrong not in messages[0]:
            bad.append(f"{case}: the changed input was not rejected as expected: {rows[case]}")
    return bad
