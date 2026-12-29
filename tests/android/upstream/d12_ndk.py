# SPDX-License-Identifier: Apache-2.0
"""First-measurement receipts; these rows are not registered as tested yet."""
import hashlib
import json
import re
import shlex
import subprocess as sp
import xml.etree.ElementTree as ET

from . import check

FILE = frozenset(["File.Mkstemp","File.Mkstemps","File.Fdopen","File.ReadWrite","File.PReadWrite","File.fileno","File.Ftell","File.Lseek","File.Ftruncate","File.Reopen","File.ODirectoryFlag","File.TempFile","File.Stat","File.PrintfScanf","File.PositionalPrintf","File.FdPrintf","File.GetPut","File.Feof","File.Ungetc","File.Setvbuf","File.SetBuffer","File.StringPrintfScanf","File.Select","File.Pipe","File.TempDir","File.Readdir","File.Getdents","File.Readdir_r","File.Rewinddir","File.Scandir","File.FlockAlwaysSucceeds","File.Funopen","File.UmaskActsSanely"])
BIONIC = frozenset(["D12.Stack","D12.DetachedHandshake","D12.ThreadIdentity","D12.Scheduling","D12.SignalPayload","D12.Jumps","D12.Aligned","D12.Resize","D12.AllocatorXml","D12.Property","D12.TlsDtor","D12.HeapControlQuery","D12.Mutant"])
# StackTop is omitted from the new fixture: the private stack-top symbol is
# not an exported ARM64 libc entry. Keep it unmeasured.
# The stock suite includes ARM32-only getdents and fdprintf symbols.
# They are listed by GTest but neither exists in the supported ARM64 ABI.
ACTIVE = (FILE | BIONIC) - {"File.Getdents", "File.FdPrintf"}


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
        try:
            before = stable()
            try:
                command = ["timeout", "90", remote, "--gtest_color=no",
                           "--gtest_filter=" + case, "--gtest_output=xml:" + xml]
                # Stock File.Select tests stdout read/write readiness. A
                # write-only pipe is deterministic; do not make that test
                # depend on whether adb's forwarded stdin is at EOF.
                if case == "File.Select":
                    adb("shell", "set -o pipefail; " + shlex.join(command) + " | cat",
                        timeout=120, log=txt)
                else:
                    adb("shell", *command, timeout=120, log=txt)
                failed = False
            except ValueError:
                failed = True
            adb("pull", xml, out / ("d12-" + case + ".xml"), timeout=20)
            raw = (out / ("d12-" + case + ".xml")).read_bytes()
            if stable() != before:
                raise ValueError("platform identity changed")
            if case == "D12.Mutant":
                node = ET.fromstring(raw)
                tests = [x for x in node.iter("testcase") if x.get("status") == "run"]
                failures = tests[0].findall("failure") if len(tests) == 1 else []
                if (not failed or len(failures) != 1 or tests[0].get("classname") != "D12"
                        or tests[0].get("name") != "Mutant" or "d12-owned-byte=86" not in failures[0].get("message", "")):
                    raise ValueError("mutation did not produce the exact expected failed assertion")
                try:
                    check.parse_xml(raw, case)
                except ValueError:
                    pass
                else:
                    raise ValueError("ordinary oracle unexpectedly accepted mutated byte")
                result[case] = "negative rejected"
            else:
                check.parse_xml(raw, case)
                if failed:
                    raise ValueError("test process failed despite XML")
                result[case] = "observed"
        except (ValueError, KeyError, OSError, sp.SubprocessError, ET.ParseError) as err:
            result[case] = str(err)
        (out / "d12-ndk-statuses.json").write_text(json.dumps(result, indent=2) + "\n")
    return result


def ok(rows):
    return set(rows) == ACTIVE and all(
        state == ("negative rejected" if name == "D12.Mutant" else "observed")
        for name, state in rows.items())
