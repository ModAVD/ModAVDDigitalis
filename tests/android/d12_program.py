# SPDX-License-Identifier: Apache-2.0
import hashlib
import re
import subprocess as sp


def valid(case, text):
    if case == "cpu":
        m = re.fullmatch(r"cpu=([1-9][0-9]*),([1-9][0-9]*),([1-9][0-9]*)", text)
        return bool(m and len(set(m.groups())) == 1)
    return text == {"fdsan":"owned=173","linker":"linker=183","lib":"lib=163"}[case]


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
    result = {}
    for case in ("cpu", "fdsan", "linker", "lib", "lib-mutant"):
        try:
            before = stable()
            result[case] = adb("shell", remote, case, log=f"d12-program-{case}.txt").strip()
            if stable() != before:
                raise ValueError("platform identity changed")
        except (ValueError, OSError, sp.SubprocessError) as err:
            result[case] = {"error": str(err)}
    return result


def ok(rows):
    if set(rows) != {"cpu","fdsan","linker","lib","lib-mutant"} or any(not isinstance(x,str) for x in rows.values()):
        return False
    return (all(valid(k, rows[k]) for k in ("cpu","fdsan","linker","lib"))
            and rows["lib-mutant"] == "lib=22" and not valid("lib",rows["lib-mutant"]))
