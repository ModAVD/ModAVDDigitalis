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
sys.path.insert(0, str(HERE))
from platform_health import PlatformGuard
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
                        stdout=sp.PIPE if output else None,
                        stderr=sp.PIPE if output else None, timeout=120)
        return result.stdout if output else None

    def prop(name):
        return adb("shell", "getprop", name, output=True).decode().strip()

    props = {k: prop(k) for k in ("sys.boot_completed", "ro.build.version.sdk",
             "ro.product.cpu.abi", "ro.dalvik.vm.native.bridge")}
    if (props["sys.boot_completed"], props["ro.build.version.sdk"],
        props["ro.product.cpu.abi"]) != ("1", "37", "x86_64"):
        raise ValueError(f"Not a booted API 37 x86_64 AVD: {props}")
    print(f"serial={serial} props={props} seed={args.seed}", flush=True)
    receipts = []
    report = {"shard": "boot", "seed": args.seed, "properties": props, "vectors": receipts,
              "results": [
                  {"entry": "boot:android17-x86_64",
                   "expected": {"sys.boot_completed": "1", "ro.build.version.sdk": "37",
                                "ro.product.cpu.abi": "x86_64"},
                   "actual": {k: props[k] for k in ("sys.boot_completed", "ro.build.version.sdk", "ro.product.cpu.abi")},
                   "status": "observed"}],
              "component": {},
              "gpu_requested": os.environ["ANDROID_TEST_GPU_MODE"],
              "sdk": json.loads(os.environ["ANDROID_TEST_SDK_JSON"])}

    def save():
        temporary = args.report.with_suffix(".partial")
        temporary.write_text(json.dumps(report, indent=2) + "\n")
        temporary.replace(args.report)

    save()

    guard = PlatformGuard(serial, args.report.parent)
    report["platform_health"] = guard.report
    save()

    def exercise():
        runner = "system/bin/berberis_program_runner_arm64"
        bridge = "system/lib64/libberberis_arm64.so"
        with tempfile.TemporaryDirectory() as temp:
            dest = Path(temp)
            with zipfile.ZipFile(args.component) as z:
                hashes = z.read("SHA256SUMS")
                entries = dict(line.split("  ", 1)[::-1] for line in hashes.decode().splitlines())
                if sorted(entries) != (REPO / "component-files.txt").read_text().splitlines():
                    raise ValueError("Component differs from the checked-in file list")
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

        report["component"] = {p: entries[p] for p in (runner, bridge)}
        save()

        rng = random.Random(args.seed)
        vectors = [(0, 0), (9, 9), (0, 7), (7, 0), (rng.randrange(10), rng.randrange(10))]
        failures = []
        for i, (a, b) in enumerate(vectors):
            row = {"case": i, "a": a, "b": b, "status": "running"}
            receipts.append(row)
            save()
            try:
                got = adb("shell", "-T", "sh", REMOTE + "/guest.sh", a, b, f"v{i}", output=True)
                sample = args.report.parent / f"arm64-vector-{i}.txt"
                sample.write_bytes(got)
                row["actual"] = got.decode("ascii", "backslashreplace").strip()
                command = [sys.executable, "-I", str(HERE / "oracle.py"), str(a), str(b)]
                check = sp.run([*command, str(sample)], capture_output=True, timeout=30)
                if check.returncode:
                    raise ValueError(check.stderr.decode(errors="replace").strip())
                row["expected"] = check.stdout.decode().strip()
                if i == 0:
                    wrong = sample.with_suffix(".mutant")
                    wrong.write_bytes(f"{int(got, 16) ^ 1:02x}\n".encode("ascii"))
                    rejected = sp.run([*command, str(wrong)], capture_output=True, text=True, timeout=30)
                    if rejected.returncode != 1 or "ARM result: expected" not in rejected.stderr:
                        raise ValueError(f"Bad negative control: {rejected}")
                    report["negative_control"] = rejected.stderr.strip()
                    print(f"Negative control: exit={rejected.returncode}: {rejected.stderr.strip()}", flush=True)
                row["status"] = "passed"
            except (sp.SubprocessError, OSError, ValueError) as exc:
                detail = str(exc)
                stderr = getattr(exc, "stderr", None)
                if stderr:
                    detail += ": " + stderr.decode(errors="replace")[-2000:]
                row.update(status="failed", diagnostic=detail)
                failures.append(i)
            finally:
                save()
                print(json.dumps(row, ensure_ascii=True), flush=True)
        report["results"].append({"entry": "program:arm64-numeric",
                                  "expected": [f"{(3*a+b)^0x5a:02x}" for a,b in vectors],
                                  "actual": [r.get("actual") for r in receipts],
                                  "status": "observed" if not failures else "error"})
        save()
        if failures:
            raise SystemExit(f"ARM64 vectors failed (all were attempted): {failures}")

    try:
        guard.begin()
        save()
        exercise()
    finally:
        guard.finish()
        save()
    if guard.report["status"] != "passed":
        raise SystemExit(f"Platform environment failed: {guard.report['errors']}")

if __name__ == "__main__":
    main()
