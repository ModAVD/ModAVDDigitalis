#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""First Android batch: exercise the exact shipped runner inside an x86_64 AVD."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import random
import re
import subprocess as sp
import sys
import tempfile
import zipfile

HERE = Path(__file__).resolve().parent
REPO = HERE.parents[1]
REMOTE = "/data/local/tmp/digitalis-ci"


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--component", type=Path, required=True)
    parser.add_argument("--probe", type=Path, required=True)
    parser.add_argument("--seed", type=int, required=True)
    parser.add_argument("--report", type=Path, required=True)
    args = parser.parse_args()
    serial = os.environ["ANDROID_SERIAL"]
    if not re.fullmatch(r"emulator-\d+", serial):
        raise SystemExit("Pass a dedicated Android emulator serial, not a physical device")

    def adb(*cmd, output=False):
        result = sp.run(["adb", "-s", serial, *map(str, cmd)], check=True,
                        stdout=sp.PIPE if output else None, timeout=120)
        return result.stdout if output else None

    def prop(name):
        return adb("shell", "getprop", name, output=True).decode().strip()

    props = {k: prop(k) for k in ("sys.boot_completed", "ro.build.version.sdk",
             "ro.product.cpu.abi", "ro.dalvik.vm.native.bridge")}
    if (props["sys.boot_completed"], props["ro.build.version.sdk"],
        props["ro.product.cpu.abi"]) != ("1", "37", "x86_64"):
        raise ValueError(f"Not a booted API 37 x86_64 AVD: {props}")
    print(f"serial={serial} props={props} seed={args.seed}", flush=True)
    hashes = (REPO / "SHA256SUMS").read_bytes()
    entries = dict(line.split("  ", 1)[::-1] for line in hashes.decode().splitlines())
    runner = "system/bin/berberis_program_runner_arm64"
    bridge = "system/lib64/libberberis_arm64.so"
    with tempfile.TemporaryDirectory() as temp:
        dest = Path(temp)
        with zipfile.ZipFile(args.component) as z:
            if z.read("SHA256SUMS") != hashes:
                raise ValueError("Component differs from the checked-in hash manifest")
            names = [name for name in z.namelist() if name.startswith("system/")]
            if sorted(names) != sorted(entries):
                raise ValueError("Duplicate, missing or extra component member")
            for name in names:
                if not re.fullmatch(r"system/(?:[A-Za-z0-9_@.+-]+/)*[A-Za-z0-9_@.+-]+", name) or ".." in name.split("/"):
                    raise ValueError(f"Invalid component path: {name}")
                file = dest / name
                file.parent.mkdir(parents=True, exist_ok=True)
                data = z.read(name)
                if hashlib.sha256(data).hexdigest() != entries[name]:
                    raise ValueError(f"Bad component member: {name}")
                file.write_bytes(data)
        adb("shell", "mkdir", REMOTE)  # refuses to overwrite an existing run
        adb("push", dest / "system", REMOTE + "/")
        adb("push", args.probe, REMOTE + "/probe")
        adb("push", HERE / "guest.sh", REMOTE + "/guest.sh")
        adb("shell", "chmod", "755", REMOTE + "/" + runner, REMOTE + "/probe")
    for path in (runner, bridge):
        got = adb("shell", "sha256sum", REMOTE + "/" + path, output=True).decode().split()[0]
        if got != entries[path]:
            raise ValueError(f"Guest file differs from the PR component: {path}")

    rng = random.Random(args.seed)
    vectors = [(0, 0), (9, 9), (0, 7), (7, 0), (rng.randrange(10), rng.randrange(10))]
    receipts = []
    for i, (a, b) in enumerate(vectors):
        got = adb("shell", "-T", "sh", REMOTE + "/guest.sh", a, b, f"v{i}", output=True)
        sample = args.report.parent / f"arm64-vector-{i}.txt"
        sample.write_bytes(got)
        command = [sys.executable, "-I", str(HERE / "oracle.py"), str(a), str(b)]
        want = sp.check_output([*command, str(sample)])
        receipts.append({"a": a, "b": b, "expected": want.decode().strip(),
                         "actual": got.decode().strip()})
        print(receipts[-1], flush=True)
        if i == 0:
            # Exercise the identical executable gate with wrong *recorded* output.
            # Only the disposable negative fixture changes; the real result remains.
            wrong = sample.with_suffix(".mutant")
            wrong.write_bytes(f"{int(got, 16) ^ 1:02x}\n".encode("ascii"))
            rejected = sp.run([*command, str(wrong)], capture_output=True, text=True)
            if rejected.returncode != 1 or "ARM result: expected" not in rejected.stderr:
                raise AssertionError(f"Negative control did not reach value check: {rejected}")
            print(f"Negative control: exit={rejected.returncode}: {rejected.stderr.strip()}", flush=True)
    args.report.write_text(json.dumps({"seed": args.seed, "properties": props,
        "component": {p: entries[p] for p in (runner, bridge)}, "vectors": receipts,
        "checked": ["boot:android17-x86_64", "program:arm64-numeric"],
        "negative_control": "observed result low bit flipped; oracle exit 1"}, indent=2) + "\n")


if __name__ == "__main__":
    main()
